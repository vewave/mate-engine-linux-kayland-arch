/*
 * DmabufSocketListener.cpp — dma-buf socket transport.
 *
 * The listener binds the socket, accepts the Unity client, and each readable
 * event runs recvmsg() to pull one message: either a frame's metadata payload
 * (DmabufProtocol.h) plus its dma-buf file descriptors (SCM_RIGHTS control
 * message), or a MASK control message. Frame fds are validated by importing
 * them as an EGLImage — then immediately destroying the image and closing the
 * fd so nothing is retained between frames; the primary fd of a valid frame is
 * handed to the display window (see setFrameConsumer) for import on its own
 * context.
 *
 * The validation import needs a GL context, and the listener thread has none,
 * so it creates one itself: an offscreen EGL context pinned to the NVIDIA dGPU
 * through EGL_EXT_platform_device (found by enumerating EGL devices and
 * matching the vendor string). It is created lazily on the first received fd;
 * if it cannot be created, import is disabled. The import attribute list must
 * carry the buffer's dma-buf modifier
 * (EGL_DMA_BUF_PLANE*_MODIFIER_LO/HI_EXT) or NVIDIA rejects it with
 * EGL_BAD_PARAMETER.
 *
 * Raw POSIX sockets are used (not QLocalServer/QLocalSocket) because SCM_RIGHTS
 * fd passing requires sendmsg/recvmsg with a control message, which Qt's local
 * socket classes do not expose. QSocketNotifier integrates the raw fd with the
 * Qt event loop.
 */
#include "DmabufSocketListener.h"
#include "DmabufProtocol.h"

#include <QSocketNotifier>

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <fcntl.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

namespace {
// SOCK_SEQPACKET preserves message boundaries, so each recvmsg gets exactly one
// frame's metadata payload plus its fds — no manual framing needed.
constexpr int kSocketType = SOCK_SEQPACKET;
// Log the first imported frame in full, then a one-line summary every
// kLogInterval frames so the log stays readable during long runs.
constexpr unsigned long long kLogInterval = 60;
// Safety cap on how many queued frames one readable event drains, so a burst
// cannot spin the event loop unboundedly.
constexpr int kMaxDrainPerEvent = 128;
// Required AF_UNIX socket-buffer size so a full inline MASK message is
// deliverable on the accepted client socket (see MATEE_DMABUF_SOCKET_BUF_SIZE).
constexpr int gPresenterSocketBufSize = MATEE_DMABUF_SOCKET_BUF_SIZE;
// MATEE_DMABUF_MAX_PLANES is an unsigned literal; keep an int twin so loop
// counters compare without -Wsign-compare noise.
constexpr int kMaxPlanes = static_cast<int>(MATEE_DMABUF_MAX_PLANES);

typedef EGLDisplay (*PFNGetPlatformDisplay)(EGLenum, void *, const EGLint *);
typedef EGLBoolean (*PFNQueryDevices)(EGLint, EGLDeviceEXT *, EGLint *);
typedef EGLImage (*PFNCreateImage)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *);
typedef EGLBoolean (*PFNDestroyImage)(EGLDisplay, EGLImage);
} // namespace

DmabufSocketListener::DmabufSocketListener(QString path) : path_(std::move(path))
{
    if (path_.isEmpty()) {
        std::fprintf(stderr, "[matee-presenter] dmabuf socket: empty path, listener disabled\n");
        return;
    }
    // Pre-size the receive buffer to the largest possible message
    // (envelope + MASK header + max alpha payload). SOCK_SEQPACKET truncates a
    // message that does not fit the buffer and drops the overflow, so the buffer
    // must be big enough before the first recvmsg. One allocation, reused for
    // every message; legacy/FRAME messages simply use less of it.
    recvBuf_.resize(int(MATEE_DMABUF_MSG_HEADER_SIZE + MATEE_DMABUF_MASK_HEADER_SIZE +
                        MATEE_DMABUF_MAX_MASK_BYTES));
    // A stale socket file from a previous crash would make bind() fail with
    // EADDRINUSE; unlink it first. Harmless if it does not exist.
    ::unlink(path_.toUtf8().constData());

    listenFd_ = ::socket(AF_UNIX, kSocketType, 0);
    if (listenFd_ < 0) {
        std::fprintf(stderr, "[matee-presenter] dmabuf socket: socket() failed: %s\n", std::strerror(errno));
        return;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const QByteArray native = path_.toUtf8();
    if (static_cast<size_t>(native.size()) >= sizeof(addr.sun_path)) {
        std::fprintf(stderr, "[matee-presenter] dmabuf socket: path too long: %s\n", qPrintable(path_));
        ::close(listenFd_);
        listenFd_ = -1;
        return;
    }
    std::memcpy(addr.sun_path, native.constData(), size_t(native.size()) + 1);
    if (::bind(listenFd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        std::fprintf(stderr, "[matee-presenter] dmabuf socket: bind(%s) failed: %s\n",
                     qPrintable(path_), std::strerror(errno));
        ::close(listenFd_);
        listenFd_ = -1;
        return;
    }
    if (::listen(listenFd_, 4) != 0) {
        std::fprintf(stderr, "[matee-presenter] dmabuf socket: listen() failed: %s\n", std::strerror(errno));
        ::close(listenFd_);
        listenFd_ = -1;
        ::unlink(path_.toUtf8().constData());
        return;
    }
    listenNotifier_ = new QSocketNotifier(listenFd_, QSocketNotifier::Read, this);
    connect(listenNotifier_, &QSocketNotifier::activated, this, [this] { onListeningReadable(); });
    std::fprintf(stderr, "[matee-presenter] dmabuf socket: listening on %s\n", qPrintable(path_));
}

DmabufSocketListener::~DmabufSocketListener()
{
    closeClient();
    if (listenFd_ >= 0) {
        ::close(listenFd_);
        listenFd_ = -1;
    }
    if (!path_.isEmpty())
        ::unlink(path_.toUtf8().constData());
    // Tear down the EGL context we created for import, if any.
    EGLDisplay dpy = static_cast<EGLDisplay>(eglDisplay_);
    if (dpy != EGL_NO_DISPLAY) {
        EGLContext ctx = static_cast<EGLContext>(eglContext_);
        if (ctx != EGL_NO_CONTEXT)
            eglDestroyContext(dpy, ctx);
        eglTerminate(dpy);
    }
    eglDisplay_ = nullptr;
    eglContext_ = nullptr;
}

void DmabufSocketListener::onListeningReadable()
{
    if (listenFd_ < 0)
        return;
    const int fd = ::accept(listenFd_, nullptr, nullptr);
    if (fd < 0) {
        // Transient (EAGAIN/ECONNABORTED): the notifier will fire again. Log
        // real errors once so they are diagnosable without spamming every frame.
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != ECONNABORTED)
            std::fprintf(stderr, "[matee-presenter] dmabuf socket: accept() failed: %s\n", std::strerror(errno));
        return;
    }
    closeClient(); // a reconnecting client replaces the previous connection
    clientFd_ = fd;
    clientActivityLogged_ = false;
    // Size the receive buffer so a full inline MASK message fits. The
    // default AF_UNIX buffer (~208 KB) is too small for a 1.5 MiB mask and
    // SOCK_SEQPACKET would not deliver it; see MATEE_DMABUF_SOCKET_BUF_SIZE.
    // Set before the fd is used so the first arriving mask is deliverable.
    ::setsockopt(clientFd_, SOL_SOCKET, SO_RCVBUF, &gPresenterSocketBufSize, sizeof(gPresenterSocketBufSize));
    // Non-blocking so receiveFrames() can drain queued frames and stop on
    // EAGAIN instead of blocking the event loop.
    const int flags = ::fcntl(clientFd_, F_GETFL, 0);
    if (flags >= 0)
        ::fcntl(clientFd_, F_SETFL, flags | O_NONBLOCK);
    clientNotifier_ = new QSocketNotifier(clientFd_, QSocketNotifier::Read, this);
    connect(clientNotifier_, &QSocketNotifier::activated, this, [this] { onClientReadable(); });
    std::fprintf(stderr, "[matee-presenter] dmabuf socket: Unity client connected (fd=%d)\n", clientFd_);
}

void DmabufSocketListener::onClientReadable()
{
    receiveFrames();
}

void DmabufSocketListener::closeClient()
{
    if (clientNotifier_) {
        clientNotifier_->deleteLater();
        clientNotifier_ = nullptr;
    }
    if (clientFd_ >= 0) {
        ::close(clientFd_);
        clientFd_ = -1;
    }
}

void DmabufSocketListener::sendReleaseBack(uint64_t seq)
{
    if (clientFd_ < 0)
        return;
    // 8-byte little-endian payload; SEQPACKET keeps it one discrete message.
    // Explicit LE encoding (not a raw struct send) keeps the wire format stable
    // regardless of host endianness and matches the Unity reader.
    uint8_t buf[8];
    for (int i = 0; i < 8; ++i)
        buf[i] = static_cast<uint8_t>((seq >> (8 * i)) & 0xFFu);
    // Best-effort. MSG_NOSIGNAL so a client that closed does not raise SIGPIPE.
    // EAGAIN/EPIPE/ENOENT are all non-fatal: the Unity side has a timeout
    // fallback, so a dropped notice only delays its next frame by one interval.
    const ssize_t n = ::send(clientFd_, buf, sizeof(buf), MSG_NOSIGNAL);
    (void)n;
}

void DmabufSocketListener::sendInputMessage(const uint8_t *payload, uint32_t len)
{
    if (clientFd_ < 0 || payload == nullptr || len == 0)
        return;
    // One input-state message per publish. SEQPACKET keeps it one
    // discrete message; the Unity receive thread tells it apart from the 8-byte
    // release-back by its "MATEEINP" magic + length. Best-effort like
    // sendReleaseBack: MSG_NOSIGNAL, and EAGAIN/EPIPE/ENOENT are non-fatal
    // (coalescing bounds the rate; a dropped message just delays input by one
    // publish interval).
    const ssize_t n = ::send(clientFd_, payload, len, MSG_NOSIGNAL);
    (void)n;
}

bool DmabufSocketListener::ensureEglContext()
{
    if (eglImportReady_)
        return true;
    if (eglImportDisabled_)
        return false;

    PFNGetPlatformDisplay getPlatform =
        (PFNGetPlatformDisplay)eglGetProcAddress("eglGetPlatformDisplayEXT");
    PFNQueryDevices queryDevices =
        (PFNQueryDevices)eglGetProcAddress("eglQueryDevicesEXT");
    if (!getPlatform || !queryDevices) {
        std::fprintf(stderr, "[matee-presenter] dmabuf import: missing EGL device-query "
                     "entry points; import disabled\n");
        eglImportDisabled_ = true;
        return false;
    }

    // Enumerate EGL devices and pick the NVIDIA one (the dGPU Unity renders on).
    EGLDeviceEXT devices[16];
    EGLint num = 0;
    if (!queryDevices(16, devices, &num) || num <= 0) {
        std::fprintf(stderr, "[matee-presenter] dmabuf import: eglQueryDevicesEXT failed; "
                     "import disabled\n");
        eglImportDisabled_ = true;
        return false;
    }
    EGLDeviceEXT nvidia = EGL_NO_DEVICE_EXT;
    for (EGLint i = 0; i < num && nvidia == EGL_NO_DEVICE_EXT; ++i) {
        EGLDisplay d = getPlatform(EGL_PLATFORM_DEVICE_EXT, devices[i], nullptr);
        if (d == EGL_NO_DISPLAY)
            continue;
        EGLint maj, min;
        if (!eglInitialize(d, &maj, &min)) {
            eglTerminate(d);
            continue;
        }
        const char *vendor = eglQueryString(d, EGL_VENDOR);
        if (vendor && std::strstr(vendor, "NVIDIA"))
            nvidia = devices[i];
        eglTerminate(d);
    }
    if (nvidia == EGL_NO_DEVICE_EXT) {
        std::fprintf(stderr, "[matee-presenter] dmabuf import: no NVIDIA EGL device found; "
                     "import disabled\n");
        eglImportDisabled_ = true;
        return false;
    }

    EGLDisplay dpy = getPlatform(EGL_PLATFORM_DEVICE_EXT, nvidia, nullptr);
    if (dpy == EGL_NO_DISPLAY) {
        std::fprintf(stderr, "[matee-presenter] dmabuf import: eglGetPlatformDisplayEXT failed; "
                     "import disabled\n");
        eglImportDisabled_ = true;
        return false;
    }
    EGLint maj, min;
    if (!eglInitialize(dpy, &maj, &min)) {
        std::fprintf(stderr, "[matee-presenter] dmabuf import: eglInitialize failed (0x%x); "
                     "import disabled\n", eglGetError());
        eglTerminate(dpy);
        eglImportDisabled_ = true;
        return false;
    }
    if (!eglBindAPI(EGL_OPENGL_ES_API)) {
        std::fprintf(stderr, "[matee-presenter] dmabuf import: eglBindAPI failed (0x%x); "
                     "import disabled\n", eglGetError());
        eglTerminate(dpy);
        eglImportDisabled_ = true;
        return false;
    }
    EGLint cfgAttribs[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE };
    EGLConfig cfg;
    EGLint numCfg = 0;
    if (!eglChooseConfig(dpy, cfgAttribs, &cfg, 1, &numCfg) || numCfg < 1) {
        std::fprintf(stderr, "[matee-presenter] dmabuf import: eglChooseConfig failed (0x%x); "
                     "import disabled\n", eglGetError());
        eglTerminate(dpy);
        eglImportDisabled_ = true;
        return false;
    }
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, nullptr);
    if (ctx == EGL_NO_CONTEXT) {
        std::fprintf(stderr, "[matee-presenter] dmabuf import: eglCreateContext failed (0x%x); "
                     "import disabled\n", eglGetError());
        eglTerminate(dpy);
        eglImportDisabled_ = true;
        return false;
    }
    if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
        std::fprintf(stderr, "[matee-presenter] dmabuf import: eglMakeCurrent failed (0x%x); "
                     "import disabled\n", eglGetError());
        eglDestroyContext(dpy, ctx);
        eglTerminate(dpy);
        eglImportDisabled_ = true;
        return false;
    }
    eglDisplay_ = dpy;
    eglContext_ = ctx;
    eglImportReady_ = true;
    std::fprintf(stderr, "[matee-presenter] dmabuf import: offscreen EGL context ready on NVIDIA "
                 "dGPU; importing frames\n");
    return true;
}

void DmabufSocketListener::importFrames(const uint8_t *meta, int *fds, int nFds)
{
    EGLDisplay dpy = static_cast<EGLDisplay>(eglDisplay_);
    PFNCreateImage createImage =
        (PFNCreateImage)eglGetProcAddress("eglCreateImageKHR");
    PFNDestroyImage destroyImage =
        (PFNDestroyImage)eglGetProcAddress("eglDestroyImageKHR");
    if (!createImage || !destroyImage) {
        std::fprintf(stderr, "[matee-presenter] dmabuf import: missing eglCreateImageKHR/"
                     "eglDestroyImageKHR; import disabled\n");
        eglImportDisabled_ = true;
        // fds are not closed here; the caller owns fd lifetime (ring + extra planes).
        return;
    }

    const uint32_t fourcc = matee_dmabuf_get_u32(meta, MATEE_DMABUF_OFF_FOURCC);
    const uint32_t width = matee_dmabuf_get_u32(meta, MATEE_DMABUF_OFF_WIDTH);
    const uint32_t height = matee_dmabuf_get_u32(meta, MATEE_DMABUF_OFF_HEIGHT);
    const uint64_t modifier = matee_dmabuf_get_u64(meta, MATEE_DMABUF_OFF_MODIFIER);
    uint32_t nplanes = matee_dmabuf_get_u32(meta, MATEE_DMABUF_OFF_NPLANES);
    if (nplanes > MATEE_DMABUF_MAX_PLANES)
        nplanes = MATEE_DMABUF_MAX_PLANES;
    // Import as many planes as we both have metadata for and fds for.
    const int planes = (nplanes < static_cast<uint32_t>(nFds))
                           ? static_cast<int>(nplanes)
                           : nFds;

    EGLint attrs[64];
    int n = 0;
    attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
    attrs[n++] = static_cast<EGLint>(fourcc);
    attrs[n++] = EGL_WIDTH;
    attrs[n++] = static_cast<EGLint>(width);
    attrs[n++] = EGL_HEIGHT;
    attrs[n++] = static_cast<EGLint>(height);
    // EGL plane token enums are NOT laid out with a uniform stride: plane
    // FD/OFFSET/PITCH for planes 0-2 are contiguous (0x3272 + p*3) while plane
    // 3 lives in a separate block (0x3440), and the MODIFIER tokens are yet
    // another block (0x3443 + p*2). Arithmetic on the enum value is therefore
    // only correct for plane 0. Use the named per-plane tokens instead.
    static const EGLint kPlaneFd[] = {
        EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT,
        EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT};
    static const EGLint kPlaneOffset[] = {
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
        EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT};
    static const EGLint kPlanePitch[] = {
        EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
        EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT};
    static const EGLint kPlaneModLo[] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
        EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT};
    static const EGLint kPlaneModHi[] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
        EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT};
    for (int p = 0; p < planes; ++p) {
        attrs[n++] = kPlaneFd[p]; // FD
        attrs[n++] = fds[p];
        attrs[n++] = kPlaneOffset[p]; // OFFSET
        attrs[n++] = static_cast<EGLint>(matee_dmabuf_get_u32(meta, MATEE_DMABUF_OFF_OFFSETS + p * 4));
        attrs[n++] = kPlanePitch[p]; // PITCH/stride
        attrs[n++] = static_cast<EGLint>(matee_dmabuf_get_u32(meta, MATEE_DMABUF_OFF_STRIDES + p * 4));
        attrs[n++] = kPlaneModLo[p];
        attrs[n++] = static_cast<EGLint>(modifier & 0xFFFFFFFFu);
        attrs[n++] = kPlaneModHi[p];
        attrs[n++] = static_cast<EGLint>(modifier >> 32);
    }
    attrs[n++] = EGL_NONE;

    // Match the probe-proven call exactly: EGL_NO_CONTEXT first (NVIDIA accepts
    // dma-buf import without a context), then retry with the current context if
    // that fails. Dump the attribute list on the first failure so the rejected
    // attrs are visible in the log.
    EGLImage img = createImage(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
    if (img == EGL_NO_IMAGE) {
        // Clear the sticky EGL error from the EGL_NO_CONTEXT attempt before
        // retrying with the current context, so the retry starts clean.
        (void)eglGetError();
        img = createImage(dpy, static_cast<EGLContext>(eglContext_), EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
    }
    if (img != EGL_NO_IMAGE) {
        ++importedFrames_;
        const bool logFirst = (importedFrames_ == 1);
        if (logFirst || (importedFrames_ % kLogInterval) == 0) {
            std::fprintf(stderr,
                         "[matee-presenter] dmabuf import: frame=%llu planes=%d fourcc=0x%08x "
                         "fd0=%d stride0=%u offset0=%u modifier=0x%llx\n",
                         importedFrames_, planes, fourcc,
                         planes > 0 ? fds[0] : -1,
                         matee_dmabuf_get_u32(meta, MATEE_DMABUF_OFF_STRIDES),
                         matee_dmabuf_get_u32(meta, MATEE_DMABUF_OFF_OFFSETS),
                         static_cast<unsigned long long>(modifier));
        }
        // Release immediately so neither the image object nor the fd is retained
        // between frames (a retained image makes NVIDIA return EGL_BAD_PARAMETER
        // on later calls; a retained fd leaks).
        destroyImage(dpy, img);
    } else if (importedFrames_ == 0) {
        // Log the first import failure in full, including every attribute
        // pair, so the rejected attrs are visible in the log.
        std::fprintf(stderr, "[matee-presenter] dmabuf import: eglCreateImageKHR(dma_buf) failed "
                     "(0x%x) on first frame; attrs:", eglGetError());
        for (int k = 0; k + 1 < n; k += 2)
            std::fprintf(stderr, " [0x%x]=%d", attrs[k], attrs[k + 1]);
        std::fprintf(stderr, "\n");
    }
    // fds are NOT closed here: the caller (receiveFrames) closes extra plane fds
    // inline and the release ring closes the primary fd, so fd lifetime has a
    // single owner and cannot be double-closed or leaked.
}

void DmabufSocketListener::receiveFrames()
{
    if (clientFd_ < 0)
        return;
    for (int iter = 0; iter < kMaxDrainPerEvent; ++iter) {
        int fds[kMaxPlanes];
        for (int i = 0; i < kMaxPlanes; ++i)
            fds[i] = -1;

        struct msghdr msg{};
        union {
            char buf[CMSG_SPACE(sizeof(int) * MATEE_DMABUF_MAX_PLANES)];
            struct cmsghdr align;
        } control{};
        std::memset(&control, 0, sizeof(control));
        struct iovec iov;
        // recv into the pre-sized reusable buffer. SOCK_SEQPACKET preserves
        // message boundaries and the buffer is guaranteed >= any message, so a
        // message is never truncated; fds (if any) arrive in the control message.
        iov.iov_base = recvBuf_.data();
        iov.iov_len = recvBuf_.size();
        msg.msg_name = nullptr;
        msg.msg_namelen = 0;
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = &control;
        msg.msg_controllen = sizeof(control);
        msg.msg_flags = 0;

        const ssize_t n = ::recvmsg(clientFd_, &msg, MSG_CMSG_CLOEXEC);
        if (n == 0) {
            // Peer closed the connection.
            closeClient();
            return;
        }
        if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                std::fprintf(stderr, "[matee-presenter] dmabuf socket: recvmsg failed: %s\n",
                             std::strerror(errno));
            return;
        }

        // Extract the passed descriptors from the control message (none for MASK).
        int nFds = 0;
        for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm != nullptr; cm = CMSG_NXTHDR(&msg, cm)) {
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                const int avail = static_cast<int>((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
                int *fdPtr = reinterpret_cast<int *>(CMSG_DATA(cm));
                for (int i = 0; i < avail && nFds < kMaxPlanes; ++i)
                    fds[nFds++] = fdPtr[i];
                break;
            }
        }

        if (!handleReceivedMessage(reinterpret_cast<const uint8_t *>(recvBuf_.constData()), n, fds, nFds))
            break; // import unavailable: stop draining this event
    }
}

bool DmabufSocketListener::handleReceivedMessage(const uint8_t *buf, ssize_t n, int *fds, int nFds)
{
    // Sniff the magic. The legacy MATEEDMB metadata and the typed
    // envelope are both accepted so old producers keep working. Anything else
    // is dropped rather than misparsed.
    if (n >= 8 && std::memcmp(buf, MATEE_DMABUF_MAGIC, 8) == 0) {
        // Legacy frame metadata body + fds (legacy wire format).
        if (static_cast<size_t>(n) != MATEE_DMABUF_META_SIZE) {
            std::fprintf(stderr, "[matee-presenter] dmabuf socket: dropped short/long meta "
                         "(got %zd, want %zu)\n", n, static_cast<size_t>(MATEE_DMABUF_META_SIZE));
            return true;
        }
        if (!matee_dmabuf_valid_meta(buf)) {
            std::fprintf(stderr, "[matee-presenter] dmabuf socket: dropped invalid meta payload\n");
            return true;
        }
        return handleFrameMessage(buf, fds, nFds);
    }
    if (n >= 8 && std::memcmp(buf, MATEE_DMABUF_MSG_MAGIC, 8) == 0) {
        // Typed envelope. Validate it, check the received length matches its
        // declared payloadLen, then dispatch by type.
        if (!matee_dmabuf_msg_valid_envelope(buf)) {
            std::fprintf(stderr, "[matee-presenter] dmabuf socket: dropped invalid message envelope\n");
            return true;
        }
        const uint32_t type = matee_dmabuf_get_u32(buf, MATEE_DMABUF_MSG_OFF_TYPE);
        const uint32_t payloadLen = matee_dmabuf_get_u32(buf, MATEE_DMABUF_MSG_OFF_PAYLOAD_LEN);
        const uint64_t seq = matee_dmabuf_get_u64(buf, MATEE_DMABUF_MSG_OFF_SEQ);
        const uint8_t *body = buf + MATEE_DMABUF_MSG_HEADER_SIZE;
        if (static_cast<size_t>(n) != MATEE_DMABUF_MSG_HEADER_SIZE + payloadLen) {
            std::fprintf(stderr, "[matee-presenter] dmabuf socket: envelope/payload length mismatch "
                         "(got %zd, want %zu)\n", n,
                         static_cast<size_t>(MATEE_DMABUF_MSG_HEADER_SIZE) + payloadLen);
            return true;
        }
        if (type == MATEE_DMABUF_MSG_TYPE_FRAME) {
            if (!matee_dmabuf_valid_meta(body)) {
                std::fprintf(stderr, "[matee-presenter] dmabuf socket: dropped invalid FRAME meta payload\n");
                return true;
            }
            return handleFrameMessage(body, fds, nFds);
        }
        if (type == MATEE_DMABUF_MSG_TYPE_MASK) {
            if (!matee_dmabuf_msg_valid_mask_body(body, payloadLen)) {
                std::fprintf(stderr, "[matee-presenter] dmabuf socket: dropped invalid MASK body\n");
                return true;
            }
            if (maskConsumer_) {
                const uint32_t w = matee_dmabuf_get_u32(body, MATEE_DMABUF_MASK_OFF_WIDTH);
                const uint32_t h = matee_dmabuf_get_u32(body, MATEE_DMABUF_MASK_OFF_HEIGHT);
                const uint32_t flip = matee_dmabuf_get_u32(body, MATEE_DMABUF_MASK_OFF_FLIP);
                const uint8_t *alpha = body + MATEE_DMABUF_MASK_HEADER_SIZE;
                // Apply on arrival: no frame matching, coalesce is the producer's
                // job (it keeps only the latest). The consumer copies what it needs.
                maskConsumer_(alpha, static_cast<int>(w), static_cast<int>(h), flip != 0, seq);
            }
            return true;
        }
        // Validator rejects unknown types, so this is defensive only.
        std::fprintf(stderr, "[matee-presenter] dmabuf socket: dropped unknown message type %u\n", type);
        return true;
    }
    // Unknown magic: drop rather than misparse.
    std::fprintf(stderr, "[matee-presenter] dmabuf socket: dropped unknown message magic\n");
    return true;
}

bool DmabufSocketListener::handleFrameMessage(const uint8_t *meta, int *fds, int nFds)
{
    if (!ensureEglContext()) {
        // Import unavailable; close any fds we got so they do not leak, and
        // stop draining this event.
        for (int p = 0; p < nFds; ++p)
            if (fds[p] >= 0)
                ::close(fds[p]);
        return false;
    }

    // Extract control data from the meta and invoke the
    // consumer so the presenter can apply placement/flags/output. The consumer
    // runs on the GUI thread (this callback does), so it can touch Qt objects
    // safely.
    if (controlConsumer_) {
        const float logicalX = matee_dmabuf_get_f32(meta, MATEE_DMABUF_OFF_LOGICAL_X);
        const float logicalY = matee_dmabuf_get_f32(meta, MATEE_DMABUF_OFF_LOGICAL_Y);
        const float logicalW = matee_dmabuf_get_f32(meta, MATEE_DMABUF_OFF_LOGICAL_W);
        const float logicalH = matee_dmabuf_get_f32(meta, MATEE_DMABUF_OFF_LOGICAL_H);
        const uint32_t flags = matee_dmabuf_get_u32(meta, MATEE_DMABUF_OFF_FLAGS);
        const float outputX = matee_dmabuf_get_f32(meta, MATEE_DMABUF_OFF_OUTPUT_X);
        const float outputY = matee_dmabuf_get_f32(meta, MATEE_DMABUF_OFF_OUTPUT_Y);
        const int pixelWidth = static_cast<int>(matee_dmabuf_get_u32(meta, MATEE_DMABUF_OFF_WIDTH));
        const int pixelHeight = static_cast<int>(matee_dmabuf_get_u32(meta, MATEE_DMABUF_OFF_HEIGHT));
        // Output name is a 128-byte fixed buffer; null-terminate safely.
        char outputName[128];
        std::memcpy(outputName, meta + MATEE_DMABUF_OFF_OUTPUT_NAME, 127);
        outputName[127] = '\0';
        controlConsumer_(logicalX, logicalY, logicalW, logicalH, flags, outputName, outputX, outputY,
                         pixelWidth, pixelHeight);
    }

    // The ring owns the primary fd's lifecycle. Acquire it; if this
    // seq is already in flight (a duplicate), close the dup + extra planes and
    // skip import so we neither double-import nor leak.
    const uint64_t seq = matee_dmabuf_get_u64(meta, MATEE_DMABUF_OFF_SEQ);
    bool acquired = false;
    if (nFds > 0 && fds[0] >= 0) {
        acquired = ring_.tryAcquire(seq, fds[0]);
        if (!acquired) {
            for (int p = 0; p < nFds; ++p)
                if (fds[p] >= 0)
                    ::close(fds[p]);
            return true;
        }
    }
    importFrames(meta, fds, nFds);
    // Hand a dup of the primary fd to the display-source consumer
    // (the GL window) so it can import the buffer on its own context. The
    // consumer owns the dup; the ring still owns and closes the original, so
    // neither side double-closes. Done before ring_.release() closes fds[0].
    if (frameConsumer_ && nFds > 0 && fds[0] >= 0) {
        const int dup = ::dup(fds[0]);
        if (dup >= 0)
            frameConsumer_(meta, dup);
    }
    // The ring owns only the primary fd; close any extra plane fds now.
    for (int p = 1; p < nFds; ++p)
        if (fds[p] >= 0)
            ::close(fds[p]);
    if (acquired)
        ring_.release(seq); // ring closes the primary fd
    return true;
}
