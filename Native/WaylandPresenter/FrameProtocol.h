#pragma once
#include <QImage>
#include <QRegion>
#include <QSize>
#include <algorithm>
#include <vector>

namespace MateeFrame {
// Alpha at/above this value counts as "opaque" toward input-cell coverage.
// Unchanged from the legacy rule; named here so the mask path and any future
// tuning share one source of truth.
constexpr uchar AlphaOpaqueThreshold=8;
// The single, named, swappable aggregation that decides whether a
// logical input cell is covered by the avatar's alpha. This is the ONLY place
// the median erosion rule lives; change it here (and only here) to swap the
// rule. `atLeast` = number of source pixels a cell maps to whose alpha is >=
// AlphaOpaqueThreshold; `total` = number of source pixels the cell maps to.
//
// Rule: the cell is covered iff the MEDIAN alpha of its covered source pixels
// is >= AlphaOpaqueThreshold. For an even pixel count the median is the lower
// of the two middle values, so an exact 50/50 tie at the threshold resolves to
// NOT covered (conservative — the cell stays click-through, matching the
// historical shrink-the-edge philosophy). Equivalently, as implemented: covered
// iff atLeast is a strict majority of total (atLeast*2 > total). For binary
// alpha this is "majority of pixels opaque". Unit-tested in protocol-test.cpp
// (tie case pinned).
inline bool cellCoveredMedian(int atLeast, int total) {
    return total>0 && atLeast*2>total;
}
// Build the input region from an Alpha8 mask supplied over the dma-buf
// socket (the frame file is gone, so this is the only input-region
// path). Maps each logical input cell to its source-pixel range and accepts the
// cell only when the median alpha of those pixels is >= AlphaOpaqueThreshold
// (cellCoveredMedian). `flip` is the MASK message's flip flag, applied to the
// source row index.
inline QRegion maskRegion(const QImage &mask, QSize size, bool flip) {
    QRegion next;
    if (mask.isNull() || size.isEmpty() || mask.format()!=QImage::Format_Alpha8) return next;
    std::vector<QRect> runs;
    std::vector<int> starts(size.width()), ends(size.width());
    for (int x=0;x<size.width();++x) {
        starts[x]=x*mask.width()/size.width();
        ends[x]=std::min(mask.width(),((x+1)*mask.width()+size.width()-1)/size.width());
    }
    for (int y=0;y<size.height();++y) {
        const int y0=y*mask.height()/size.height();
        const int y1=std::min(mask.height(),((y+1)*mask.height()+size.height()-1)/size.height());
        int run=-1;
        for (int x=0;x<=size.width();++x) {
            bool occupied=x<size.width();
            if (occupied) {
                int atLeast=0, total=0;
                for (int py=y0;py<y1;++py) {
                    const uchar *line=mask.constScanLine(flip?mask.height()-1-py:py);
                    for (int px=starts[x];px<ends[x];++px) { ++total; if (line[px]>=AlphaOpaqueThreshold) ++atLeast; }
                }
                occupied=cellCoveredMedian(atLeast,total);
            }
            if (occupied && run<0) run=x;
            if (!occupied && run>=0) { runs.emplace_back(run,y,x-run,1); run=-1; }
        }
    }
    if (!runs.empty()) next.setRects(runs.data(),int(runs.size()));
    return next;
}
}