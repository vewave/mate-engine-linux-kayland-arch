/*
 * DmabufSocketListener.h — Unix-socket listener for the zero-copy dma-buf
 * frame transport.
 *
 * The Unity side (libmatee_dmabuf.so) is the client: it connects to the socket
 * path handed to it at runtime and sends each captured frame's dma-buf file
 * descriptors via SCM_RIGHTS alongside a fixed-size metadata payload (see
 * DmabufProtocol.h). This presenter-side listener binds that path, accepts the
 * client, and keeps the connected descriptor so received frames can be handed
 * to the display window and input masked.
 *
 * Each received frame's fds are validated by importing them as an EGLImage on
 * an offscreen EGL context pinned to the NVIDIA dGPU (EGL_EXT_platform_device)
 * and immediately released (destroy image + close fd) so nothing leaks. The
 * display itself happens in the GL window, which receives a dup of the primary
 * fd and imports it on its own context.
 *
 * The listener thread has no GL context of its own, so the import creates
 * one: an offscreen EGL context pinned to the NVIDIA dGPU via
 * EGL_EXT_platform_device. That context is created lazily on the first received
 * fd and, if it cannot be created, import is disabled. The EGL handles are
 * stored as void* (EGLDisplay/EGLContext are
 * typedef'd to void*) so EGL headers stay out of this header.
 *
 * Raw POSIX sockets are used (not QLocalServer/QLocalSocket) because SCM_RIGHTS
 * fd passing requires sendmsg/recvmsg with a control message, which Qt's local
 * socket classes do not expose. QSocketNotifier integrates the raw fd with the
 * Qt event loop.
 */
#pragma once

#include "DmabufReleaseRing.h"

#include <QObject>
#include <QByteArray>
#include <QString>

#include <cstdint>
#include <functional>

class QSocketNotifier;

class DmabufSocketListener final : public QObject {
public:
    // Binds `path` (unlinking any stale socket first) and starts listening for
    // the Unity client. On failure it logs and stays inactive; it never throws.
    explicit DmabufSocketListener(QString path);
    ~DmabufSocketListener() override;

    DmabufSocketListener(const DmabufSocketListener &) = delete;
    DmabufSocketListener &operator=(const DmabufSocketListener &) = delete;

    // Optional display-source hand-off. When set, receiveFrames()
    // dups each frame's primary dma-buf fd and invokes the consumer with the
    // (immutable) metadata payload plus the dup'd fd; the consumer takes
    // ownership of that dup and must close it after importing (or drop it).
    // With no consumer set, the fds are still validated by the listener's own
    // import-then-release path. The callback runs on the thread
    // that owns the listener (the GUI thread), so a consumer that touches Qt
    // objects needs no extra synchronization.
    void setFrameConsumer(std::function<void(const uint8_t *meta, int fd)> consumer) {
        frameConsumer_ = std::move(consumer);
    }

    // Optional MASK-message hand-off. When set, receiveFrames() routes
    // each typed MASK message (alpha bytes, no fd) to this consumer instead of
    // the frame-import path. The consumer receives the alpha payload (width*height
    // bytes, row-major), its dimensions, the flip flag, and the seq it was sampled
    // from. Pure data hand-off: the listener does not retain the buffer (the
    // consumer must copy what it needs). Runs on the listener's thread (GUI), so
    // a consumer that touches Qt objects needs no extra synchronization. Null by
    // default.
    void setMaskConsumer(std::function<void(const uint8_t *alpha, int width, int height,
                                            bool flip, uint64_t seq)> consumer) {
        maskConsumer_ = std::move(consumer);
    }

    // Optional control-data hand-off. When set, handleFrameMessage()
    // extracts control data (logical rect, flags, output name, output x/y) from the meta
    // and invokes this consumer so the presenter can apply placement/flags/output.
    // Runs on the listener's thread (GUI), so a consumer that
    // touches Qt objects needs no extra synchronization. Null by default.
    void setControlConsumer(std::function<void(float logicalX, float logicalY, float logicalW,
                                               float logicalH, uint32_t flags,
                                               const char *outputName,
                                               float outputX, float outputY,
                                               int pixelWidth, int pixelHeight)> consumer) {
        controlConsumer_ = std::move(consumer);
    }

    // Release-back (producer backpressure). Sends an 8-byte
    // little-endian "released seq" notice to the Unity client so it learns the
    // presenter has consumed that frame and may produce the next one. Called by
    // the GL window once it has drawn a dma-buf frame. Best-effort: with no
    // client connected, or a full/closed socket buffer the notice is simply
    // dropped (MSG_NOSIGNAL avoids SIGPIPE); the Unity side pairs this with a
    // timeout fallback so a lost notice never stalls capture.
    void sendReleaseBack(uint64_t seq);

    // Input transport. Sends one input-state message (the "MATEEINP"
    // payload) to the Unity client over
    // this same SEQPACKET socket. The
    // Unity receive thread discriminates it from the 8-byte release-back by its
    // magic + length (>=72 bytes starting with "MATEEINP"), so the release-back
    // wire format is unchanged. Best-effort: with no client connected the
    // message is dropped (MSG_NOSIGNAL avoids SIGPIPE); coalescing bounds the
    // rate and the Unity side treats a gap as "no new input".
    void sendInputMessage(const uint8_t *payload, uint32_t len);

private:
    void onListeningReadable();
    void onClientReadable();
    void closeClient();
    // Pull one frame's payload + fds off the socket, validate, and
    // import-then-release each fd. Loops until the socket is drained (EAGAIN).
    void receiveFrames();
    // Sniff a received message's magic and dispatch it. Legacy MATEEDMB
    // and typed FRAME messages take the fd-import path; typed MASK messages take
    // the maskConsumer_ path. `n` is the byte count recvmsg returned; `fds`/`nFds`
    // are the descriptors extracted from the control message (-1-filled when none).
    // Returns false only when the drain loop should stop (EGL import unavailable).
    bool handleReceivedMessage(const uint8_t *buf, ssize_t n, int *fds, int nFds);
    // The fd-import path shared by legacy and typed FRAME messages: validation is
    // already done by the caller; this imports the fds (EGLImage), hands a dup of
    // the primary fd to frameConsumer_, and keeps the release ring's fd accounting.
    // Returns false when EGL import is unavailable (caller stops draining).
    bool handleFrameMessage(const uint8_t *meta, int *fds, int nFds);
    // Lazily create the offscreen EGL context on the NVIDIA dGPU. Returns true
    // when a context is current and imports can be attempted; false (and logs
    // once) otherwise.
    bool ensureEglContext();
    // Import one frame's fds as an EGLImage and destroy the image right away so
    // no image object is retained. Does NOT close the fds: the caller owns that
    // (the release ring closes the primary fd, extra plane fds are closed inline)
    // so fd lifetime has a single owner.
    void importFrames(const uint8_t *meta, int *fds, int nFds);

    QString path_;
    int listenFd_ = -1;
    int clientFd_ = -1;
    QSocketNotifier *listenNotifier_ = nullptr;
    QSocketNotifier *clientNotifier_ = nullptr;
    bool clientActivityLogged_ = false;
    // Display-source hand-off. Null by default.
    std::function<void(const uint8_t *meta, int fd)> frameConsumer_;
    // MASK-message hand-off. Null by default.
    std::function<void(const uint8_t *alpha, int width, int height, bool flip,
                       uint64_t seq)> maskConsumer_;
    // Control-data hand-off. Null by default.
    std::function<void(float, float, float, float, uint32_t, const char *,
                       float, float, int, int)> controlConsumer_;
    // Reusable receive buffer, pre-sized in the constructor to the
    // largest possible message (envelope + MASK header + max alpha payload).
    // SOCK_SEQPACKET truncates messages larger than the buffer, so it must be
    // big enough before the first recvmsg; sized once, reused every message.
    QByteArray recvBuf_;
    // EGL import state. eglDisplay_/eglContext_ are EGLDisplay/EGLContext
    // (both typedef'd to void*) stored as void* to keep EGL out of this header.
    void *eglDisplay_ = nullptr;
    void *eglContext_ = nullptr;
    bool eglImportReady_ = false;
    bool eglImportDisabled_ = false; // set after a one-time import failure
    unsigned long long importedFrames_ = 0;
    // Bounds the number of in-flight dma-buf fds. The ring owns the fd
    // lifecycle: receiveFrames acquires each frame's primary fd into it, and the
    // ring closes it on release (or drops the oldest when full), so descriptors
    // cannot pile up regardless of producer/consumer speed.
    matee::DmabufReleaseRing ring_;
};
