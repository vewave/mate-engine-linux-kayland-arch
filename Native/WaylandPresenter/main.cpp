#include "FrameProtocol.h"
#include "DmabufSocketListener.h"
#include "DmabufProtocol.h"
#include <LayerShellQt/Shell>
#include <LayerShellQt/Window>
#include <QBuffer>
#include <QDataStream>
#include <QEnterEvent>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QKeyEvent>
#include <QElapsedTimer>
#include <QMouseEvent>
#include <QOpenGLWindow>
#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLBuffer>
#include <GLES2/gl2.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <QRegion>
#include <QScreen>
#include <QPointer>
#include <cmath>
#include <QSurfaceFormat>
#include <QTimer>
#include <QWheelEvent>
#include <QtEndian>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>

namespace {
constexpr int DemoWidth = 500, DemoHeight = 400;
constexpr QRect DemoRect(150, 100, 200, 200);
using namespace MateeFrame;

// All presenter logic (input, poll, mask, handoff, diagnostics) is
// backend-agnostic. The window backend is QOpenGLWindow+GL quad. CRTP keeps the
// concrete type available so the drag-handoff window can be created as the same
// backend.
template <typename Derived, typename Backend>
class PresenterWindowBase : public Backend {
public:
    // Control data arrives on the dma-buf socket meta; the frame file is gone.
    // `production` is true when a socket is configured (Unity
    // is driving): the window stays 1x1 until the first frame applies placement.
    // When false (standalone, no socket) it shows the feasibility-test shape.
    // Input always publishes over the socket via onInputPublish (set by main()
    // when a socket exists); there is no file sink.
    PresenterWindowBase(bool production, bool heapAllocated=false)
        : production_(production), heapAllocated_(heapAllocated) {
        this->setTitle(QStringLiteral("Matee Wayland Presenter"));
        QSurfaceFormat format; format.setAlphaBufferSize(8); this->setFormat(format);
        auto *layer=LayerShellQt::Window::get(this);
        layer->setLayer(LayerShellQt::Window::LayerOverlay);
        LayerShellQt::Window::Anchors anchors(LayerShellQt::Window::AnchorTop);
        anchors.setFlag(LayerShellQt::Window::AnchorLeft);
        layer->setAnchors(anchors);
        layer->setMargins(QMargins(0,0,80,80));
        layer->setExclusiveZone(-1);
        layer->setKeyboardInteractivity(LayerShellQt::Window::KeyboardInteractivityNone);
        layer->setScope(QStringLiteral("matee-wayland-presenter"));
        diagnostics_=qEnvironmentVariableIntValue("MATEENGINE_DRAG_DIAGNOSTICS")==1;
        if (diagnostics_) diagnosticTimer_.start();
        // Mask-arrival diagnostic. When set, offerMask() logs the socket
        // mask arrival rate + last seq every 2 s, so mask delivery can be
        // confirmed to keep running (~15 Hz) independently of the display
        // path. Off by default.
        maskDiag_=qEnvironmentVariableIntValue("MATEENGINE_MASK_DIAG")==1;
        if (maskDiag_) maskDiagTimer_.start();
        if (!production_) { this->resize(DemoWidth, DemoHeight); this->setMask(QRegion(DemoRect)); }
        else {
            this->resize(1, 1); this->setMask(QRegion()); maskTimer_.start();
        }
        // One continuous 250 ms heartbeat does both the liveness publish and
        // the stale-hide check. The stale-hide check keeps its production_
        // guard (demo mode has no frames to go stale) and its handoff_ guard
        // (a drag's release goes to the surface that received its press, so
        // the press-receiving presenter must stay mapped mid-drag).
        heartbeat_.setInterval(250);
        this->connect(&heartbeat_, &QTimer::timeout, this, [this] {
            if (production_ && !inputOnly_ && handoff_==nullptr && frameAge_.isValid() && frameAge_.elapsed()>2000) this->hide();
            publishInput();
        });
        // Input coalescing. Input events mark state dirty instead of
        // publishing synchronously; this timer publishes at a bounded rate
        // while dirty, so the publish rate does not track the input event
        // rate. 8 ms (~125 Hz) is faster than Unity's 60 FPS
        // capture cadence, so coalescing never becomes the latency
        // bottleneck; the worst-case extra staleness is under one frame.
        // Started lazily by markDirty() and stopped after an idle publish,
        // so idle costs no wakeups. Deliberately separate from heartbeat_:
        // the coalesce timer only runs while input is actually changing,
        // while heartbeat_ must run continuously for liveness.
        coalesceTimer_.setInterval(8);
        this->connect(&coalesceTimer_, &QTimer::timeout, this, [this] { dirty_=false; publishInput(); coalesceTimer_.stop(); });
        if (production_) {
            heartbeat_.start();
            // Publish the initial input state once the event loop starts. Safe for
            // both sinks: publishInput() gates itself on having a sink and on frame
            // freshness, and onInputPublish is wired by main() before exec().
            QTimer::singleShot(0, this, [this] { publishInput(); });
        }
    }
    // Entry point for the socket listener's MASK hand-off. Stores the
    // latest alpha mask (coalesced: replaces any previous one) and requests a
    // mask refresh. The listener reuses its receive buffer, so the mask bytes are
    // deep-copied here. Runs on the GUI thread (the listener's QSocketNotifier
    // fires there), so no locking is needed. `seq` identifies the frame the mask
    // was sampled from; apply-on-arrival ignores it for now (kept for logging).
    void offerMask(const uint8_t *alpha, int width, int height, bool flip, uint64_t seq) {
        // Mask-arrival diagnostic (MATEENGINE_MASK_DIAG=1). Log the
        // socket mask arrival rate + last seq every 2 s to confirm masks keep
        // arriving (~15 Hz) independently of the display path.
        // apply-on-arrival ignores seq for matching,
        // but it is logged here to prove production/delivery are not coupled.
        if (maskDiag_) {
            ++maskDiagCount_; lastMaskSeq_=seq;
            const qint64 elapsed=maskDiagTimer_.elapsed();
            if (elapsed>=2000) {
                std::fprintf(stderr,"Matee mask diag: %d masks in %lld ms (%.1f Hz), last seq %llu\n",
                             maskDiagCount_,static_cast<long long>(elapsed),
                             maskDiagCount_*1000.0/static_cast<double>(elapsed),
                             static_cast<unsigned long long>(lastMaskSeq_));
                std::fflush(stderr);
                maskDiagCount_=0; maskDiagTimer_.restart();
            }
        }
        maskFrame_ = QImage(reinterpret_cast<const uchar *>(alpha), width, height,
                            QImage::Format_Alpha8).copy();
        maskFlip_ = flip;
        updateMask();
    }
protected:
    void mousePressEvent(QMouseEvent *e) override {
        updatePointer(e, true, false);
        std::fprintf(stderr, "Matee presenter pointer press at %.1f,%.1f\n", e->position().x(), e->position().y());
        std::fflush(stderr);
    }
    void mouseReleaseEvent(QMouseEvent *e) override {
        updatePointer(e, false, true);
        if (handoff_ && buttons_==0) finishHandoff(e->globalPosition());
    }
    void mouseMoveEvent(QMouseEvent *e) override { updatePointer(e, false, false); }
    bool event(QEvent *event) override {
        if (event->type()==QEvent::Enter) { inside_=true; pointer_=static_cast<QEnterEvent*>(event)->position(); markDirty(); }
        else if (event->type()==QEvent::Leave) { inside_=false; markDirty(); }
        return Backend::event(event);
    }
    void wheelEvent(QWheelEvent *e) override {
        pointer_=e->position();
        const QPoint delta=e->angleDelta().isNull()?e->pixelDelta()*3:e->angleDelta();
        scrollX_+=delta.x(); scrollY_+=delta.y(); markDirty();
    }
    void keyPressEvent(QKeyEvent *e) override {
        if (!keyboardRequested_) return;
        if (e->key()==Qt::Key_Backspace) appendKey(8);
        else if (e->key()==Qt::Key_Delete) appendKey(127);
        else if (e->key()==Qt::Key_Return || e->key()==Qt::Key_Enter) appendKey(13);
        else if (!(e->modifiers() & (Qt::ControlModifier|Qt::AltModifier|Qt::MetaModifier))) {
            const auto text=e->text().toUcs4();
            for (char32_t ch : text) if (ch>=32) appendKey(quint32(ch));
        }
    }
private:
    void finishHandoff(const QPointF &globalPointer) {
        handoff_->inputSequence_=inputSequence_;
        handoff_->buttons_=buttons_;
        handoff_->pointer_=handoff_->mapFromGlobal(globalPointer);
        for (int i=0;i<3;i++) { handoff_->down_[i]=down_[i]; handoff_->up_[i]=up_[i]; }
        handoff_->scrollX_=scrollX_; handoff_->scrollY_=scrollY_;
        handoff_->keyTotal_=keyTotal_; handoff_->keys_=keys_;
        handoff_->heartbeat_.start();
        handoff_->publishInput();
        if (!handoff_->isVisible()) handoff_->show();
        handoff_=nullptr;
        heartbeat_.stop(); coalesceTimer_.stop(); this->hide();
        if (heapAllocated_) this->deleteLater();
        std::fprintf(stderr,"Matee presenter drag handoff completed after button release\n");
    }
    void appendKey(quint32 codepoint) { keys_[keyTotal_++%keys_.size()]=codepoint; markDirty(); }
    static int buttonIndex(Qt::MouseButton button) {
        if (button==Qt::LeftButton) return 0;
        if (button==Qt::RightButton) return 1;
        if (button==Qt::MiddleButton) return 2;
        return -1;
    }
    void updatePointer(QMouseEvent *e, bool pressed, bool released) {
        pointer_=e->position(); buttons_=quint32(e->buttons()); int index=buttonIndex(e->button());
        if (index>=0 && pressed) ++down_[index];
        if (index>=0 && released) ++up_[index];
        markDirty();
    }
    // Coalescing entry point. Level state (pointer, buttons bitmask)
    // is latest-wins and edge state (down_/up_ counters, scroll totals, key
    // ring) is cumulative, so deferring the publish never drops a transition —
    // the next publish carries the accumulated counters/totals/ring. The timer
    // bounds the publish rate regardless of the input event rate; it is
    // started lazily here and stopped after each publish, so idle costs no
    // wakeups. All input events and the timer callback run on the GUI thread,
    // so no locking is needed.
    void markDirty() { dirty_=true; if (!coalesceTimer_.isActive()) coalesceTimer_.start(); }
    void publishInput() {
        // The input sink is the dma-buf socket (onInputPublish), set by
        // main() whenever a socket is configured. Publish only when there is a sink
        // AND, in production, frames are fresh (the 2 s stale gate).
        if (!onInputPublish || (production_ && !inputOnly_ && (!frameAge_.isValid() || frameAge_.elapsed()>2000))) return;
        QByteArray payload;
        {
            // Qt 6 removed the QDataStream(QByteArray*) ctor; serialize through a
            // QBuffer that owns the byte array, then harvest its bytes.
            QBuffer buf(&payload);
            buf.open(QIODevice::WriteOnly);
            QDataStream out(&buf); out.setByteOrder(QDataStream::LittleEndian);
            out.writeRawData("MATEEINP",8); out << quint32(2) << qint32(pointer_.x()*frameWidth_/std::max(1,this->width())) << qint32(pointer_.y()*frameHeight_/std::max(1,this->height()))
                << buttons_ << quint32(inside_) << scrollX_ << scrollY_ << quint32(0) << ++inputSequence_
                << down_[0] << down_[1] << down_[2] << up_[0] << up_[1] << up_[2];
            out << keyTotal_; for (quint32 key : keys_) out << key;
            buf.close();
        }
        onInputPublish(reinterpret_cast<const uint8_t *>(payload.constData()), static_cast<uint32_t>(payload.size()));
    }
public:
    // Input transport. Set by main() to publish input state over the
    // dma-buf socket. When non-null,
    // publishInput() sends the payload through this callback. Null by default (the
    // no-socket demo mode has no input to publish). Runs on the GUI thread, same
    // thread that owns the listener, so the callback needs no extra synchronization.
    std::function<void(const uint8_t *, uint32_t)> onInputPublish;
    // Apply control data from the socket meta. Called by the socket listener's
    // controlConsumer_ when a frame arrives. The control data (placement, flags,
    // output) is carried on the dma-buf meta.
    void applyControlData(float logicalX, float logicalY, float logicalW, float logicalH,
                          uint32_t flags, const char *outputName, float outputX, float outputY,
                          int pixelWidth, int pixelHeight) {
        // Validate logical rect.
        if (!std::isfinite(logicalX) || !std::isfinite(logicalY) || !std::isfinite(logicalW) || !std::isfinite(logicalH) ||
            logicalW<1 || logicalH<1 || logicalW>8192 || logicalH>8192) return;
        // Remember the frame's pixel dimensions so
        // publishInput() can keep mapping the pointer into the same coordinate
        // space the Unity input reader expects. They come from the dma-buf meta.
        if (pixelWidth>0 && pixelHeight>0) { frameWidth_=pixelWidth; frameHeight_=pixelHeight; }
        // Find the output screen by name.
        QScreen *output=nullptr;
        for (auto *candidate : QGuiApplication::screens()) if (candidate->name()==outputName) { output=candidate; break; }
        if (!output) { this->hide(); return; }
        const bool outputChanged=boundOutput_!=output;
        if (outputChanged && buttons_!=0 && onInputPublish) {
            // Wayland sends a drag's release to the surface that received its
            // press. Keep that surface mapped while a new presenter displays
            // the pet on the destination output. Input rides the socket
            // (onInputPublish); carry the same publisher over to the hand-off
            // window so input keeps flowing after the drag completes.
            handoff_=new Derived(production_,true);
            handoff_->onInputPublish=onInputPublish;
            inputOnly_=true;
            frameAge_.restart(); this->update();
            std::fprintf(stderr,"Matee presenter drag handoff waiting for button release\n");
            return;
        }
        if (outputChanged) {
            // wl_layer_surface output is immutable: recreate the role on migration.
            this->hide(); this->destroy();
            this->setGeometry(QRect(QPoint(qRound(logicalX),qRound(logicalY)),QSize(qRound(logicalW),qRound(logicalH))));
            this->setScreen(output); boundOutput_=output;
        }
        const QSize logicalSize(qRound(logicalW),qRound(logicalH));
        const bool sizeChanged=this->size()!=logicalSize;
        if (sizeChanged) this->resize(logicalSize);
        auto *layer=LayerShellQt::Window::get(this);
        const QMargins margins(qRound(logicalX-outputX),qRound(logicalY-outputY),0,0);
        if (margins!=margins_ || outputChanged) { margins_=margins; layer->setMargins(margins_); if (diagnostics_) ++marginChanges_; }
        const bool seated=(flags&8u)!=0;
        const bool topmost=(flags&1u)!=0;
        flipVertical_=(flags&2u)!=0;
        const bool keyboardRequested=(flags&4u)!=0;
        if (keyboardRequested!=keyboardRequested_) {
            keyboardRequested_=keyboardRequested;
            layer->setKeyboardInteractivity(keyboardRequested?LayerShellQt::Window::KeyboardInteractivityOnDemand:
                                    LayerShellQt::Window::KeyboardInteractivityNone);
        }
        if (topmost!=topmost_) {
            topmost_=topmost;
            // Layer-shell has no ordinary-window layer. Bottom permits normal
            // application windows to cover Matee; overlay implements topmost.
            layer->setLayer(topmost_?LayerShellQt::Window::LayerOverlay:LayerShellQt::Window::LayerBottom);
        }
        // Updating a large Wayland input region every animation frame is
        // expensive. Fifteen updates per second keeps hit testing responsive
        // while allowing presentation to run at a higher rate.
        if (sizeChanged || seated || outputChanged || maskTimer_.elapsed()>=66) { updateMask(); maskTimer_.restart(); }
        if (diagnostics_) {
            const qint64 now=diagnosticTimer_.elapsed();
            if (lastFrameAt_>0) maxFrameGapMs_=std::max(maxFrameGapMs_,now-lastFrameAt_);
            lastFrameAt_=now; ++diagnosticFrames_;
            if (now-lastReportAt_>=2000) {
                if (marginChanges_>0)
                    std::fprintf(stderr,"Matee drag presenter: frames %d, position changes %d, max frame gap %lld ms / %lld ms\n",
                                 diagnosticFrames_,marginChanges_,static_cast<long long>(maxFrameGapMs_),static_cast<long long>(now-lastReportAt_));
                lastReportAt_=now; diagnosticFrames_=marginChanges_=0; maxFrameGapMs_=0;
            }
        }
        frameAge_.restart();
        if (!this->isVisible()) { this->show(); }
        this->update();
    }
    void updateMask() {
        // The socket mask is the only input-region source. Until the first
        // socket mask arrives the region stays empty (window input-transparent).
        // The socket mask is produced
        // on Unity's own 15 Hz clock and is NOT gated by display pacing, so it
        // arrives promptly. The median rule lives in maskRegion()/
        // cellCoveredMedian() (FrameProtocol.h).
        QRegion next;
        if (!maskFrame_.isNull()) next=maskRegion(maskFrame_,this->size(),maskFlip_);
        const bool transparent=next.isEmpty();
        if (transparent!=inputTransparent_) {
            inputTransparent_=transparent;
            this->setFlag(Qt::WindowTransparentForInput,inputTransparent_);
        }
        if (next!=mask_) {
            mask_=next;
            // An empty QWindow mask means "no mask" (the full window), not an
            // empty Wayland input region. Use Qt's explicit input-transparent
            // flag for a fully transparent frame.
            if (!mask_.isEmpty()) this->setMask(mask_);
        }
    }
protected:
    // dma-buf is the only display source. These remember the frame's pixel
    // dimensions from the socket meta so publishInput() keeps mapping the pointer
    // into the coordinate space the Unity input reader expects.
    int frameWidth_=0, frameHeight_=0;
    bool flipVertical_=true, inputOnly_=false;
    // dma-buf consumption is the liveness heartbeat — the GL window
    // calls this after each successful dma-buf draw so frameAge_ never goes stale
    // (window not hidden by the 2 s rule, input keeps flowing).
    void noteFrameAlive() { frameAge_.restart(); }
private:
    QPointer<QScreen> boundOutput_;
    bool production_; QTimer heartbeat_, coalesceTimer_; bool dirty_=false; QElapsedTimer maskTimer_, frameAge_; QRegion mask_;
    // Latest alpha mask supplied over the dma-buf socket.
    // maskFlip_ is the MASK message's flip flag.
    QImage maskFrame_; bool maskFlip_=false;
    quint64 sequence_=0, inputSequence_=0; QPointF pointer_; quint32 buttons_=0, down_[3]{}, up_[3]{};
    std::array<quint32,64> keys_{}; quint32 keyTotal_=0; bool keyboardRequested_=false;
    qint32 scrollX_=0, scrollY_=0; QMargins margins_; QElapsedTimer diagnosticTimer_;
    qint64 lastFrameAt_=0, lastReportAt_=0, maxFrameGapMs_=0; int diagnosticFrames_=0, marginChanges_=0;
    Derived *handoff_=nullptr;
    bool inside_=false, topmost_=true, inputTransparent_=false, diagnostics_=false;
    // Mask-arrival diagnostic state (see MATEENGINE_MASK_DIAG in ctor).
    bool maskDiag_=false; int maskDiagCount_=0; QElapsedTimer maskDiagTimer_; quint64 lastMaskSeq_=0;
    bool heapAllocated_=false;
};

// EGL entry points for importing a received dma-buf fd on the
// window's OWN context. Resolved once via eglGetProcAddress (they are not
// exported by libEGL on all drivers). Stored as plain function pointers so no
// EGL handle leaks into the class layout beyond void*.
typedef EGLImage (*PFNCreateImageWindow)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *);
typedef EGLBoolean (*PFNDestroyImageWindow)(EGLDisplay, EGLImage);
typedef void (*PFNGlEGLImageTargetTexture2DOES)(GLenum, void *);

// GL backend. QOpenGLWindow gives a dmabuf-backed swapchain
// (no wl_shm blit); the frame is drawn as a premultiplied-alpha GL quad.
// dma-buf import is the ONLY display source — there is no
// readback or demo-ellipse fallback. Transparent clear, nothing on
// inputOnly_, the imported frame otherwise (blank until the first frame).
class PresenterGlWindow final : public PresenterWindowBase<PresenterGlWindow, QOpenGLWindow> {
public:
    using PresenterWindowBase::PresenterWindowBase;
    // Entry point for the socket listener's fd hand-off. Takes
    // ownership of `fd` (closing any previously pending one so at most one is
    // ever in flight), stashes it with its metadata, and requests a repaint so
    // paintGL imports+draws it on this window's context. Runs on the GUI thread
    // (the listener's QSocketNotifier fires there), so no locking is needed.
    void offerDmabuf(const uint8_t *meta, int fd) {
        if (pendingDmabufFd_ >= 0) ::close(pendingDmabufFd_);
        pendingDmabufFd_ = fd;
        std::memcpy(pendingMeta_.data(), meta, MATEE_DMABUF_META_SIZE);
        this->update();
    }
    // Set by main() to notify the socket listener once this window has
    // drawn a dma-buf frame, so the listener can send the release-back (seq) to
    // Unity — producer backpressure. Null by default (no release-back). Called on
    // the GUI thread from paintGL, same thread that owns the listener.
    std::function<void(uint64_t seq)> onFrameConsumed;
protected:
    void initializeGL() override {
        QOpenGLFunctions *f=context()->functions();
        f->initializeOpenGLFunctions();
        static const float kVerts[]={
            -1.f,-1.f, 0.f,1.f,
             1.f,-1.f, 1.f,1.f,
            -1.f, 1.f, 0.f,0.f,
             1.f, 1.f, 1.f,0.f,
        };
        m_vbo.create(); m_vbo.bind(); m_vbo.allocate(kVerts,sizeof(kVerts));
        m_prog.addShaderFromSourceCode(QOpenGLShader::Vertex,
            "attribute vec2 aPos;attribute vec2 aUv;varying vec2 vUv;uniform float uFlipY;"
            "void main(){vUv=vec2(aUv.x,mix(aUv.y,1.0-aUv.y,uFlipY));gl_Position=vec4(aPos,0.0,1.0);}");
        m_prog.addShaderFromSourceCode(QOpenGLShader::Fragment,
            "precision mediump float;varying vec2 vUv;uniform sampler2D tex;"
            "void main(){gl_FragColor=texture2D(tex,vUv);}");
        m_prog.link(); m_prog.bind();
        m_prog.enableAttributeArray("aPos");
        m_prog.setAttributeBuffer("aPos",GL_FLOAT,0,2,16);
        m_prog.enableAttributeArray("aUv");
        m_prog.setAttributeBuffer("aUv",GL_FLOAT,8,2,16);
        m_prog.release(); m_vbo.release();
        f->glDisable(GL_DEPTH_TEST);
        // Capture this window's OWN EGLDisplay for dma-buf import and
        // resolve the EGL/GLES entry points. The window's own context is
        // the import context (no cross-display sharing needed).
        eglDpy_ = eglGetCurrentDisplay();
        createImage_ = (PFNCreateImageWindow)eglGetProcAddress("eglCreateImageKHR");
        destroyImage_ = (PFNDestroyImageWindow)eglGetProcAddress("eglDestroyImageKHR");
        imageTarget_ = (PFNGlEGLImageTargetTexture2DOES)eglGetProcAddress("glEGLImageTargetTexture2DOES");
        f->glGenTextures(1,&m_dmabufTex);
        f->glBindTexture(GL_TEXTURE_2D,m_dmabufTex);
        f->glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
        f->glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
        f->glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
        f->glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
        std::fprintf(stderr,"Matee presenter GL backend initialized (vendor=%s)\n",
                     reinterpret_cast<const char*>(f->glGetString(GL_VENDOR)));
    }
    void resizeGL(int w,int h) override {
        // Qt6 passes LOGICAL pixels to resizeGL, but the GL
        // framebuffer (and thus glViewport) is in PHYSICAL pixels: it is
        // logicalSize * devicePixelRatio. Setting the viewport to the raw
        // logical w/h would cover only the bottom-left 1/dpr^2 of the
        // framebuffer (a quarter at dpr=2), shrinking and misplacing the
        // frame. Scale by the device pixel ratio so the quad fills the whole
        // framebuffer — this is the presenter-side aliasing fix (1:1 texel
        // mapping).
        const qreal dpr=this->devicePixelRatioF();
        context()->functions()->glViewport(0,0,qRound(w*dpr),qRound(h*dpr));
    }
    // The GL path owns commits. On every expose (initial show, or
    // re-show after the stale-frame hide / drag handoff) force a repaint so the
    // frame is re-uploaded and committed via swapBuffers — never a stale or
    // blank surface, and never a Qt shm blit.
    void exposeEvent(QExposeEvent *e) override {
        QOpenGLWindow::exposeEvent(e);
        if (this->isExposed()) this->update();
    }
    void paintGL() override {
        QOpenGLFunctions *f=context()->functions();
        f->glClearColor(0.f,0.f,0.f,0.f);
        f->glClear(GL_COLOR_BUFFER_BIT);
        if (inputOnly_) return;
        const float flip=flipVertical_?1.f:0.f;
        // dma-buf is the ONLY display source. A new frame is
        // imported+drawn; when none is pending the last imported texture is
        // redrawn so an idle pet never blanks between frames; before the first
        // frame ever arrives there is nothing to draw and the surface stays
        // transparent ("let the image die" on catastrophic failure).
        if (importDmabuf(f)) {
            frameImported_=true;
            f->glBindTexture(GL_TEXTURE_2D,m_dmabufTex);
            // This frame's buffer has now been drawn; tell the listener
            // so it can release the seq back to Unity (producer backpressure).
            // importDmabuf leaves pendingMeta_ intact.
            if (onFrameConsumed)
                onFrameConsumed(matee_dmabuf_get_u64(pendingMeta_.data(), MATEE_DMABUF_OFF_SEQ));
            // A successful dma-buf draw is itself a liveness signal.
            // Restart the heartbeat so the presenter is not hidden by the 2 s
            // no-frame rule.
            noteFrameAlive();
        } else if (frameImported_) {
            // Idle: redraw the last imported frame (the texture retains its buffer
            // after import). Deliberately no noteFrameAlive() here — only a NEW
            // frame is a liveness signal, so the 2 s hide rule still fires if
            // Unity truly dies.
            f->glBindTexture(GL_TEXTURE_2D,m_dmabufTex);
        } else {
            return; // nothing imported yet; leave the cleared transparent surface
        }
        m_prog.bind();
        m_prog.setUniformValue("uFlipY",flip);
        f->glEnable(GL_BLEND);
        f->glBlendFunc(GL_ONE,GL_ONE_MINUS_SRC_ALPHA);
        m_vbo.bind();
        f->glDrawArrays(GL_TRIANGLE_STRIP,0,4);
        m_vbo.release(); m_prog.release();
    }
private:
    // Import the pending dma-buf fd on this window's OWN context and
    // bind it to m_dmabufTex. Consumes pendingDmabufFd_ (closes it) in every
    // path so the descriptor can never leak. Returns true when a new frame was
    // imported and the dma-buf texture bound; false means no new frame was drawn
    // (the caller keeps the last frame, or stays blank before the first one).
    // Sequence:
    // eglCreateImageKHR(EGL_NO_CONTEXT) on the window's display, close our fd
    // copy (the image retains it), bind via glEGLImageTargetTexture2DOES, then
    // destroy the image (the texture retains the buffer). Only single-plane
    // buffers are importable here (the hand-off carries plane 0's fd); a
    // multi-plane frame reports nplanes!=1 and the last frame is kept.
    // Known limitation (online review #11; accepted, deliberately not fixed):
    // the listener validates up to 4 planes but display imports only plane 0,
    // so a multi-plane buffer validates yet fails to display. The producer
    // emits single-plane RGBA8888, so planes 1-3 are never exercised today;
    // multi-plane would only appear for YUV/tiled sources. The graceful
    // fallback (keep the last frame and log the reason) covers the unexpected
    // case, so this is latent with no present impact.
    bool importDmabuf(QOpenGLFunctions *f) {
        if (pendingDmabufFd_ < 0) return false;
        const int fd = pendingDmabufFd_;
        pendingDmabufFd_ = -1;
        bool ok = false;
        EGLImage img = EGL_NO_IMAGE; // hoisted so the failure log can name the reason
        const uint8_t *meta = pendingMeta_.data();
        const uint32_t nplanes = matee_dmabuf_get_u32(meta, MATEE_DMABUF_OFF_NPLANES);
        if (eglDpy_ != EGL_NO_DISPLAY && createImage_ && imageTarget_ && nplanes == 1) {
            EGLint attrs[64];
            int n = 0;
            attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
            attrs[n++] = static_cast<EGLint>(matee_dmabuf_get_u32(meta, MATEE_DMABUF_OFF_FOURCC));
            attrs[n++] = EGL_WIDTH;
            attrs[n++] = static_cast<EGLint>(matee_dmabuf_get_u32(meta, MATEE_DMABUF_OFF_WIDTH));
            attrs[n++] = EGL_HEIGHT;
            attrs[n++] = static_cast<EGLint>(matee_dmabuf_get_u32(meta, MATEE_DMABUF_OFF_HEIGHT));
            attrs[n++] = EGL_DMA_BUF_PLANE0_FD_EXT;
            attrs[n++] = fd;
            attrs[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
            attrs[n++] = static_cast<EGLint>(matee_dmabuf_get_u32(meta, MATEE_DMABUF_OFF_OFFSETS));
            attrs[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
            attrs[n++] = static_cast<EGLint>(matee_dmabuf_get_u32(meta, MATEE_DMABUF_OFF_STRIDES));
            const uint64_t modifier = matee_dmabuf_get_u64(meta, MATEE_DMABUF_OFF_MODIFIER);
            attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
            attrs[n++] = static_cast<EGLint>(modifier & 0xFFFFFFFFu);
            attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
            attrs[n++] = static_cast<EGLint>(modifier >> 32);
            attrs[n++] = EGL_NONE;
            img = createImage_(eglDpy_, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
            if (img != EGL_NO_IMAGE) {
                f->glBindTexture(GL_TEXTURE_2D, m_dmabufTex);
                imageTarget_(GL_TEXTURE_2D, reinterpret_cast<void *>(img));
                const GLenum te = f->glGetError();
                if (destroyImage_) destroyImage_(eglDpy_, img); // texture retains the buffer
                ok = (te == GL_NO_ERROR);
            }
        }
        ::close(fd); // the image retains the fd; the window no longer needs our copy
        if (!ok) {
            // This is the real-failure case — a frame
            // was pending but could not be imported. The idle case (no frame pending)
            // returned early above and is not counted.
            ++importFailures_;
            const char *reason=(eglDpy_==EGL_NO_DISPLAY || !createImage_ || !imageTarget_)
                ? "EGL import unavailable"
                : (nplanes!=1 ? "multi-plane buffer (only plane 0's fd is handed off)"
                              : (img==EGL_NO_IMAGE ? "eglCreateImageKHR failed" : "GL error binding image"));
            std::fprintf(stderr,"Matee dmabuf import failure #%lld: %s\n",static_cast<long long>(importFailures_),reason);
        }
        return ok;
    }
    bool frameImported_=false; // True once at least one dma-buf frame was imported
    QOpenGLShaderProgram m_prog;
    QOpenGLBuffer m_vbo{QOpenGLBuffer::VertexBuffer};
    GLuint m_dmabufTex=0; // Texture bound to the imported dma-buf
    // dma-buf import state. eglDpy_ is the window's own EGLDisplay
    // (captured in initializeGL via eglGetCurrentDisplay); the function pointers
    // are resolved once there. pendingDmabufFd_ is an fd handed off by the socket
    // listener (this window owns it until import or close); pendingMeta_ is its
    // immutable metadata payload.
    EGLDisplay eglDpy_ = EGL_NO_DISPLAY;
    PFNCreateImageWindow createImage_ = nullptr;
    PFNDestroyImageWindow destroyImage_ = nullptr;
    PFNGlEGLImageTargetTexture2DOES imageTarget_ = nullptr;
    int pendingDmabufFd_ = -1;
    std::array<uint8_t, MATEE_DMABUF_META_SIZE> pendingMeta_{};
    // Count real dma-buf import failures (a frame
    // was pending but importDmabuf returned false), each logged with its reason.
    qint64 importFailures_=0;
    ~PresenterGlWindow() override {
        if (pendingDmabufFd_ >= 0) { ::close(pendingDmabufFd_); pendingDmabufFd_ = -1; }
    }
};
}

int main(int argc, char **argv) {
    LayerShellQt::Shell::useLayerShell(); QGuiApplication app(argc,argv);
    QGuiApplication::setApplicationName(QStringLiteral("matee-wayland-presenter"));
    if (QGuiApplication::platformName()!=QStringLiteral("wayland")) {
        std::fprintf(stderr,"Matee presenter requires Qt Wayland; active platform is %s\n",qPrintable(QGuiApplication::platformName())); return 2; }
    // Control data rides the dma-buf meta; there is no frame file.
    // A socket means Unity is driving, so
    // the window runs in production mode; no socket means standalone demo.
    QString socketPath; QStringList args=QGuiApplication::arguments();
    for (int i=1;i<args.size();++i) {
        if (args.at(i)==QStringLiteral("--socket") && i+1<args.size()) socketPath=args.at(++i);
        else { std::fprintf(stderr,"Usage: %s [--socket PATH]\n",argv[0]); return 2; }
    }
    // When --socket is
    // given the listener binds and waits for the Unity client.
    std::unique_ptr<DmabufSocketListener> dmabufListener;
    if (!socketPath.isEmpty()) dmabufListener=std::make_unique<DmabufSocketListener>(socketPath);
    // The GL-quad backend (dmabuf-backed swapchain) is the ONLY backend. The
    // listener's dma-buf fds are handed to the window so it
    // imports+draws them on its own context (zero-copy display source).
    std::unique_ptr<QWindow> window;
    auto *glWindow=new PresenterGlWindow(!socketPath.isEmpty());
    window.reset(glWindow);
    if (dmabufListener) {
        dmabufListener->setFrameConsumer([glWindow](const uint8_t *meta, int fd){ glWindow->offerDmabuf(meta,fd); });
        // Control data comes from the socket meta. The controlConsumer_ is invoked when a frame
        // arrives, applying placement/flags/output.
        dmabufListener->setControlConsumer([glWindow](float lx, float ly, float lw, float lh,
                                                       uint32_t flags, const char *outputName,
                                                       float ox, float oy, int pw, int ph) {
            glWindow->applyControlData(lx, ly, lw, lh, flags, outputName, ox, oy, pw, ph);
        });
        // MASK messages ride the always-fresh dma-buf socket (not gated by
        // display pacing), which is what keeps the input mask from freezing. The
        // GL window is the only consumer; MASK messages would be dropped otherwise.
        dmabufListener->setMaskConsumer([glWindow](const uint8_t *alpha, int width, int height, bool flip, uint64_t seq){
            glWindow->offerMask(alpha, width, height, flip, seq);
        });
        // When the GL window draws a dma-buf frame, release the seq back
        // to Unity over the same socket so it knows it may produce the next frame
        // (producer backpressure). The raw listener pointer is valid for the whole
        // app lifetime (both are owned here in main).
        DmabufSocketListener *listener=dmabufListener.get();
        glWindow->onFrameConsumed=[listener](uint64_t seq){ listener->sendReleaseBack(seq); };
        // Input state rides this same socket.
        // publishInput() routes through this callback
        // (production always has a socket). The raw listener pointer is valid for
        // the whole app lifetime (both owned here in main).
        glWindow->onInputPublish=[listener](const uint8_t *payload, uint32_t len){ listener->sendInputMessage(payload,len); };
    }
    window->show(); return app.exec();
}
