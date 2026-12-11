#include "FrameProtocol.h"
#include "DmabufProtocol.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
using namespace MateeFrame;
void require(bool pass) { if (!pass) { std::fprintf(stderr,"Presenter protocol assertion failed\n"); std::abort(); } }

// Build a known-good MATEEDMB metadata payload so validator tests start valid.
static void fillValidDmabufMeta(uint8_t *p) {
    std::memset(p, 0, MATEE_DMABUF_META_SIZE);
    std::memcpy(p + MATEE_DMABUF_OFF_MAGIC, MATEE_DMABUF_MAGIC, 8);
    matee_dmabuf_put_u32(p, MATEE_DMABUF_OFF_VERSION, MATEE_DMABUF_VERSION);
    matee_dmabuf_put_u32(p, MATEE_DMABUF_OFF_WIDTH, 1920);
    matee_dmabuf_put_u32(p, MATEE_DMABUF_OFF_HEIGHT, 1080);
    matee_dmabuf_put_u32(p, MATEE_DMABUF_OFF_FOURCC, 0x34324241u); // AB24
    matee_dmabuf_put_u64(p, MATEE_DMABUF_OFF_MODIFIER, 0x1000000000000000ull);
    matee_dmabuf_put_u32(p, MATEE_DMABUF_OFF_NPLANES, 1);
    matee_dmabuf_put_u32(p, MATEE_DMABUF_OFF_STRIDES, 1920 * 4);
    matee_dmabuf_put_u32(p, MATEE_DMABUF_OFF_OFFSETS, 0);
    matee_dmabuf_put_f32(p, MATEE_DMABUF_OFF_LOGICAL_X, -100.0f);
    matee_dmabuf_put_f32(p, MATEE_DMABUF_OFF_LOGICAL_Y, -50.0f);
    matee_dmabuf_put_f32(p, MATEE_DMABUF_OFF_LOGICAL_W, 300.0f);
    matee_dmabuf_put_f32(p, MATEE_DMABUF_OFF_LOGICAL_H, 400.0f);
    matee_dmabuf_put_u32(p, MATEE_DMABUF_OFF_FLAGS, MATEE_DMABUF_FLAG_TOPMOST | MATEE_DMABUF_FLAG_FLIP_Y);
    matee_dmabuf_put_u64(p, MATEE_DMABUF_OFF_SEQ, 42);
    std::memcpy(p + MATEE_DMABUF_OFF_OUTPUT_NAME, "DP-3", 5); // includes NUL
    matee_dmabuf_put_f32(p, MATEE_DMABUF_OFF_OUTPUT_X, 0.0f);
    matee_dmabuf_put_f32(p, MATEE_DMABUF_OFF_OUTPUT_Y, 0.0f);
}
int main() {
    // --- cellCoveredMedian is the single swappable aggregation rule ---
    {
        // Exact 50/50 tie resolves to NOT covered (conservative).
        require(!cellCoveredMedian(2,4));
        require(!cellCoveredMedian(1,2));
        // Strict majority -> covered.
        require(cellCoveredMedian(3,4));
        require(cellCoveredMedian(4,4));
        require(cellCoveredMedian(2,3));
        // Minority or empty -> not covered.
        require(!cellCoveredMedian(1,4));
        require(!cellCoveredMedian(1,3));
        require(!cellCoveredMedian(0,4));
        require(!cellCoveredMedian(0,0)); // empty cell guarded, no divide-by-zero
        require(!cellCoveredMedian(5,0)); // atLeast>total but total=0
    }
    // --- maskRegion builds the region from an Alpha8 socket mask ---
    {
        // 4x4 Alpha8 mask; top-left 2x2 block opaque, rest transparent.
        QImage mask(4,4,QImage::Format_Alpha8); mask.fill(0);
        { uchar *l0=mask.scanLine(0); l0[0]=255; l0[1]=255;
          uchar *l1=mask.scanLine(1); l1[0]=255; l1[1]=255; }
        // No flip: logical cell (0,0) maps to the opaque top-left block -> covered.
        auto r=maskRegion(mask,QSize(2,2),false);
        require(r.contains(QPoint(0,0)));
        require(!r.contains(QPoint(1,0)));
        require(!r.contains(QPoint(0,1)));
        require(!r.contains(QPoint(1,1)));
        // Flip: the opaque block moves to the bottom logical row.
        auto rf=maskRegion(mask,QSize(2,2),true);
        require(!rf.contains(QPoint(0,0)));
        require(rf.contains(QPoint(0,1)));
        // Fully transparent mask -> empty region.
        mask.fill(0);
        require(maskRegion(mask,QSize(2,2),false).isEmpty());
        // Wrong format -> empty region (defensive).
        QImage rgba(2,2,QImage::Format_RGBA8888); rgba.fill(Qt::white);
        require(maskRegion(rgba,QSize(2,2),false).isEmpty());
        // Median rule actually applied, not every-pixel-opaque: a cell with 3 of
        // 4 source pixels opaque IS covered (the legacy rule would exclude it).
        QImage diff(4,4,QImage::Format_Alpha8); diff.fill(0);
        { uchar *l0=diff.scanLine(0); l0[0]=255; l0[1]=255;
          uchar *l1=diff.scanLine(1); l1[0]=255; }
        require(maskRegion(diff,QSize(2,2),false).contains(QPoint(0,0))); // 3/4 majority
        // Exact 2-of-4 tie within a cell -> NOT covered (tie pinned end-to-end).
        QImage tie(4,4,QImage::Format_Alpha8); tie.fill(0);
        { uchar *l0=tie.scanLine(0); l0[0]=255; l0[1]=255; }
        require(!maskRegion(tie,QSize(2,2),false).contains(QPoint(0,0)));
        // Downsampled mask coarser than the logical grid (mask.width() <
        // size.width()): each mask pixel maps to a 2x2 block of logical cells.
        // A 2x2 mask with only its top-left pixel opaque covers exactly the
        // top-left 2x2 cell block, and nothing else. Pins the generic
        // mask->logical-cell mapping MATEENGINE_MASK_DOWNSCALE relies on.
        QImage coarse(2,2,QImage::Format_Alpha8); coarse.fill(0);
        { uchar *l0=coarse.scanLine(0); l0[0]=255; }
        auto rc=maskRegion(coarse,QSize(4,4),false);
        require(rc.contains(QPoint(0,0)));require(rc.contains(QPoint(1,0)));
        require(rc.contains(QPoint(0,1)));require(rc.contains(QPoint(1,1)));
        require(!rc.contains(QPoint(2,0)));require(!rc.contains(QPoint(3,0)));
        require(!rc.contains(QPoint(0,2)));require(!rc.contains(QPoint(0,3)));
        require(!rc.contains(QPoint(2,2)));require(!rc.contains(QPoint(3,3)));
    }
    // --- DmabufProtocol.h: scalar round-trip + strict validator ---
    {
        uint8_t meta[MATEE_DMABUF_META_SIZE];
        fillValidDmabufMeta(meta);
        require(matee_dmabuf_get_u32(meta,MATEE_DMABUF_OFF_WIDTH)==1920);
        require(matee_dmabuf_get_u32(meta,MATEE_DMABUF_OFF_HEIGHT)==1080);
        require(matee_dmabuf_get_u32(meta,MATEE_DMABUF_OFF_FOURCC)==0x34324241u);
        require(matee_dmabuf_get_u64(meta,MATEE_DMABUF_OFF_MODIFIER)==0x1000000000000000ull);
        require(matee_dmabuf_get_u64(meta,MATEE_DMABUF_OFF_SEQ)==42);
        require(matee_dmabuf_get_f32(meta,MATEE_DMABUF_OFF_LOGICAL_X)==-100.0f);
        require(matee_dmabuf_get_f32(meta,MATEE_DMABUF_OFF_LOGICAL_W)==300.0f);
        require(matee_dmabuf_get_u32(meta,MATEE_DMABUF_OFF_FLAGS)==(MATEE_DMABUF_FLAG_TOPMOST|MATEE_DMABUF_FLAG_FLIP_Y));
        require(std::memcmp(meta+MATEE_DMABUF_OFF_MAGIC,MATEE_DMABUF_MAGIC,8)==0);
        require(matee_dmabuf_valid_meta(meta)==1); // a good payload validates
        // Each field below, corrupted in isolation, must be rejected.
        meta[MATEE_DMABUF_OFF_MAGIC]='X'; require(matee_dmabuf_valid_meta(meta)==0); meta[MATEE_DMABUF_OFF_MAGIC]='M';
        matee_dmabuf_put_u32(meta,MATEE_DMABUF_OFF_VERSION,2); require(matee_dmabuf_valid_meta(meta)==0); matee_dmabuf_put_u32(meta,MATEE_DMABUF_OFF_VERSION,MATEE_DMABUF_VERSION);
        matee_dmabuf_put_u32(meta,MATEE_DMABUF_OFF_WIDTH,0); require(matee_dmabuf_valid_meta(meta)==0); matee_dmabuf_put_u32(meta,MATEE_DMABUF_OFF_WIDTH,1920);
        matee_dmabuf_put_u32(meta,MATEE_DMABUF_OFF_HEIGHT,9000); require(matee_dmabuf_valid_meta(meta)==0); matee_dmabuf_put_u32(meta,MATEE_DMABUF_OFF_HEIGHT,1080);
        matee_dmabuf_put_u32(meta,MATEE_DMABUF_OFF_NPLANES,0); require(matee_dmabuf_valid_meta(meta)==0); matee_dmabuf_put_u32(meta,MATEE_DMABUF_OFF_NPLANES,1);
        matee_dmabuf_put_u32(meta,MATEE_DMABUF_OFF_NPLANES,5); require(matee_dmabuf_valid_meta(meta)==0); matee_dmabuf_put_u32(meta,MATEE_DMABUF_OFF_NPLANES,1);
        matee_dmabuf_put_f32(meta,MATEE_DMABUF_OFF_LOGICAL_W,std::numeric_limits<float>::quiet_NaN()); require(matee_dmabuf_valid_meta(meta)==0); matee_dmabuf_put_f32(meta,MATEE_DMABUF_OFF_LOGICAL_W,300.0f);
        matee_dmabuf_put_f32(meta,MATEE_DMABUF_OFF_LOGICAL_H,0.5f); require(matee_dmabuf_valid_meta(meta)==0); matee_dmabuf_put_f32(meta,MATEE_DMABUF_OFF_LOGICAL_H,400.0f);
        meta[MATEE_DMABUF_OFF_OUTPUT_NAME]=0; require(matee_dmabuf_valid_meta(meta)==0); meta[MATEE_DMABUF_OFF_OUTPUT_NAME]='D';
        require(matee_dmabuf_valid_meta(meta)==1); // restored, validates again
    }
    // --- DmabufProtocol.h: typed envelope round-trip + strict validators ---
    {
        // Build a known-good MASK envelope: type=MASK, seq=7, body = 4x4 alpha.
        uint8_t msg[MATEE_DMABUF_MSG_HEADER_SIZE + MATEE_DMABUF_MASK_HEADER_SIZE + 16];
        std::memset(msg, 0, sizeof(msg));
        std::memcpy(msg + MATEE_DMABUF_MSG_OFF_MAGIC, MATEE_DMABUF_MSG_MAGIC, 8);
        matee_dmabuf_put_u32(msg, MATEE_DMABUF_MSG_OFF_TYPE, MATEE_DMABUF_MSG_TYPE_MASK);
        matee_dmabuf_put_u32(msg, MATEE_DMABUF_MSG_OFF_PAYLOAD_LEN, MATEE_DMABUF_MASK_HEADER_SIZE + 16);
        matee_dmabuf_put_u64(msg, MATEE_DMABUF_MSG_OFF_SEQ, 7);
        uint8_t *body = msg + MATEE_DMABUF_MSG_HEADER_SIZE;
        matee_dmabuf_put_u32(body, MATEE_DMABUF_MASK_OFF_WIDTH, 4);
        matee_dmabuf_put_u32(body, MATEE_DMABUF_MASK_OFF_HEIGHT, 4);
        matee_dmabuf_put_u32(body, MATEE_DMABUF_MASK_OFF_FLIP, 0);
        matee_dmabuf_put_u32(body, MATEE_DMABUF_MASK_OFF_FORMAT, MATEE_DMABUF_MASK_FORMAT_ALPHA8);
        require(matee_dmabuf_msg_valid_envelope(msg)==1);            // good envelope validates
        require(matee_dmabuf_msg_valid_mask_body(body, MATEE_DMABUF_MASK_HEADER_SIZE + 16)==1); // good body validates
        require(matee_dmabuf_msg_total_size(msg)==MATEE_DMABUF_MSG_HEADER_SIZE + MATEE_DMABUF_MASK_HEADER_SIZE + 16);
        // Envelope fields, each corrupted in isolation, must be rejected.
        msg[MATEE_DMABUF_MSG_OFF_MAGIC]='X'; require(matee_dmabuf_msg_valid_envelope(msg)==0); msg[MATEE_DMABUF_MSG_OFF_MAGIC]='M';
        matee_dmabuf_put_u32(msg, MATEE_DMABUF_MSG_OFF_TYPE, 7); require(matee_dmabuf_msg_valid_envelope(msg)==0);
        matee_dmabuf_put_u32(msg, MATEE_DMABUF_MSG_OFF_TYPE, MATEE_DMABUF_MSG_TYPE_MASK);
        matee_dmabuf_put_u32(msg, MATEE_DMABUF_MSG_OFF_PAYLOAD_LEN, MATEE_DMABUF_MASK_HEADER_SIZE - 1); require(matee_dmabuf_msg_valid_envelope(msg)==0);
        matee_dmabuf_put_u32(msg, MATEE_DMABUF_MSG_OFF_PAYLOAD_LEN, MATEE_DMABUF_MASK_HEADER_SIZE + 16);
        // FRAME envelope: payloadLen must be exactly the meta size.
        matee_dmabuf_put_u32(msg, MATEE_DMABUF_MSG_OFF_TYPE, MATEE_DMABUF_MSG_TYPE_FRAME);
        require(matee_dmabuf_msg_valid_envelope(msg)==0);            // MASK payloadLen is wrong for FRAME
        matee_dmabuf_put_u32(msg, MATEE_DMABUF_MSG_OFF_PAYLOAD_LEN, MATEE_DMABUF_META_SIZE);
        require(matee_dmabuf_msg_valid_envelope(msg)==1);            // restored, validates again
        matee_dmabuf_put_u32(msg, MATEE_DMABUF_MSG_OFF_PAYLOAD_LEN, MATEE_DMABUF_META_SIZE - 1); require(matee_dmabuf_msg_valid_envelope(msg)==0);
        matee_dmabuf_put_u32(msg, MATEE_DMABUF_MSG_OFF_PAYLOAD_LEN, MATEE_DMABUF_META_SIZE + 1); require(matee_dmabuf_msg_valid_envelope(msg)==0);
        matee_dmabuf_put_u32(msg, MATEE_DMABUF_MSG_OFF_PAYLOAD_LEN, MATEE_DMABUF_META_SIZE);
        require(matee_dmabuf_msg_total_size(msg)==MATEE_DMABUF_MSG_HEADER_SIZE + MATEE_DMABUF_META_SIZE);
        matee_dmabuf_put_u32(msg, MATEE_DMABUF_MSG_OFF_TYPE, MATEE_DMABUF_MSG_TYPE_MASK);
        matee_dmabuf_put_u32(msg, MATEE_DMABUF_MSG_OFF_PAYLOAD_LEN, MATEE_DMABUF_MASK_HEADER_SIZE + 16);
        // MASK body fields, each corrupted in isolation, must be rejected.
        matee_dmabuf_put_u32(body, MATEE_DMABUF_MASK_OFF_WIDTH, 0); require(matee_dmabuf_msg_valid_mask_body(body, MATEE_DMABUF_MASK_HEADER_SIZE + 16)==0); matee_dmabuf_put_u32(body, MATEE_DMABUF_MASK_OFF_WIDTH, 4);
        matee_dmabuf_put_u32(body, MATEE_DMABUF_MASK_OFF_WIDTH, 9000); require(matee_dmabuf_msg_valid_mask_body(body, MATEE_DMABUF_MASK_HEADER_SIZE + 16)==0); matee_dmabuf_put_u32(body, MATEE_DMABUF_MASK_OFF_WIDTH, 4);
        matee_dmabuf_put_u32(body, MATEE_DMABUF_MASK_OFF_HEIGHT, 0); require(matee_dmabuf_msg_valid_mask_body(body, MATEE_DMABUF_MASK_HEADER_SIZE + 16)==0); matee_dmabuf_put_u32(body, MATEE_DMABUF_MASK_OFF_HEIGHT, 4);
        matee_dmabuf_put_u32(body, MATEE_DMABUF_MASK_OFF_FLIP, 2); require(matee_dmabuf_msg_valid_mask_body(body, MATEE_DMABUF_MASK_HEADER_SIZE + 16)==0); matee_dmabuf_put_u32(body, MATEE_DMABUF_MASK_OFF_FLIP, 0);
        matee_dmabuf_put_u32(body, MATEE_DMABUF_MASK_OFF_FORMAT, 1); require(matee_dmabuf_msg_valid_mask_body(body, MATEE_DMABUF_MASK_HEADER_SIZE + 16)==0); matee_dmabuf_put_u32(body, MATEE_DMABUF_MASK_OFF_FORMAT, MATEE_DMABUF_MASK_FORMAT_ALPHA8);
        require(matee_dmabuf_msg_valid_mask_body(body, MATEE_DMABUF_MASK_HEADER_SIZE + 15)==0); // one alpha byte short
        require(matee_dmabuf_msg_valid_mask_body(body, MATEE_DMABUF_MASK_HEADER_SIZE + 17)==0); // one alpha byte long
        require(matee_dmabuf_msg_valid_mask_body(body, MATEE_DMABUF_MASK_HEADER_SIZE - 1)==0);  // header truncated
        require(matee_dmabuf_msg_valid_mask_body(body, MATEE_DMABUF_MASK_HEADER_SIZE + 16)==1); // restored, validates again
    }
    std::puts("Presenter protocol: input-mask median rule, dma-buf meta, typed envelope passed");
}
