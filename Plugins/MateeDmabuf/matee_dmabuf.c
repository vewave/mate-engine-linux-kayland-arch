/*
 * matee_dmabuf.c — dma-buf export plugin.
 *
 * Unity calls UnityPluginLoad on load; we grab IUnityGraphics and register a
 * device-event callback. C# stores the RenderTexture's native texture pointer
 * via SetRenderTargetTexturePtr and calls GL.IssuePluginEvent(renderEventFunc_,
 * 0) each captured frame; Unity then invokes RenderEventCallback on the render
 * thread with the GL context current. There we wrap the texture with
 * eglCreateImageKHR and export it via EGL_MESA_image_dma_buf_export, hand the
 * fds + metadata to the presenter over a Unix socket (SCM_RIGHTS), then destroy
 * the EGLImage so nothing leaks between frames. When no socket is configured
 * the export is logged to stderr and the fds closed locally.
 *
 * This is the Unity-side half of the zero-copy transport: hardware export per
 * frame with no AsyncGPUReadback.
 *
 * Build: see scripts/build-dmabuf-plugin.sh. Linux x86_64, position-independent.
 */
#include "IUnityGraphics.h"
#include "IUnityInterface.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

/* Shared metadata layout for the socket transport. Included here so the
 * producer (this plugin) and the consumer (the presenter) cannot drift; the
 * build adds -I Native/WaylandPresenter (see scripts/build-dmabuf-plugin.sh). */
#include "DmabufProtocol.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>

/* Largest input-state message the Unity side must be able to receive
 * from the presenter over the dma-buf socket. The current "MATEEINP" payload is
 * 332 bytes; the buffer carries headroom so a future, larger input message is
 * never truncated (a truncated SEQPACKET message is silently discarded). The
 * reader discriminates input from the 8-byte release-back by magic + length, so
 * this cap only bounds the receive buffer. */
#define MATEE_DMABUF_INPUT_RECV_MAX 1024

#ifndef EGL_GL_TEXTURE_2D_KHR
#define EGL_GL_TEXTURE_2D_KHR 0x30B1
#endif

static IUnityGraphics *gfxDevice_ = nullptr;
static atomic_uintptr_t texPtr_ = 0;
static atomic_ulong exportCount_ = 0;
/* Log the first export in full, then a one-line summary every kLogInterval
 * frames so Player.log stays readable during long runs. */
static const unsigned long kLogInterval = 60;
/* One-shot flags so we log a given failure mode once, not every frame. */
static atomic_uint noDisplayLogged_ = 0;
static atomic_uint noExtensionLogged_ = 0;
static atomic_uint firstExportLogged_ = 0;

/* Unix-socket fd hand-off. The socket path comes from the
 * MATEENGINE_DMABUF_SOCKET env var (set by launch.sh); when it is unset the
 * plugin exports, logs, and closes locally and sends nothing. socketFd_ is the
 * connected client fd;
 * -1 means "not connected" and is re-established on the next frame. */
static atomic_int socketPathTried_ = 0;
static char socketPath_[108] = {0}; /* sockaddr_un::sun_path max length */
/* Atomic: the render thread writes it (ensureSocket/trySendFrame) while the
 * release-back receive thread reads it each loop. */
static atomic_int socketFd_ = -1;
static atomic_uint rtWidth_ = 0;  /* set by C# via SetRenderTargetDimensions */
static atomic_uint rtHeight_ = 0;
static atomic_uint firstSendLogged_ = 0;
static atomic_uint sendDisabledLogged_ = 0;
static atomic_uint dimensionsLogged_ = 0;
/* Release-back (producer backpressure). The presenter sends an
 * 8-byte little-endian "released seq" notice back to us over this same socket
 * once it has drawn that frame. releaseReceiveThread_ reads those notices and
 * records the latest released seq; C# consults GetLastReleasedSeq/GetExportCount
 * to decide whether the previous frame is still busy (skip) before producing the
 * next one. lastReleasedSeq_ starts at 0 (nothing released yet). */
static atomic_ullong lastReleasedSeq_ = 0;
static atomic_int receiveThreadRunning_ = 0;
static atomic_int receiveThreadStarted_ = 0;
static pthread_t receiveThread_;
/* Input transport. The presenter sends input-state messages ("MATEEINP"
 * payload) over this same socket. The receive
 * thread stores only the LATEST message (level state is latest-wins; the edge
 * counters/key ring inside each message are cumulative, so a newer message always
 * carries the accumulated transitions). C# reads it via CopyLatestInput; the
 * mutex guards the slot because the receive thread writes while the main thread
 * reads. lastInputReceiveNs_ (CLOCK_MONOTONIC) is the input liveness signal;
 * 0 means no input message received yet. */
static uint8_t inputSlot_[MATEE_DMABUF_INPUT_RECV_MAX];
static int inputSlotLen_ = 0;
static pthread_mutex_t inputSlotMutex_ = PTHREAD_MUTEX_INITIALIZER;
static atomic_int inputSlotValid_ = 0;
static atomic_ullong lastInputReceiveNs_ = 0;
/* MASK message delivery. A single-slot coalesce buffer plus a sender
 * thread. SendMask (called from C#'s AsyncGPUReadback callback thread) builds the
 * typed MASK message, replaces any pending one (queue depth 1), and signals the
 * sender thread, which performs the blocking sendmsg off the caller's thread. The
 * slot buffer is heap-allocated and owned by whoever holds it: SendMask frees the
 * old one before storing the new; the sender thread takes it (nulls the slot) and
 * frees it after sending. maskSlotMutex_ + maskSendCond_ guard the slot. */
static pthread_mutex_t maskSlotMutex_ = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t maskSendCond_ = PTHREAD_COND_INITIALIZER;
static uint8_t *maskSlotBuf_ = nullptr; /* owned by the slot; see above */
static uint32_t maskSlotLen_ = 0;       /* total message bytes (envelope + body) */
static atomic_int maskSendThreadRunning_ = 0;
static atomic_int maskSendThreadStarted_ = 0;
static pthread_t maskSendThread_;
static atomic_uint firstMaskSentLogged_ = 0;
static atomic_uint maskSendDisabledLogged_ = 0;
static atomic_uint maskSendErrLogged_ = 0;

/* Control data rides the dma-buf meta.
 * C# calls SetControlData when placement/flags/output change; the plugin
 * stores them and trySendFrame fills the meta with real values.
 * Mutex-guarded because C# writes from the main thread (Capture)
 * and trySendFrame reads from the render thread. */
struct controlData_ {
    float logicalX, logicalY, logicalW, logicalH;
    uint32_t flags;
    char outputName[128];
    float outputX, outputY;
};
static struct controlData_ controlData_ = {0};
static pthread_mutex_t controlMutex_ = PTHREAD_MUTEX_INITIALIZER;

static void logExportLine(unsigned long frame, int fourcc, int nPlanes,
                          int fd0, int stride0, int offset0,
                          unsigned long long modifier0)
{
    fprintf(stderr,
            "[matee-dmabuf] frame=%lu fourcc=0x%08x planes=%d fd0=%d "
            "stride0=%d offset0=%d modifier0=0x%016llx\n",
            frame, fourcc, nPlanes, fd0, stride0, offset0, modifier0);
}

/* ---- Unix-socket fd hand-off ---- */

/* Connect to the presenter's socket on demand. Returns the connected fd, or -1
 * when no socket path is configured or the connect failed (the caller then
 * logs and closes the fds locally). The path is read from the environment exactly once. */
static int ensureSocket(void)
{
    int existing = atomic_load_explicit(&socketFd_, memory_order_acquire);
    if (existing >= 0)
        return existing;
    if (!atomic_load_explicit(&socketPathTried_, memory_order_relaxed)) {
        atomic_store_explicit(&socketPathTried_, 1, memory_order_relaxed);
        const char *p = getenv("MATEENGINE_DMABUF_SOCKET");
        if (p && p[0] != '\0') {
            strncpy(socketPath_, p, sizeof(socketPath_) - 1);
            socketPath_[sizeof(socketPath_) - 1] = '\0';
        }
    }
    if (socketPath_[0] == '\0')
        return -1;
    int fd = socket(AF_UNIX, SOCK_SEQPACKET, 0); /* matches the presenter listener */
    if (fd < 0)
        return -1;
    /* Size the socket buffers so a full inline MASK message fits. The
     * default AF_UNIX buffer (~208 KB) is too small for a 1.5 MiB mask, and
     * SOCK_SEQPACKET sendmsg fails immediately with EMSGSIZE when the message
     * does not fit (the kernel doubles the value; see MATEE_DMABUF_SOCKET_BUF_SIZE).
     * SO_SNDBUF is required here (we send the mask); SO_RCVBUF is set for symmetry
     * and is harmless (release-back notices are 8 bytes). */
    const int bufSize = MATEE_DMABUF_SOCKET_BUF_SIZE;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bufSize, sizeof(bufSize));
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bufSize, sizeof(bufSize));
    /* Bound recv() so the release-back receive thread wakes at least every 50 ms
     * to re-check its stop flag and re-read socketFd_ (which the render thread
     * may close/reconnect). Without this a blocked recv would not observe the
     * flag until the next release-back arrived. */
    struct timeval rcvTimeout;
    rcvTimeout.tv_sec = 0;
    rcvTimeout.tv_usec = 50 * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcvTimeout, sizeof(rcvTimeout));
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socketPath_);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd); /* presenter not up yet; retry on a later frame */
        return -1;
    }
    /* Publish the connected fd with a CAS, not a plain store. Both the render
     * thread (trySendFrame) and the mask sender thread (maskSendWorker) call
     * ensureSocket; when disconnected they can both observe socketFd_==-1 and
     * both create+connect a socket. A plain store would let the loser's fd be
     * overwritten and leaked. The CAS makes exactly one writer win: the loser
     * closes its own fd and uses the winner's (atomic_compare_exchange updates
     * `expected` to the current value on failure, so it holds the winner's fd). */
    int expected = -1;
    if (atomic_compare_exchange_strong_explicit(&socketFd_, &expected, fd,
                                                memory_order_release, memory_order_acquire))
        return fd; /* we won the slot; our fd is now the shared one */
    close(fd);     /* another thread reconnected first; drop our duplicate */
    return expected; /* use the fd the winning thread published */
}

/* Build the fixed metadata payload from the export-derived fields and the RT
 * dimensions, then send it with the plane fds via SCM_RIGHTS. Returns 0 on
 * success, -1 when the socket is unavailable or the send failed (the caller
 * still closes its own fd copies so nothing leaks). */
static int trySendFrame(unsigned long seq, int fourcc, int nPlanes,
                        const EGLuint64KHR *modifiers,
                        const EGLint *strides, const EGLint *offsets,
                        const int *fds, int nFds)
{
    unsigned w = atomic_load_explicit(&rtWidth_, memory_order_relaxed);
    unsigned h = atomic_load_explicit(&rtHeight_, memory_order_relaxed);
    int fd = ensureSocket();
    if (fd < 0 || w == 0 || h == 0 || nFds <= 0) {
        if (fd < 0 && !atomic_load_explicit(&sendDisabledLogged_, memory_order_relaxed)) {
            atomic_store_explicit(&sendDisabledLogged_, 1, memory_order_relaxed);
            fprintf(stderr,
                    "[matee-dmabuf] MATEENGINE_DMABUF_SOCKET unset or connect failed; "
                    "dma-buf fds are exported and closed locally\n");
        }
        return -1;
    }

    uint8_t meta[MATEE_DMABUF_META_SIZE];
    memset(meta, 0, sizeof(meta));
    memcpy(meta + MATEE_DMABUF_OFF_MAGIC, MATEE_DMABUF_MAGIC, 8);
    matee_dmabuf_put_u32(meta, MATEE_DMABUF_OFF_VERSION, MATEE_DMABUF_VERSION);
    matee_dmabuf_put_u32(meta, MATEE_DMABUF_OFF_WIDTH, w);
    matee_dmabuf_put_u32(meta, MATEE_DMABUF_OFF_HEIGHT, h);
    matee_dmabuf_put_u32(meta, MATEE_DMABUF_OFF_FOURCC, fourcc);
    matee_dmabuf_put_u64(meta, MATEE_DMABUF_OFF_MODIFIER, (uint64_t)modifiers[0]);
    matee_dmabuf_put_u32(meta, MATEE_DMABUF_OFF_NPLANES, (uint32_t)nPlanes);
    for (int i = 0; i < nPlanes && i < 4; ++i) {
        matee_dmabuf_put_u32(meta, MATEE_DMABUF_OFF_STRIDES + i * 4, (uint32_t)strides[i]);
        matee_dmabuf_put_u32(meta, MATEE_DMABUF_OFF_OFFSETS + i * 4, (uint32_t)offsets[i]);
    }
    /* Fill the meta with the control values from
     * SetControlData (passed by C# when placement/flags/output change). */
    struct controlData_ cd;
    pthread_mutex_lock(&controlMutex_);
    cd = controlData_;
    pthread_mutex_unlock(&controlMutex_);
    matee_dmabuf_put_f32(meta, MATEE_DMABUF_OFF_LOGICAL_X, cd.logicalX);
    matee_dmabuf_put_f32(meta, MATEE_DMABUF_OFF_LOGICAL_Y, cd.logicalY);
    matee_dmabuf_put_f32(meta, MATEE_DMABUF_OFF_LOGICAL_W, cd.logicalW);
    matee_dmabuf_put_f32(meta, MATEE_DMABUF_OFF_LOGICAL_H, cd.logicalH);
    matee_dmabuf_put_u32(meta, MATEE_DMABUF_OFF_FLAGS, cd.flags);
    matee_dmabuf_put_u64(meta, MATEE_DMABUF_OFF_SEQ, seq);
    if (cd.outputName[0] != '\0') {
        memcpy(meta + MATEE_DMABUF_OFF_OUTPUT_NAME, cd.outputName,
               strlen(cd.outputName) < 127 ? strlen(cd.outputName) : 127);
    }
    matee_dmabuf_put_f32(meta, MATEE_DMABUF_OFF_OUTPUT_X, cd.outputX);
    matee_dmabuf_put_f32(meta, MATEE_DMABUF_OFF_OUTPUT_Y, cd.outputY);

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    union {
        char buf[CMSG_SPACE(sizeof(int) * MATEE_DMABUF_MAX_PLANES)];
        struct cmsghdr align;
    } control;
    memset(&control, 0, sizeof(control));
    struct iovec iov;
    iov.iov_base = meta;
    iov.iov_len = sizeof(meta);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = &control;
    msg.msg_controllen = sizeof(control);
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    if (cmsg == nullptr)
        return -1;
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int) * nFds);
    memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * nFds);

    ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);
    if (n < 0) {
        if (errno == EPIPE || errno == ECONNRESET || errno == ENOENT) {
            /* Stale connection. Atomically swap in -1 and close the old fd exactly
             * once (the receive thread only reads socketFd_, never closes it), so
             * we reconnect on a later frame without a double-close race. */
            int stale = atomic_exchange_explicit(&socketFd_, -1, memory_order_acq_rel);
            if (stale >= 0)
                close(stale);
        }
        return -1;
    }
    if (!atomic_load_explicit(&firstSendLogged_, memory_order_relaxed)) {
        atomic_store_explicit(&firstSendLogged_, 1, memory_order_relaxed);
        fprintf(stderr,
                "[matee-dmabuf] first frame sent to presenter socket %s "
                "(seq=%lu planes=%d)\n", socketPath_, seq, nPlanes);
    }
    return 0;
}

/* ---- Release-back receive path ---- */

/* Background thread that reads the presenter's messages off the same SEQPACKET
 * socket we send frames on. Two message types arrive here, discriminated by
 * magic + length:
 *   - "MATEEINP" input-state payload (>=72 bytes, current layout is 332): stored
 *     as the latest input (inputSlot_) + receive timestamp (lastInputReceiveNs_).
 *   - 8-byte little-endian "released seq" release-back: recorded in
 *     lastReleasedSeq_ (producer backpressure).
 * Runs for the plugin's lifetime (started in UnityPluginLoad, joined in
 * UnityPluginUnload). It never closes socketFd_ (the render thread owns that), so
 * it only reads; when the peer closes or errors we pause briefly and re-read
 * socketFd_ rather than spin. */
static void *releaseReceiveThread_(void *arg)
{
    (void)arg;
    uint8_t buf[MATEE_DMABUF_INPUT_RECV_MAX];
    while (atomic_load_explicit(&receiveThreadRunning_, memory_order_relaxed)) {
        int fd = atomic_load_explicit(&socketFd_, memory_order_acquire);
        if (fd < 0) {
            usleep(20 * 1000); /* not connected yet; poll lightly */
            continue;
        }
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            if (n >= 72 && memcmp(buf, "MATEEINP", 8) == 0) {
                /* Input-state message. Latest-wins: replace the slot and
                 * stamp the receive time (the liveness signal). */
                pthread_mutex_lock(&inputSlotMutex_);
                memcpy(inputSlot_, buf, (size_t)n);
                inputSlotLen_ = (int)n;
                pthread_mutex_unlock(&inputSlotMutex_);
                atomic_store_explicit(&inputSlotValid_, 1, memory_order_release);
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                atomic_store_explicit(&lastInputReceiveNs_,
                                      (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec,
                                      memory_order_release);
            } else if (n == 8) {
                /* Release-back (8-byte LE released seq). */
                uint64_t seq = 0;
                for (int i = 0; i < 8; ++i)
                    seq |= ((uint64_t)buf[i]) << (8 * i);
                atomic_store_explicit(&lastReleasedSeq_, seq, memory_order_release);
            }
            /* Any other size is an unknown/future message type; ignore it. */
        } else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
            /* Peer closed or a real error; the render thread will close+reconnect
             * the socket on its next failed send. Brief pause so we don't spin. */
            usleep(20 * 1000);
        }
        /* n < 0 with EAGAIN/EINTR: SO_RCVTIMEO fired; loop and re-check the flag. */
    }
    return nullptr;
}

/* ---- MASK message delivery ---- */

/* Background sender thread for MASK messages. Waits on maskSendCond_ for a mask
 * to appear in the single-slot buffer, takes it (nulls the slot so a new SendMask
 * can replace it immediately), and performs the blocking sendmsg off the caller's
 * thread. Runs for the plugin's lifetime (started in UnityPluginLoad, joined in
 * UnityPluginUnload). Like the frame path it never closes socketFd_ (the render
 * thread owns that); on a stale connection it swaps in -1 and reconnects later. */
static void *maskSendWorker(void *arg)
{
    (void)arg;
    while (atomic_load_explicit(&maskSendThreadRunning_, memory_order_relaxed)) {
        pthread_mutex_lock(&maskSlotMutex_);
        while (maskSlotBuf_ == nullptr &&
               atomic_load_explicit(&maskSendThreadRunning_, memory_order_relaxed))
            pthread_cond_wait(&maskSendCond_, &maskSlotMutex_);
        uint8_t *buf = maskSlotBuf_;
        uint32_t len = maskSlotLen_;
        maskSlotBuf_ = nullptr; /* take the slot; we own buf now */
        pthread_mutex_unlock(&maskSlotMutex_);
        if (buf == nullptr) continue; /* stop flag set while we were waiting */
        int fd = ensureSocket();
        if (fd >= 0) {
            struct msghdr msg;
            memset(&msg, 0, sizeof(msg));
            struct iovec iov;
            iov.iov_base = buf;
            iov.iov_len = len;
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);
            if (n < 0 && (errno == EPIPE || errno == ECONNRESET || errno == ENOENT)) {
                /* Stale connection: swap in -1 and close the old fd exactly once
                 * (same race-safe pattern as trySendFrame). */
                int stale = atomic_exchange_explicit(&socketFd_, -1, memory_order_acq_rel);
                if (stale >= 0)
                    close(stale);
            } else if (n >= 0 && !atomic_load_explicit(&firstMaskSentLogged_, memory_order_relaxed)) {
                atomic_store_explicit(&firstMaskSentLogged_, 1, memory_order_relaxed);
                fprintf(stderr, "[matee-dmabuf] first mask sent to presenter socket %s (%u bytes)\n",
                        socketPath_, len);
            } else if (n < 0 && !atomic_load_explicit(&maskSendErrLogged_, memory_order_relaxed)) {
                /* Unexpected sendmsg failure (e.g. EMSGSIZE if a mask still exceeds
                 * the socket buffer). Log once so it is diagnosable instead of
                 * silently dropping every mask. */
                atomic_store_explicit(&maskSendErrLogged_, 1, memory_order_relaxed);
                fprintf(stderr, "[matee-dmabuf] mask sendmsg failed: errno=%d (%s) len=%u; "
                        "masks will keep being dropped until this is resolved\n",
                        errno, strerror(errno), len);
            }
        } else if (!atomic_load_explicit(&maskSendDisabledLogged_, memory_order_relaxed)) {
            atomic_store_explicit(&maskSendDisabledLogged_, 1, memory_order_relaxed);
            fprintf(stderr,
                    "[matee-dmabuf] MATEENGINE_DMABUF_SOCKET unset or connect failed; "
                    "mask messages are dropped\n");
        }
        free(buf);
    }
    return nullptr;
}

/* Called by C# via DllImport: deliver one alpha mask as a typed MASK message over
 * the dma-buf socket. alphaPtr points at width*height alpha8 bytes (pinned managed
 * memory, valid for the duration of this call); we copy them into a heap buffer
 * that becomes the new single-slot pending mask, replacing any previous one
 * (coalesce to latest, queue depth 1). flip matches the frame's vertical flip; seq
 * identifies this mask. The actual send happens on maskSendThread_ so this never
 * blocks the caller on socket I/O. */
UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API SendMask(void *alphaPtr, int width, int height,
                                                         int flip, unsigned long long seq)
{
    if (alphaPtr == nullptr || width <= 0 || height <= 0)
        return;
    uint64_t alphaBytes = (uint64_t)width * (uint64_t)height;
    uint64_t payloadLen = (uint64_t)MATEE_DMABUF_MASK_HEADER_SIZE + alphaBytes;
    if (payloadLen > MATEE_DMABUF_MAX_MASK_BYTES)
        return; /* over the protocol cap; C# downsamples before calling */
    uint32_t total = (uint32_t)(MATEE_DMABUF_MSG_HEADER_SIZE + payloadLen);
    uint8_t *buf = (uint8_t *)malloc(total);
    if (buf == nullptr)
        return;
    /* Typed envelope. */
    memcpy(buf + MATEE_DMABUF_MSG_OFF_MAGIC, MATEE_DMABUF_MSG_MAGIC, 8);
    matee_dmabuf_put_u32(buf, MATEE_DMABUF_MSG_OFF_TYPE, MATEE_DMABUF_MSG_TYPE_MASK);
    matee_dmabuf_put_u32(buf, MATEE_DMABUF_MSG_OFF_PAYLOAD_LEN, (uint32_t)payloadLen);
    matee_dmabuf_put_u64(buf, MATEE_DMABUF_MSG_OFF_SEQ, seq);
    /* MASK body header + alpha bytes (no fd, no padding). */
    uint8_t *body = buf + MATEE_DMABUF_MSG_HEADER_SIZE;
    matee_dmabuf_put_u32(body, MATEE_DMABUF_MASK_OFF_WIDTH, (uint32_t)width);
    matee_dmabuf_put_u32(body, MATEE_DMABUF_MASK_OFF_HEIGHT, (uint32_t)height);
    matee_dmabuf_put_u32(body, MATEE_DMABUF_MASK_OFF_FLIP, flip ? 1u : 0u);
    matee_dmabuf_put_u32(body, MATEE_DMABUF_MASK_OFF_FORMAT, MATEE_DMABUF_MASK_FORMAT_ALPHA8);
    memcpy(body + MATEE_DMABUF_MASK_HEADER_SIZE, alphaPtr, (size_t)alphaBytes);
    /* Coalesce: replace the pending slot (queue depth 1) and wake the sender. */
    pthread_mutex_lock(&maskSlotMutex_);
    free(maskSlotBuf_); /* drop any still-pending older mask */
    maskSlotBuf_ = buf;
    maskSlotLen_ = total;
    pthread_cond_signal(&maskSendCond_);
    pthread_mutex_unlock(&maskSlotMutex_);
}

/* ---- render-thread callback (invoked by GL.IssuePluginEvent) ---- */
static void UNITY_INTERFACE_API RenderEventCallback(int eventId)
{
    (void)eventId;
    uintptr_t tex = atomic_load_explicit(&texPtr_, memory_order_acquire);
    if (tex == 0)
        return; /* RT not ready yet */

    EGLDisplay dpy = eglGetCurrentDisplay();
    if (dpy == EGL_NO_DISPLAY) {
        /* Unity is presenting via GLX/X11 rather than EGL on this thread. The
         * runtime launcher must set SDL_VIDEODRIVER=wayland so EGL is the
         * active context; log the miss once so it is diagnosable. */
        if (!atomic_load_explicit(&noDisplayLogged_, memory_order_relaxed)) {
            atomic_store_explicit(&noDisplayLogged_, 1, memory_order_relaxed);
            fprintf(stderr,
                    "[matee-dmabuf] eglGetCurrentDisplay()==EGL_NO_DISPLAY; "
                    "set SDL_VIDEODRIVER=wayland so Unity uses EGL\n");
        }
        return;
    }

    /* Explicitly submit this frame's GPU work before exporting. This callback
     * runs on the render thread with the GL/EGL context current, so a flush
     * guarantees the frame is handed to the driver and eglCreateImageKHR below
     * samples a complete frame instead of relying purely on implicit sync. */
    glFlush();

    PFNEGLCREATEIMAGEKHRPROC createImage =
        (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC q =
        (PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC)eglGetProcAddress("eglExportDMABUFImageQueryMESA");
    PFNEGLEXPORTDMABUFIMAGEMESAPROC x =
        (PFNEGLEXPORTDMABUFIMAGEMESAPROC)eglGetProcAddress("eglExportDMABUFImageMESA");
    if (!createImage || !q || !x) {
        if (!atomic_load_explicit(&noExtensionLogged_, memory_order_relaxed)) {
            atomic_store_explicit(&noExtensionLogged_, 1, memory_order_relaxed);
            fprintf(stderr,
                    "[matee-dmabuf] missing EGL extensions createImage=%p "
                    "exportQuery=%p export=%p\n",
                    (void *)createImage, (void *)q, (void *)x);
        }
        return;
    }

    /* Try EGL_NO_CONTEXT first, then the current context. NVIDIA can reject
     * EGL_NO_CONTEXT with EGL_BAD_CONTEXT (0x3006); inside this render-thread
     * callback the GL/EGL context is current, so eglGetCurrentContext() is the
     * right one. This mirrors the verified-green export-test.c. */
    EGLImage img = createImage(dpy, EGL_NO_CONTEXT, EGL_GL_TEXTURE_2D_KHR,
                               (EGLClientBuffer)tex, nullptr);
    if (img == EGL_NO_IMAGE) {
        /* Clear the sticky EGL error from the EGL_NO_CONTEXT attempt before
         * retrying with the current context, so the retry starts from a clean
         * error state (EGL errors are sticky until read). */
        (void)eglGetError();
        EGLContext ctx = eglGetCurrentContext();
        img = createImage(dpy, ctx, EGL_GL_TEXTURE_2D_KHR,
                          (EGLClientBuffer)tex, nullptr);
        if (img == EGL_NO_IMAGE) {
            unsigned e = eglGetError();
            fprintf(stderr,
                    "[matee-dmabuf] eglCreateImageKHR(texture) failed, "
                    "EGL error=0x%x (ctx=%p)\n", e, (void *)ctx);
            return;
        }
    }

    int fourcc = 0, nPlanes = 0;
    EGLuint64KHR modifiers[4] = {0};
    if (q(dpy, img, &fourcc, &nPlanes, modifiers)) {
        int fds[4] = {-1, -1, -1, -1};
        EGLint strides[4] = {0}, offsets[4] = {0};
        if (x(dpy, img, fds, strides, offsets)) {
            unsigned long n =
                atomic_fetch_add_explicit(&exportCount_, 1, memory_order_relaxed) + 1;
            int logFirst =
                !atomic_load_explicit(&firstExportLogged_, memory_order_relaxed);
            if (logFirst)
                atomic_store_explicit(&firstExportLogged_, 1, memory_order_relaxed);
            if (logFirst || (n % kLogInterval) == 0)
                logExportLine(n, fourcc, nPlanes, fds[0], strides[0], offsets[0],
                              (unsigned long long)modifiers[0]);
            /* Hand the fds to the presenter over the Unix socket
             * (SCM_RIGHTS). This transfers a reference to each fd; we still close
             * our own copies below so the sender does not leak them. When the
             * socket is unavailable or the RT dimensions are not yet known,
             * trySendFrame no-ops and we simply close the fds. */
            trySendFrame(n, fourcc, nPlanes, modifiers, strides, offsets, fds, nPlanes);
            /* Close the sender's own fd copies. SCM_RIGHTS already duplicated any
             * successfully-sent fds into the presenter's table, so closing here is
             * safe in both the sent and not-sent cases. */
            for (int i = 0; i < nPlanes && i < 4; ++i)
                if (fds[i] >= 0) close(fds[i]);
        }
    }

    /* Destroy the image each frame so it does not leak and so the texture is not
     * held by a stale EGLImage between frames (a leaked image makes NVIDIA
     * return EGL_BAD_PARAMETER on subsequent eglCreateImageKHR calls). */
    PFNEGLDESTROYIMAGEKHRPROC destroyImage =
        (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    if (destroyImage)
        destroyImage(dpy, img);
}

/* ---- Unity plugin lifecycle ---- */
static void UNITY_INTERFACE_API DeviceEventCallback(UnityGfxDeviceEventType eventType)
{
    if (eventType == kUnityGfxDeviceEventInitialize) {
        UnityGfxRenderer r = gfxDevice_ ? gfxDevice_->GetRenderer() : kUnityGfxRendererNull;
        fprintf(stderr, "[matee-dmabuf] graphics device initialized, renderer=%d\n", (int)r);
    } else if (eventType == kUnityGfxDeviceEventShutdown) {
        fprintf(stderr, "[matee-dmabuf] graphics device shutdown\n");
    }
}

UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API UnityPluginLoad(IUnityInterfaces *unityInterfaces)
{
    gfxDevice_ = (IUnityGraphics *)unityInterfaces->GetInterfaceSplit(
        UNITY_GET_INTERFACE_GUID(IUnityGraphics).m_GUIDHigh,
        UNITY_GET_INTERFACE_GUID(IUnityGraphics).m_GUIDLow);
    if (gfxDevice_) {
        gfxDevice_->RegisterDeviceEventCallback(DeviceEventCallback);
        fprintf(stderr, "[matee-dmabuf] plugin loaded, IUnityGraphics acquired\n");
    } else {
        fprintf(stderr, "[matee-dmabuf] plugin loaded, but IUnityGraphics is null\n");
    }
    /* Start the release-back receive thread. It idles (light poll)
     * until the socket connects, so starting it here is safe even when the socket
     * env var is unset. If it fails to start we simply have no pacing signal; the
     * C# timeout fallback and the presenter's release ring keep things safe. */
    if (!atomic_load_explicit(&receiveThreadStarted_, memory_order_relaxed)) {
        atomic_store_explicit(&receiveThreadRunning_, 1, memory_order_relaxed);
        if (pthread_create(&receiveThread_, nullptr, releaseReceiveThread_, nullptr) == 0) {
            atomic_store_explicit(&receiveThreadStarted_, 1, memory_order_relaxed);
        } else {
            atomic_store_explicit(&receiveThreadRunning_, 0, memory_order_relaxed);
            fprintf(stderr, "[matee-dmabuf] release-back receive thread failed to start; pacing disabled\n");
        }
    }
    /* Start the MASK sender thread. It idles on maskSendCond_ until the
     * first SendMask, so starting it here is safe even when the socket is unset.
     * If it fails to start, SendMask still coalesces into the slot but nothing
     * sends; the C# side keeps producing and the slot simply holds the latest. */
    if (!atomic_load_explicit(&maskSendThreadStarted_, memory_order_relaxed)) {
        atomic_store_explicit(&maskSendThreadRunning_, 1, memory_order_relaxed);
        if (pthread_create(&maskSendThread_, nullptr, maskSendWorker, nullptr) == 0) {
            atomic_store_explicit(&maskSendThreadStarted_, 1, memory_order_relaxed);
        } else {
            atomic_store_explicit(&maskSendThreadRunning_, 0, memory_order_relaxed);
            fprintf(stderr, "[matee-dmabuf] mask sender thread failed to start; mask delivery disabled\n");
        }
    }
}

UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API UnityPluginUnload()
{
    if (gfxDevice_) {
        gfxDevice_->UnregisterDeviceEventCallback(DeviceEventCallback);
        gfxDevice_ = nullptr;
    }
    /* Stop and join the release-back receive thread. SO_RCVTIMEO bounds
     * any blocked recv to 50 ms, so the join returns promptly. */
    if (atomic_load_explicit(&receiveThreadStarted_, memory_order_relaxed)) {
        atomic_store_explicit(&receiveThreadRunning_, 0, memory_order_relaxed);
        pthread_join(receiveThread_, nullptr);
        atomic_store_explicit(&receiveThreadStarted_, 0, memory_order_relaxed);
    }
    /* Stop and join the MASK sender thread. It may be blocked in cond_wait
     * or sendmsg; signal the cond and set the running flag so it wakes and exits.
     * Any sendmsg is bounded by the socket's eventual EPIPE/reconnect, and the join
     * waits for it to observe the flag. Free the slot buffer if one is pending. */
    if (atomic_load_explicit(&maskSendThreadStarted_, memory_order_relaxed)) {
        atomic_store_explicit(&maskSendThreadRunning_, 0, memory_order_relaxed);
        pthread_mutex_lock(&maskSlotMutex_);
        pthread_cond_broadcast(&maskSendCond_);
        pthread_mutex_unlock(&maskSlotMutex_);
        pthread_join(maskSendThread_, nullptr);
        atomic_store_explicit(&maskSendThreadStarted_, 0, memory_order_relaxed);
        pthread_mutex_lock(&maskSlotMutex_);
        free(maskSlotBuf_);
        maskSlotBuf_ = nullptr;
        maskSlotLen_ = 0;
        pthread_mutex_unlock(&maskSlotMutex_);
    }
}

/* Called by C# via DllImport: hand us the RT's native texture pointer.
 * C# IntPtr marshals to void* (blittable, same size on x86_64). */
UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API SetRenderTargetTexturePtr(void *ptr)
{
    atomic_store_explicit(&texPtr_, (uintptr_t)ptr, memory_order_release);
    fprintf(stderr, "[matee-dmabuf] SetRenderTargetTexturePtr: stored ptr=0x%lx\n",
            (unsigned long)(uintptr_t)ptr);
}

/* Called by C# via DllImport: hand us the RT's pixel dimensions so the plugin can
 * build a valid metadata payload (the receiver's validator requires sane width and
 * height). C# passes Screen.width/Screen.height; called each captured frame so a
 * resize is picked up. Logged once to avoid per-frame spam. */
UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API SetRenderTargetDimensions(int width, int height)
{
    atomic_store_explicit(&rtWidth_, (unsigned)width, memory_order_release);
    atomic_store_explicit(&rtHeight_, (unsigned)height, memory_order_release);
    if (!atomic_load_explicit(&dimensionsLogged_, memory_order_relaxed) &&
        width > 0 && height > 0) {
        atomic_store_explicit(&dimensionsLogged_, 1, memory_order_relaxed);
        fprintf(stderr, "[matee-dmabuf] SetRenderTargetDimensions: %dx%d\n", width, height);
    }
}

/* Latest seq the presenter has released (consumed), as reported by
 * its release-back notices. 0 means nothing has been released yet. C# compares
 * this against GetExportCount() to decide whether the previous frame is still
 * busy; see WaylandFrameBridge for the skip gate + timeout fallback. */
UNITY_INTERFACE_EXPORT unsigned long long UNITY_INTERFACE_API GetLastReleasedSeq(void)
{
    return (unsigned long long)atomic_load_explicit(&lastReleasedSeq_, memory_order_acquire);
}

/* How many frames this plugin has exported (and tried to send). The
 * most recent export's seq equals this value. C# uses it as the "previous frame"
 * the release-back gate checks against. */
UNITY_INTERFACE_EXPORT unsigned long long UNITY_INTERFACE_API GetExportCount(void)
{
    return (unsigned long long)atomic_load_explicit(&exportCount_, memory_order_relaxed);
}

/* Copy the latest input-state payload ("MATEEINP" message) that the
 * presenter sent over the dma-buf socket into dst. Returns the number of bytes
 * copied (>=0), or -1 if no input message has been received yet (or dst/capacity
 * are invalid). C# passes a buffer at least as large as the input payload and
 * validates the returned length + magic before parsing. Mutex-guarded: the
 * receive thread writes the slot while the main thread reads it. */
UNITY_INTERFACE_EXPORT int UNITY_INTERFACE_API CopyLatestInput(void *dst, int capacity)
{
    if (dst == nullptr || capacity <= 0)
        return -1;
    if (!atomic_load_explicit(&inputSlotValid_, memory_order_acquire))
        return -1;
    pthread_mutex_lock(&inputSlotMutex_);
    int n = inputSlotLen_;
    if (n > capacity)
        n = capacity;
    if (n > 0)
        memcpy(dst, inputSlot_, (size_t)n);
    pthread_mutex_unlock(&inputSlotMutex_);
    return n;
}

/* Milliseconds since the last input-state message was received
 * (CLOCK_MONOTONIC). This is the input liveness signal.
 * Returns -1 if no input message has been received yet.
 * C# treats "age < 2000" as "presenter alive". */
UNITY_INTERFACE_EXPORT long long UNITY_INTERFACE_API GetLastInputAgeMs(void)
{
    uint64_t lastNs = atomic_load_explicit(&lastInputReceiveNs_, memory_order_acquire);
    if (lastNs == 0)
        return -1;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t nowNs = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    if (nowNs <= lastNs)
        return 0;
    return (long long)((nowNs - lastNs) / 1000000ull);
}

/* Unity/GL.IssuePluginEvent uses this to obtain the render-thread callback. */
UNITY_INTERFACE_EXPORT UnityRenderingEvent UNITY_INTERFACE_API GetRenderEventFunc(void)
{
    return RenderEventCallback;
}

/* C# calls this when placement/flags/output change so the
 * plugin can fill the dma-buf meta with real control values. Mutex-guarded
 * because C# writes from the main thread and trySendFrame reads from the render
 * thread. outputName is marshaled as a fixed 128-byte buffer by C#. */
UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API SetControlData(
    float logicalX, float logicalY, float logicalW, float logicalH,
    uint32_t flags, const char *outputName,
    float outputX, float outputY)
{
    pthread_mutex_lock(&controlMutex_);
    controlData_.logicalX = logicalX;
    controlData_.logicalY = logicalY;
    controlData_.logicalW = logicalW;
    controlData_.logicalH = logicalH;
    controlData_.flags = flags;
    if (outputName) {
        strncpy(controlData_.outputName, outputName, sizeof(controlData_.outputName) - 1);
        controlData_.outputName[sizeof(controlData_.outputName) - 1] = '\0';
    } else {
        controlData_.outputName[0] = '\0';
    }
    controlData_.outputX = outputX;
    controlData_.outputY = outputY;
    pthread_mutex_unlock(&controlMutex_);
}