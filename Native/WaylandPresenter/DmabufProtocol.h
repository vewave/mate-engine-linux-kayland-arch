/*
 * DmabufProtocol.h — shared, C-compatible metadata layout for the zero-copy
 * dma-buf frame transport.
 *
 * This header is the single source of truth for the byte layout of the frame
 * metadata that travels from Unity to the presenter. It is included by BOTH:
 *   - Plugins/MateeDmabuf/matee_dmabuf.c  (the C producer, built by
 *     scripts/build-dmabuf-plugin.sh with -I<repo>/Native/WaylandPresenter)
 *   - Native/WaylandPresenter/main.cpp    (the C++ consumer)
 * so the two sides cannot drift. A protocol change must update this header and
 * protocol-test.cpp together (see AGENTS.md).
 *
 * Transport: the metadata payload is sent as the message body over a Unix
 * socket; the dma-buf file descriptors travel alongside it in an SCM_RIGHTS
 * control message (see scm_rights(3)/cmsg(3)). The payload therefore carries
 * no fd numbers — only descriptors the presenter needs to import the buffers.
 *
 * All integers are little-endian. Offsets are in bytes. The layout is flat and
 * fixed-size so both sides index it identically; no struct packing is relied
 * upon. u64 fields are placed on 8-byte-aligned offsets.
 */
#ifndef MATEE_DMABUF_PROTOCOL_H
#define MATEE_DMABUF_PROTOCOL_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MATEE_DMABUF_MAGIC      "MATEEDMB" /* 8 bytes, NUL-terminated within */
#define MATEE_DMABUF_VERSION    1u
#define MATEE_DMABUF_MAX_PLANES 4u

/* Payload size in bytes (fixed). */
#define MATEE_DMABUF_META_SIZE  232

/* Byte offsets of each field within the payload. */
#define MATEE_DMABUF_OFF_MAGIC        0   /* char[8]   */
#define MATEE_DMABUF_OFF_VERSION      8   /* uint32    */
#define MATEE_DMABUF_OFF_WIDTH        12  /* uint32    */
#define MATEE_DMABUF_OFF_HEIGHT       16  /* uint32    */
#define MATEE_DMABUF_OFF_FOURCC       20  /* uint32    */
#define MATEE_DMABUF_OFF_MODIFIER     24  /* uint64    */
#define MATEE_DMABUF_OFF_NPLANES      32  /* uint32    */
#define MATEE_DMABUF_OFF_STRIDES      36  /* uint32[4] */
#define MATEE_DMABUF_OFF_OFFSETS      52  /* uint32[4] */
#define MATEE_DMABUF_OFF_LOGICAL_X    68  /* float     */
#define MATEE_DMABUF_OFF_LOGICAL_Y    72  /* float     */
#define MATEE_DMABUF_OFF_LOGICAL_W    76  /* float     */
#define MATEE_DMABUF_OFF_LOGICAL_H    80  /* float     */
#define MATEE_DMABUF_OFF_FLAGS        84  /* uint32    */
#define MATEE_DMABUF_OFF_SEQ          88  /* uint64    */
#define MATEE_DMABUF_OFF_OUTPUT_NAME  96  /* char[128] */
#define MATEE_DMABUF_OFF_OUTPUT_X     224 /* float     */
#define MATEE_DMABUF_OFF_OUTPUT_Y     228 /* float     */

/* Flags bitfield (matches the readback transport's flag semantics). */
#define MATEE_DMABUF_FLAG_TOPMOST     0x1u
#define MATEE_DMABUF_FLAG_FLIP_Y      0x2u
#define MATEE_DMABUF_FLAG_KEYBOARD    0x4u
#define MATEE_DMABUF_FLAG_SEATED      0x8u

/* ---- typed message envelope ----
 * The socket carries typed messages. The first 8 bytes of every message
 * identify it; consumers sniff the magic:
 *   "MATEEDMB" -> legacy frame meta body (the 232-byte layout above) + fds
 *   "MATEEMSG" -> typed envelope, dispatched by `type`
 * Both are accepted so old producers and the A/B harness keep working.
 *
 * Envelope layout (24 bytes, little-endian; u64 on an 8-byte-aligned offset):
 *   offset 0:  char[8]  magic "MATEEMSG"
 *   offset 8:  uint32   type
 *   offset 12: uint32   payloadLen (body bytes following the envelope)
 *   offset 16: uint64   seq (frame seq the payload was sampled from)
 *
 * Bodies:
 *   type=1 FRAME -> the existing 232-byte meta body + SCM_RIGHTS fds, unchanged.
 *   type=2 MASK  -> { width u32, height u32, flip u32, format u32 } followed by
 *                   width*height alpha bytes (no padding, no fd). */
#define MATEE_DMABUF_MSG_MAGIC      "MATEEMSG" /* 8 bytes */
#define MATEE_DMABUF_MSG_TYPE_FRAME 1u
#define MATEE_DMABUF_MSG_TYPE_MASK  2u

#define MATEE_DMABUF_MSG_OFF_MAGIC        0  /* char[8] */
#define MATEE_DMABUF_MSG_OFF_TYPE         8  /* uint32  */
#define MATEE_DMABUF_MSG_OFF_PAYLOAD_LEN  12 /* uint32  */
#define MATEE_DMABUF_MSG_OFF_SEQ          16 /* uint64  */
#define MATEE_DMABUF_MSG_HEADER_SIZE      24

/* MASK body header (immediately after the envelope). */
#define MATEE_DMABUF_MASK_OFF_WIDTH   0  /* uint32 */
#define MATEE_DMABUF_MASK_OFF_HEIGHT  4  /* uint32 */
#define MATEE_DMABUF_MASK_OFF_FLIP    8  /* uint32 */
#define MATEE_DMABUF_MASK_OFF_FORMAT  12 /* uint32 */
#define MATEE_DMABUF_MASK_HEADER_SIZE 16

/* MASK body formats. */
#define MATEE_DMABUF_MASK_FORMAT_ALPHA8 0u /* 1 byte per pixel, row-major */

/* Upper bound on the alpha payload (width*height). The producer must keep the
 * mask within this bound; a larger render target downsamples first
 * (MATEENGINE_MASK_DOWNSCALE). 16 MiB covers a 4096x4096 alpha mask. */
#define MATEE_DMABUF_MAX_MASK_BYTES (16u * 1024u * 1024u)

/* Required AF_UNIX socket-buffer size for MASK delivery. SOCK_SEQPACKET
 * delivers one message atomically and the whole message must fit in the socket
 * buffer or sendmsg fails immediately with EMSGSIZE ("Message too long"). The
 * kernel's *default* buffer is ~208 KB (net.core.*_default), far too small for an
 * inline full-resolution mask (e.g. 1536x1024 = 1.5 MiB), so we request a larger
 * buffer via setsockopt. The kernel doubles the requested value but caps the
 * effective size at net.core.wmem_max/rmem_max (on many systems these are also
 * ~208 KB; some distros/kernels raise them — check with
 * `sysctl net.core.wmem_max net.core.rmem_max`).
 *
 * Consequence: the effective buffer is min(2*requested, *_max). If a MASK message
 * exceeds the effective buffer, sendmsg returns EMSGSIZE (logged once by the
 * producer). The shipped default MATEENGINE_MASK_DOWNSCALE=4 keeps masks small
 * (well under 208 KB), so the default path is safe on stock systems. For
 * DOWNSCALE=1 (full-resolution mask) on a machine whose *_max is ~208 KB, raise
 * the caps first, e.g.:
 *   sudo sysctl -w net.core.wmem_max=16777216 net.core.rmem_max=16777216
 * (persist in /etc/sysctl.d/). Set SO_SNDBUF on the producer's socket and
 * SO_RCVBUF on the consumer's accepted socket — both ends are required. */
#define MATEE_DMABUF_SOCKET_BUF_SIZE \
    ((int)(MATEE_DMABUF_MSG_HEADER_SIZE + MATEE_DMABUF_MASK_HEADER_SIZE + MATEE_DMABUF_MAX_MASK_BYTES))

/* ---- little-endian scalar accessors (endianness-safe via memcpy) ---- */

static inline void matee_dmabuf_put_u32(uint8_t *p, int off, uint32_t v)
{
    memcpy(p + off, &v, sizeof(v)); /* host is little-endian on x86_64 */
}
static inline uint32_t matee_dmabuf_get_u32(const uint8_t *p, int off)
{
    uint32_t v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}
static inline void matee_dmabuf_put_u64(uint8_t *p, int off, uint64_t v)
{
    memcpy(p + off, &v, sizeof(v));
}
static inline uint64_t matee_dmabuf_get_u64(const uint8_t *p, int off)
{
    uint64_t v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}
static inline void matee_dmabuf_put_f32(uint8_t *p, int off, float v)
{
    uint32_t bits;
    memcpy(&bits, &v, sizeof(bits));
    memcpy(p + off, &bits, sizeof(bits));
}
static inline float matee_dmabuf_get_f32(const uint8_t *p, int off)
{
    uint32_t bits;
    memcpy(&bits, p + off, sizeof(bits));
    float v;
    memcpy(&v, &bits, sizeof(v));
    return v;
}

/* Validate a received metadata payload. Returns 1 when the header magic,
 * version, dimensions, plane count, and finite logical geometry are all sane.
 * Kept deliberately strict so a malformed frame is dropped, not misdrawn. */
static inline int matee_dmabuf_valid_meta(const uint8_t *p)
{
    if (memcmp(p + MATEE_DMABUF_OFF_MAGIC, MATEE_DMABUF_MAGIC, 8) != 0)
        return 0;
    if (matee_dmabuf_get_u32(p, MATEE_DMABUF_OFF_VERSION) != MATEE_DMABUF_VERSION)
        return 0;
    uint32_t w = matee_dmabuf_get_u32(p, MATEE_DMABUF_OFF_WIDTH);
    uint32_t h = matee_dmabuf_get_u32(p, MATEE_DMABUF_OFF_HEIGHT);
    if (w == 0 || h == 0 || w > 8192 || h > 8192)
        return 0;
    uint32_t nplanes = matee_dmabuf_get_u32(p, MATEE_DMABUF_OFF_NPLANES);
    if (nplanes == 0 || nplanes > MATEE_DMABUF_MAX_PLANES)
        return 0;
    float lx = matee_dmabuf_get_f32(p, MATEE_DMABUF_OFF_LOGICAL_X);
    float ly = matee_dmabuf_get_f32(p, MATEE_DMABUF_OFF_LOGICAL_Y);
    float lw = matee_dmabuf_get_f32(p, MATEE_DMABUF_OFF_LOGICAL_W);
    float lh = matee_dmabuf_get_f32(p, MATEE_DMABUF_OFF_LOGICAL_H);
    if (!(lx == lx) || !(ly == ly) || !(lw == lw) || !(lh == lh)) /* NaN check */
        return 0;
    if (lw < 1.0f || lh < 1.0f || lw > 65536.0f || lh > 65536.0f)
        return 0;
    /* Output name must be present AND NUL-terminated within its 128-byte field,
     * so a consumer can safely treat it as a C string. A name that fills all 128
     * bytes with no NUL would overrun on strcpy/printf("%s"). */
    if (p[MATEE_DMABUF_OFF_OUTPUT_NAME] == 0)
        return 0; /* output name must be present */
    if (memchr(p + MATEE_DMABUF_OFF_OUTPUT_NAME, 0, 128) == NULL)
        return 0; /* no NUL terminator inside the field */
    return 1;
}

/* Validate a typed envelope. Returns 1 when the magic matches and the type /
 * payloadLen are sane for that type. Kept deliberately strict, like
 * matee_dmabuf_valid_meta, so a malformed envelope is dropped, not misrouted. */
static inline int matee_dmabuf_msg_valid_envelope(const uint8_t *p)
{
    if (memcmp(p + MATEE_DMABUF_MSG_OFF_MAGIC, MATEE_DMABUF_MSG_MAGIC, 8) != 0)
        return 0;
    uint32_t type = matee_dmabuf_get_u32(p, MATEE_DMABUF_MSG_OFF_TYPE);
    uint32_t payloadLen = matee_dmabuf_get_u32(p, MATEE_DMABUF_MSG_OFF_PAYLOAD_LEN);
    if (type == MATEE_DMABUF_MSG_TYPE_FRAME)
        return payloadLen == MATEE_DMABUF_META_SIZE;
    if (type == MATEE_DMABUF_MSG_TYPE_MASK) {
        if (payloadLen < MATEE_DMABUF_MASK_HEADER_SIZE)
            return 0;
        uint32_t alphaBytes = payloadLen - MATEE_DMABUF_MASK_HEADER_SIZE;
        return alphaBytes <= MATEE_DMABUF_MAX_MASK_BYTES;
    }
    return 0; /* unknown type */
}

/* Total bytes of a typed message (envelope + body), given the envelope. */
static inline uint32_t matee_dmabuf_msg_total_size(const uint8_t *p)
{
    return MATEE_DMABUF_MSG_HEADER_SIZE +
           matee_dmabuf_get_u32(p, MATEE_DMABUF_MSG_OFF_PAYLOAD_LEN);
}

/* Validate a MASK body (the bytes following the envelope). `len` is the body
 * length (the envelope's payloadLen). Returns 1 when width/height/flip/format
 * are sane and len matches width*height alpha bytes exactly. */
static inline int matee_dmabuf_msg_valid_mask_body(const uint8_t *p, uint32_t len)
{
    if (len < MATEE_DMABUF_MASK_HEADER_SIZE)
        return 0;
    uint32_t w = matee_dmabuf_get_u32(p, MATEE_DMABUF_MASK_OFF_WIDTH);
    uint32_t h = matee_dmabuf_get_u32(p, MATEE_DMABUF_MASK_OFF_HEIGHT);
    uint32_t flip = matee_dmabuf_get_u32(p, MATEE_DMABUF_MASK_OFF_FLIP);
    uint32_t format = matee_dmabuf_get_u32(p, MATEE_DMABUF_MASK_OFF_FORMAT);
    if (w == 0 || h == 0 || w > 8192 || h > 8192)
        return 0;
    if (flip > 1)
        return 0;
    if (format != MATEE_DMABUF_MASK_FORMAT_ALPHA8)
        return 0;
    uint64_t expected = (uint64_t)MATEE_DMABUF_MASK_HEADER_SIZE +
                        (uint64_t)w * (uint64_t)h;
    return (uint64_t)len == expected;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* MATEE_DMABUF_PROTOCOL_H */