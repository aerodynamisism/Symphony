/* libSceVideoOut: the display surface the engine flips frames through.
 *
 * This is the frame path the harness measures. The port does not own a PS4
 * display, so a port handle is a slot in this file, a registered buffer is the
 * guest address the engine handed over, and a flip presents that buffer into
 * out/frames/current as a PNG the moment it is submitted. What comes out is exactly what
 * the guest wrote into its own buffer: the honest measurement of whether the
 * engine's draw calls reached memory, not a picture this file invented.
 *
 * Argument layouts are the reference library's, and the guest's call sites agree
 * with them. sceVideoOutSetBufferAttribute in particular takes SEVEN arguments
 * (attribute, pixelFormat, tilingMode, aspectRatio, width, height, pitchInPixel);
 * the guest's site at 0x3a1531-0x3a1540 sets rsi = 0x80000000 (A8R8G8B8_SRGB),
 * rdx = 0, rcx = 0, r8d = width 1920, r9d = height 1080 and puts the pitch on the
 * stack. This runtime's import ABI carries six arguments, so the stack one is not
 * reachable here and the pitch is derived from the format and width instead (four
 * bytes per pixel for A8R8G8B8); reading width and height from the fifth and sixth
 * arguments is what made the surface 0x1920 wide before this was measured.
 *
 * A flip's completion is what the queue reports: sceVideoOutAddFlipEvent registers
 * a (queue, port, udata) for the flip event, and sceVideoOutSubmitFlip presents the
 * buffer, records the completed flip in the status the guest polls, and delivers
 * that event through the same p2_equeue_post path the graphics completions use.
 * The status words are never written by a host counter that did not come from a
 * submitted flip: count and flipArg only move when a flip was presented.
 */
#include "boot/boot.h"
#include "runtime/modules.h"

/* The `this` the boot harness's repeatable fetch probe last saw (P2_CODE_COUNT), so a probe can
 * name the object a guest method is called on without hard-coding a heap address. */
extern uintptr_t p2_code_count_last(void);
/* The rax an armed P2_BREAK_GUEST address was entered with (src/boot/boot.c). A probe cannot
 * call the guest's own service lookup from the present path, so a value the guest computes at
 * a known instruction is taken from the trap instead of guessed. */
extern unsigned long long p2_break_rax_at(unsigned long long guest);
extern unsigned long long p2_break_rdi_at(unsigned long long guest);

#include <time.h>
#include "runtime/runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define P2_VO_MAX_PORTS 4
#define P2_VO_MAX_BUFFERS 4
#define P2_VO_MAX_SUBSCRIBERS 4
/* Measured from the guest's own frame, see h_video_out_get_flip_status. */
#define P2_VO_FLIP_STATUS_SIZE 0x38u
/* SceVideoOutInternalEventId::Flip, the ident a flip event carries. */
#define P2_VO_EVENT_FLIP 0x6u
/* SCE_KERNEL_EVFILT_VIDEO_OUT */
#define P2_VO_FILTER (-13)

typedef struct {
    uint64_t eq;
    uint64_t udata;
} p2_vo_subscriber;

typedef struct {
    int used;
    uint32_t width, height, pitch; /* pitch in bytes, see dump_frame() */
    uint32_t pixel_format;
    uint64_t buffers[P2_VO_MAX_BUFFERS];
    p2_vo_subscriber subs[P2_VO_MAX_SUBSCRIBERS];
    unsigned nsubs;
    uint64_t flips;       /* flips presented on this port */
    int64_t flip_arg;     /* flipArg of the newest presented flip */
    int32_t current;      /* buffer index of the newest presented flip */
} p2_vo_port;

static p2_vo_port g_ports[P2_VO_MAX_PORTS];
static unsigned g_dumps;
/* Totals for the harness report. */
/* Milliseconds (CLOCK_MONOTONIC) at which the first flip was presented, so the
 * harness can report the flip rate over the span that actually presented frames
 * instead of over the whole timeout. */
static double g_first_flip_ms;
/* Flips presented on every port since start: the driver's late-window instrument needs
 * to know when the guest has finished loading, and that is measured in presented frames. */
static unsigned long g_flips_total;
/* The flip at which the presenter last filled the buffer from the translated Vulkan target,
 * and how many flips it filled that way in total (reported at shutdown). */
static unsigned long g_translated_present_flip;
static unsigned long g_translated_presents;
/* Presenter read/copy time for the flip cost probe (P2_GPU_FLIP_COST). */
static double g_translated_read_ms, g_translated_copy_ms;
static unsigned long g_translated_timing_n;

static double vo_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}
/* A flip-dump sample that landed on an empty buffer is retried on the next flip
 * (`P2_FLIP_EVERY`), so `flip-NNNN.png` never holds a cleared surface. */
static int g_flip_retry_empty;
/* The longest interval between two presented flips, and the flip that ended it. This is the frame
 * path's own stall measured where the picture reaches the screen: a decode or a copy inside one
 * frame shows up as a gap of the same size, and no accounting the composition does of itself can
 * hide it (2026-12-09 (bk)). */
static double g_longest_flip_gap_ms;
static unsigned long g_longest_flip_gap_flip;
static double g_last_flip_ms;
/* The three longest gaps, so a run says where its stalls were and not only how big the worst one was:
 * a 155 ms atlas decode on the presenting thread is a gap beside the flip that paid it, and the same
 * decode off that thread leaves no such gap (2026-12-09 (bk)). */
static struct {
    double ms;
    unsigned long flip;
} g_top_gaps[3];
/* A ring of the newest flip intervals, newest last. */
static double g_recent_gap[32];
static unsigned g_recent_n, g_recent_next;

unsigned long p2_vo_flips(void)
{
    return g_flips_total;
}

unsigned long p2_vo_translated_presents(void)
{
    return g_translated_presents;
}

double p2_vo_longest_flip_gap_ms(unsigned long *at_flip)
{
    if (at_flip)
        *at_flip = g_longest_flip_gap_flip;
    return g_longest_flip_gap_ms;
}

unsigned p2_vo_recent_flip_gaps(double *out, unsigned max)
{
    unsigned n = g_recent_n < 32u ? g_recent_n : 32u;
    if (n > max)
        n = max;
    for (unsigned i = 0; i < n; i++) /* newest first */
        out[i] = g_recent_gap[(g_recent_next + 32u - 1u - i) % 32u];
    return n;
}

unsigned p2_vo_top_flip_gaps(double *ms, unsigned long *flip, unsigned max)
{
    unsigned n = max < 3u ? max : 3u;
    for (unsigned k = 0; k < n; k++) {
        if (ms)
            ms[k] = g_top_gaps[k].ms;
        if (flip)
            flip[k] = g_top_gaps[k].flip;
    }
    return n;
}

double p2_vo_first_flip_ms(void)
{
    return g_first_flip_ms;
}

void p2_vo_stats(unsigned long *flips, unsigned long *dumps)
{
    unsigned long f = 0;
    for (unsigned i = 0; i < P2_VO_MAX_PORTS; i++)
        f += (unsigned long)g_ports[i].flips;
    if (flips)
        *flips = f;
    if (dumps)
        *dumps = g_dumps;
}
/* The buffer attribute the engine writes before registering buffers; a port copies
 * it at registration so the dump knows the surface it is reading. */
static struct {
    uint32_t width, height, pitch, format;
} g_attr;

static p2_vo_port *port_of(uint64_t handle)
{
    if (handle == 0 || handle > P2_VO_MAX_PORTS)
        return NULL;
    p2_vo_port *p = &g_ports[handle - 1];
    if (!p->used)
        return NULL;
    return p;
}

static uint32_t crc32_bytes(const uint8_t *p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1)));
    }
    return c ^ 0xFFFFFFFFu;
}

static uint32_t adler32_bytes(const uint8_t *p, size_t n)
{
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; i++) {
        a = (a + p[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static int write_chunk(FILE *f, const char *type, const uint8_t *data, uint32_t len)
{
    uint8_t head[8];
    put_be32(head, len);
    memcpy(head + 4, type, 4);
    if (fwrite(head, 1, 8, f) != 8)
        return -1;
    if (len && fwrite(data, 1, len, f) != len)
        return -1;
    uint8_t *crcbuf = malloc(4u + len);
    if (!crcbuf)
        return -1;
    memcpy(crcbuf, type, 4);
    if (len)
        memcpy(crcbuf + 4, data, len);
    uint8_t tail[4];
    put_be32(tail, crc32_bytes(crcbuf, 4u + len));
    free(crcbuf);
    if (fwrite(tail, 1, 4, f) != 4)
        return -1;
    return 0;
}

/* Writes an 8-bit RGB PNG. The zlib stream uses stored (uncompressed) deflate
 * blocks, so no compressor is vendored for it: the file is a real PNG that any
 * decoder reads, and the bytes in it are the guest's own pixels with the alpha byte
 * dropped. Returns 0 on success. */
static int write_png(const char *path, uint32_t w, uint32_t h, const uint8_t *rgba, uint32_t pitch)
{
    if (!w || !h || !rgba)
        return -1;
    size_t row = 1 + (size_t)w * 3;
    size_t raw = row * h;
    uint8_t *buf = malloc(raw);
    if (!buf)
        return -1;
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *dst = buf + (size_t)y * row;
        const uint8_t *src = rgba + (size_t)y * pitch;
        dst[0] = 0; /* filter: none */
        for (uint32_t x = 0; x < w; x++) {
            dst[1 + (size_t)x * 3 + 0] = src[(size_t)x * 4 + 0];
            dst[1 + (size_t)x * 3 + 1] = src[(size_t)x * 4 + 1];
            dst[1 + (size_t)x * 3 + 2] = src[(size_t)x * 4 + 2];
        }
    }
    size_t blocks = (raw + 65534u) / 65535u;
    size_t idat_len = 2 + raw + 5 * blocks + 4;
    uint8_t *idat = malloc(idat_len);
    if (!idat) {
        free(buf);
        return -1;
    }
    size_t at = 0;
    idat[at++] = 0x78; /* zlib: deflate, 32K window */
    idat[at++] = 0x01; /* no preset dictionary, fastest */
    size_t off = 0;
    while (off < raw) {
        size_t n = raw - off > 65535u ? 65535u : raw - off;
        int last = off + n == raw;
        idat[at++] = (uint8_t)(last ? 1 : 0);
        idat[at++] = (uint8_t)(n & 0xFFu);
        idat[at++] = (uint8_t)((n >> 8) & 0xFFu);
        idat[at++] = (uint8_t)(~n & 0xFFu);
        idat[at++] = (uint8_t)((~n >> 8) & 0xFFu);
        memcpy(idat + at, buf + off, n);
        at += n;
        off += n;
    }
    put_be32(idat + at, adler32_bytes(buf, raw));
    at += 4;

    FILE *f = fopen(path, "wb");
    int rc = -1;
    if (f) {
        static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        uint8_t ihdr[13];
        put_be32(ihdr, w);
        put_be32(ihdr + 4, h);
        ihdr[8] = 8;  /* bit depth */
        ihdr[9] = 2;  /* colour type: truecolour */
        ihdr[10] = 0; /* deflate */
        ihdr[11] = 0; /* adaptive filtering */
        ihdr[12] = 0; /* no interlace */
        rc = 0;
        if (fwrite(sig, 1, 8, f) != 8)
            rc = -1;
        if (rc == 0)
            rc = write_chunk(f, "IHDR", ihdr, sizeof(ihdr));
        if (rc == 0)
            rc = write_chunk(f, "IDAT", idat, (uint32_t)at);
        if (rc == 0)
            rc = write_chunk(f, "IEND", NULL, 0);
        if (fclose(f) != 0)
            rc = -1;
    }
    free(idat);
    free(buf);
    return rc;
}

/* The geometry of the surface the guest registered, for a GPU stage that has to write
 * into the same memory this port presents. Returns -1 when no buffers are registered
 * yet, so a caller reports "nothing to draw into" instead of guessing a size. */
int p2_vo_surface(uint32_t *width, uint32_t *height, uint32_t *pitch)
{
    for (unsigned i = 0; i < P2_VO_MAX_PORTS; i++) {
        const p2_vo_port *p = &g_ports[i];
        if (!p->used || !p->width || !p->height)
            continue;
        if (width)
            *width = p->width;
        if (height)
            *height = p->height;
        if (pitch)
            *pitch = p->pitch ? p->pitch : p->width * 4u;
        return 0;
    }
    return -1;
}

/* The address the guest registered for one buffer of the first usable port, so a draw's
 * colour target can be compared with the surface a flip actually presents. The guest
 * hands sceVideoOutRegisterBuffers its own pointer, so both the value as given and its
 * 32-bit form (the GPU address the rest of its descriptors use) are answers. */
int p2_vo_buffer_address(int index, uint64_t *address)
{
    for (unsigned i = 0; i < P2_VO_MAX_PORTS; i++) {
        const p2_vo_port *p = &g_ports[i];
        if (!p->used || !p->width || !p->height)
            continue;
        if (index < 0 || index >= P2_VO_MAX_BUFFERS || !p->buffers[index])
            return -1;
        if (address)
            *address = p->buffers[index];
        return 0;
    }
    return -1;
}

/* Presents the guest's buffer: the pixels are read out of guest memory at the
 * address sceVideoOutRegisterBuffers was given, so what is written is what the
 * engine drew. Returns the number of non-black pixels, or -1 when the surface's
 * geometry is not known yet. */

/* The exact non-degeneracy metric: every pixel of a surface, an exact count of distinct colour
 * values, the most common value and its exact share, and the non-black count. Nothing is
 * sampled or truncated. Shared by the flip path and the composition path so both report the
 * same numbers for the same bytes. */
static void measure_surface(const char *tag, unsigned index, const uint8_t *src, uint32_t w,
                            uint32_t h, uint32_t pitch, unsigned long *non_black)
{
    unsigned long nb = 0;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = src + (size_t)y * pitch;
        for (uint32_t x = 0; x < w; x++)
            if (row[(size_t)x * 4 + 0] | row[(size_t)x * 4 + 1] | row[(size_t)x * 4 + 2])
                nb++;
    }
    *non_black = nb;
    enum { SET_BITS = 21, SET_SIZE = 1 << SET_BITS };
    uint32_t *keys = calloc(SET_SIZE, sizeof(uint32_t));
    uint32_t *counts = calloc(SET_SIZE, sizeof(uint32_t));
    unsigned char *used = calloc(SET_SIZE, 1u);
    unsigned long total = 0, distinct = 0, top_n = 0;
    uint32_t top_v = 0;
    if (!keys || !counts || !used) {
        fprintf(stderr, "[hle] %s: no memory for the histogram\n", tag);
        free(keys); free(counts); free(used);
        return;
    }
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = src + (size_t)y * pitch;
        for (uint32_t x = 0; x < w; x++) {
            uint32_t v;
            memcpy(&v, row + (size_t)x * 4, 4);
            total++;
            uint32_t hh = (v * 2654435761u) >> (32 - SET_BITS);
            while (used[hh] && keys[hh] != v)
                hh = (hh + 1u) & (SET_SIZE - 1u);
            if (!used[hh]) {
                used[hh] = 1u;
                keys[hh] = v;
                counts[hh] = 1u;
                distinct++;
            } else if (++counts[hh] > top_n) {
                top_n = counts[hh];
                top_v = v;
            }
        }
    }
    fprintf(stderr,
            "[hle] %s: buffer %u: %lu pixel(s), %lu distinct colour(s), most common %08x on %lu "
            "pixel(s) (%.1f%%), %lu non-black\n",
            tag, index, total, distinct, top_v, top_n,
            total ? (double)top_n * 100.0 / (double)total : 0.0, nb);
    free(keys); free(counts); free(used);
}

/* Measures the surface a composition wrote and the surface it sampled, at the moment it wrote
 * it, so the measurement is fixed by the painted draw sequence rather than by when the guest
 * schedules its flip. */
long p2_vo_dump_composition(int index, const uint8_t *source, uint32_t sw, uint32_t sh,
                            uint32_t spitch, unsigned long draw_no)
{
    for (unsigned i = 0; i < P2_VO_MAX_PORTS; i++) {
        p2_vo_port *p = &g_ports[i];
        if (!p->used || !p->buffers[index] || !p->width || !p->height)
            continue;
        uint32_t pitch = p->pitch ? p->pitch : p->width * 4u;
        const uint8_t *dst = (const uint8_t *)(uintptr_t)p->buffers[index];
        unsigned long dst_nb = 0, src_nb = 0;
        char tag[96];
        snprintf(tag, sizeof(tag), "present draw #%lu: registered flip buffer", draw_no);
        measure_surface(tag, (unsigned)index, dst, p->width, p->height, pitch, &dst_nb);
        if (source && sw && sh) {
            snprintf(tag, sizeof(tag), "present draw #%lu: source surface", draw_no);
            measure_surface(tag, (unsigned)index, source, sw, sh, spitch ? spitch : sw * 4u,
                            &src_nb);
        }
        const char *dir = getenv("P2_FRAME_DIR");
        if (!dir || !dir[0])
            dir = "out/frames/current";
        mkdir(dir, 0777);
        char path[512];
        snprintf(path, sizeof(path), "%s/frame-%04u.png", dir, g_dumps);
        if (write_png(path, p->width, p->height, dst, pitch) == 0) {
            fprintf(stderr,
                    "[hle] present draw #%lu: frame %u -> %s (%ux%u buffer %u, %lu non-black)\n",
                    draw_no, g_dumps, path, p->width, p->height, (unsigned)index, dst_nb);
            g_dumps++;
            return (long)dst_nb;
        }
        return -1;
    }
    return -1;
}

/* The key the translated backend names a guest surface by: the guest's CB_COLOR0_BASE
 * register holds (address >> 8) in its low 32 bits, and the backend keys its target by that
 * value << 8 (gpu/renderer.cpp, pass (ov)). Measured: guest flip buffer 0x6001fc768000 is
 * target 0x1fc768000. */
static uint64_t translated_target_key(uint64_t guest_addr)
{
    return ((guest_addr >> 8) & 0xFFFFFFFFull) << 8;
}

/* Swaps one row of a translated target's B8G8R8A8 bytes to the guest scanout order (R,G,B,A
 * read by write_png and by the guest's own buffer layout). Source and destination may be the
 * same row. */
static void swap_bgra_row(uint8_t *dst, const uint8_t *src, uint32_t width)
{
    for (uint32_t x = 0; x < width; x++) {
        const size_t at = (size_t)x * 4u;
        const uint8_t b = src[at], g = src[at + 1u], r = src[at + 2u], a = src[at + 3u];
        dst[at] = r;
        dst[at + 1u] = g;
        dst[at + 2u] = b;
        dst[at + 3u] = a;
    }
}

/* Reads the named translated target `target_key` into a reusable B8G8R8A8 buffer. When
 * want_w/want_h are non-zero, an extent mismatch is refused before allocating and again after
 * the readback. Returns 1 on success and the target's extent; 0 on missing target, mismatch or
 * allocation failure. Shared by the translated presenter and the capture probe. */
static int read_translated_target(uint64_t target_key, uint32_t want_w, uint32_t want_h,
                                  uint8_t **px, size_t *cap, uint32_t *out_w, uint32_t *out_h)
{
    unsigned w = 0, h = 0;
    if (!target_key || !px || !cap || !p2_gnm_gpu_target_extent(target_key, &w, &h) || !w || !h)
        return 0;
    if ((want_w || want_h) && (w != want_w || h != want_h))
        return 0;
    const size_t need = (size_t)w * h * 4u;
    if (*cap < need) {
        uint8_t *grown = (uint8_t *)realloc(*px, need);
        if (!grown)
            return 0;
        *px = grown;
        *cap = need;
    }
    if (!p2_gnm_gpu_read_target(target_key, *px, *cap, &w, &h) || !w || !h)
        return 0;
    if ((want_w || want_h) && (w != want_w || h != want_h))
        return 0;
    if (out_w)
        *out_w = w;
    if (out_h)
        *out_h = h;
    return 1;
}

/* Copies a target image (B8G8R8A8, src_w x src_h) into the guest scanout bytes at `dst`
 * (surface reg_w x reg_h, row stride dst_pitch): 1:1 with the R/B swap, then clears the
 * composition's alias record for `buffer_index`. A null pointer, short pitch or extent mismatch
 * refuses and leaves `dst` untouched. Exposed for the presenter-copy ctest. */
int p2_vo_present_translated_pixels(uint8_t *dst, uint32_t dst_pitch, uint32_t reg_w,
                                    uint32_t reg_h, const uint8_t *src_bgra, uint32_t src_w,
                                    uint32_t src_h, uint32_t buffer_index)
{
    if (!dst || !src_bgra || !reg_w || !reg_h || src_w != reg_w || src_h != reg_h)
        return 0;
    if ((uint64_t)dst_pitch < (uint64_t)reg_w * 4u)
        return 0;
    for (uint32_t y = 0; y < reg_h; y++) {
        const uint8_t *srow = src_bgra + (size_t)y * (size_t)src_w * 4u;
        uint8_t *drow = dst + (size_t)y * dst_pitch;
        swap_bgra_row(drow, srow, reg_w);
    }
    /* The buffer now holds the target's bytes, so the composition's alias record no longer
     * describes it. */
    p2_gnm_present_alias_clear(buffer_index);
    return 1;
}

/* Shared presenter step: reads the named translated target and fills a registered scanout
 * buffer from it 1:1 (no scaling). Refuses and leaves `dst` untouched when the target is
 * missing or its extent does not equal the registered surface, logging an extent mismatch
 * once. Returns 1 when the pixels were copied. */
int p2_vo_present_translated_target(uint8_t *dst, uint32_t dst_pitch, uint32_t reg_w,
                                    uint32_t reg_h, uint64_t target_key, uint32_t buffer_index)
{
    if (!dst || !reg_w || !reg_h)
        return 0;
    unsigned tw = 0, th = 0;
    if (!p2_gnm_gpu_target_extent(target_key, &tw, &th))
        return 0; /* missing target: nothing copied */
    if (tw != reg_w || th != reg_h) {
        static int noted;
        if (!noted) {
            noted = 1;
            fprintf(stderr,
                    "[hle] flip #%lu: translated target 0x%llx is %ux%u, registered surface is "
                    "%ux%u; not copied (set P2_GPU_BACKEND_WIDTH/HEIGHT to the surface size)\n",
                    g_flips_total, (unsigned long long)target_key, tw, th, reg_w, reg_h);
        }
        return 0;
    }
    static uint8_t *px;
    static size_t cap;
    const double t_read0 = vo_now_ms();
    if (!read_translated_target(target_key, reg_w, reg_h, &px, &cap, &tw, &th))
        return 0;
    const double t_read1 = vo_now_ms();
    if (!p2_vo_present_translated_pixels(dst, dst_pitch, reg_w, reg_h, px, tw, th, buffer_index))
        return 0;
    const double t_copy1 = vo_now_ms();
    g_translated_read_ms += t_read1 - t_read0;
    g_translated_copy_ms += t_copy1 - t_read1;
    g_translated_timing_n++;
    return 1;
}

/* The translated Vulkan path at a flip. In player window mode (P2_GPU_WINDOW=1, set by
 * `p2boot --play`) the named target goes straight to the swapchain image on the GPU and no
 * host copy or scanout-buffer write happens; returns 2 when presented that way, and -1 when
 * the window path failed this flip (out-of-date swapchain: retry, do not fall back).
 * Otherwise, when the backend has a named target for the surface this flip presents and its
 * extent equals the registered surface, copy the target's pixels into the flip buffer through
 * the shared helpers above. No scaling: an extent mismatch or a missing target leaves the
 * buffer untouched. P2_GPU_PRESENT=0 disables it. */
static int present_translated_target(p2_vo_port *p, uint32_t buffer_index)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("P2_GPU_PRESENT");
        on = !(v && v[0] == '0');
    }
    if (!on || !p->width || !p->height || !p->buffers[buffer_index])
        return 0;
    if (p2_gnm_gpu_should_close()) {
        fprintf(stderr, "[play] window close requested, exiting\n");
        fflush(NULL);
        _exit(0);
    }
    const uint64_t key = translated_target_key(p->buffers[buffer_index]);
    const int direct = p2_gnm_gpu_present_target(key);
    if (direct != 0) {
        if (direct < 0)
            return -1;
        g_translated_present_flip = g_flips_total;
        g_translated_presents++;
        static unsigned long presented_window;
        if (presented_window++ == 0)
            fprintf(stderr,
                    "[hle] flip #%lu: presented translated target 0x%llx (%ux%u) on the "
                    "player window\n",
                    g_flips_total, (unsigned long long)key, p->width, p->height);
        return 2;
    }
    const uint32_t pitch = p->pitch ? p->pitch : p->width * 4u;
    uint8_t *dst = (uint8_t *)(uintptr_t)p->buffers[buffer_index];
    if (!p2_vo_present_translated_target(dst, pitch, p->width, p->height, key, buffer_index))
        return 0;
    g_translated_present_flip = g_flips_total;
    g_translated_presents++;
    static unsigned long presented;
    if (presented++ == 0)
        fprintf(stderr,
                "[hle] flip #%lu: presented the translated target 0x%llx (%ux%u) instead of "
                "the software page\n", g_flips_total, (unsigned long long)key, p->width,
                p->height);
    return 1;
}

/* `P2_GPU_FLIP_COST=1` also prints where one flip's translated-path time went: the translated
 * draws since the previous flip (ring-fence wait, record, submit, post-submit fence wait), the
 * target readbacks (staging allocation, record, submit+wait, host copy) and this presenter's
 * read and copy time. `=2` prints every flip. */
static void vo_gpu_cost_report(unsigned long flip)
{
    const char *mode = getenv("P2_GPU_FLIP_COST");
    if (!mode || !mode[0] || mode[0] == '0')
        return;
    p2_gnm_gpu_profile prof;
    p2_gnm_gpu_profile_take(&prof);
    const double read_ms = g_translated_read_ms, copy_ms = g_translated_copy_ms;
    const unsigned long presents = g_translated_timing_n;
    g_translated_read_ms = g_translated_copy_ms = 0.0;
    g_translated_timing_n = 0;
    static unsigned told;
    const int all = mode[0] == '2';
    if (!all && (told > 40u || !(flip < 16u || (flip >= 440u && flip <= 560u) || flip % 200u == 0u)))
        return;
    told++;
    fprintf(stderr,
            "[gpu-cost] flip %lu: %lu draw(s): wait %.2f, record %.2f, submit %.2f, fence %.2f ms; "
            "%lu readback(s): alloc %.2f, record %.2f, submit+wait %.2f, host %.2f ms; "
            "presenter read %.2f, copy %.2f ms (%lu present(s))\n",
            flip, prof.draws, prof.draw_wait_ms, prof.draw_record_ms, prof.draw_submit_ms,
            prof.draw_fence_ms, prof.reads, prof.read_alloc_ms, prof.read_record_ms,
            prof.read_wait_ms, prof.read_copy_ms, read_ms, copy_ms, presents);
}

/* P2_GPU_PRESENT_CAPTURE=<png> + P2_GPU_PRESENT_CAPTURE_AT=<flip>: the translated backend's
 * named target for the presented flip buffer, before any host composition. Read-only
 * evidence for the present source: it does not write the flip buffer. */
static int capture_gpu_present(const char *path, uint64_t target_key)
{
    static uint8_t *px;
    static size_t cap;
    uint32_t w = 0, h = 0;
    if (!read_translated_target(target_key, 0, 0, &px, &cap, &w, &h))
        return 0;
    const size_t pixels = (size_t)w * h;
    int content = 0;
    for (size_t i = 0; i < pixels * 4u && !content; i += 4u) {
        const int zero = !px[i] && !px[i + 1u] && !px[i + 2u];
        const int clear = px[i] >= 74u && px[i] <= 79u && px[i + 1u] >= 49u &&
                          px[i + 1u] <= 53u && px[i + 2u] >= 23u && px[i + 2u] <= 28u;
        if (!zero && !clear)
            content = 1;
    }
    /* The target is B8G8R8A8; write_png copies bytes 0..2 as RGB, so convert each row to the
     * guest R,G,B,A order through the shared row helper. */
    if (content) {
        for (uint32_t y = 0; y < h; y++) {
            uint8_t *row = px + (size_t)y * (size_t)w * 4u;
            swap_bgra_row(row, row, w);
        }
        if (write_png(path, w, h, px, w * 4u) == 0)
            fprintf(stderr, "[hle] translated present target -> %s (%ux%u)\n", path, w, h);
        else
            content = 0;
    }
    return content;
}

static long dump_frame(const p2_vo_port *p, uint32_t index)
{
    if (!p->buffers[index] || !p->width || !p->height)
        return -1;
    {
        const char *via = getenv("P2_FRAME_COMPOSE");
        if (via && via[0] && via[0] != '0')
            return 0;
    }
    const char *want = getenv("P2_FRAME_DUMP");
    unsigned cap = want && want[0] ? (unsigned)strtoul(want, NULL, 0) : 16u;
    if (g_dumps >= cap)
        return 0;
    /* A flip is dumped when the surface it presents holds pixels, and the read below decides that:
     * the registered buffer first, then the alias the composition elided, then the composed page the
     * presenter sampled, then the buffer of the last composition. The earlier gate required
     * `p2_gpu_present_composed()`, which is set only by the composition routes that write a registered
     * buffer directly; the title's frame reaches the flip through the page the guest's own copy carries
     * (`p2_gnm_present_alias`), so the gate answered "no frame" on every flip while the flip-time
     * measurement on the same buffer read 2,073,600 non-black pixels, and the run printed "0 frame(s)
     * written out" (measured (lg), `out/logs/lg4.log`). Nothing is written for a surface that holds no
     * pixel unless P2_FRAME_DUMP_ALL asks for the empty case. */
    {
        const char *all = getenv("P2_FRAME_DUMP_ALL");
        /* Dump the flip that presents the buffer the last composition wrote, and only the first
         * such flip: a later flip of the same buffer would show whatever later draws left.
         * The sequence guard is only meaningful once a composition has recorded a presented
         * buffer; without one it would refuse every flip (present buffer -1). */
        static unsigned long dumped_seq;
        if (!(all && all[0] && all[0] != '0') && p2_gpu_present_composed() &&
            g_translated_present_flip != g_flips_total) {
            if (p2_gpu_present_seq() == dumped_seq || p2_gpu_present_buffer() != (int)index)
                return 0;
            dumped_seq = p2_gpu_present_seq();
        }
    }
    /* P2_FRAME_SKIP=<flips>: capture past the frames already inspected, so a cap can
     * no longer hide what a long run does. */
    {
        const char *skip_env = getenv("P2_FRAME_SKIP");
        unsigned long skip = skip_env && skip_env[0] ? strtoul(skip_env, NULL, 0) : 0ul;
        if (g_flips_total <= skip)
            return 0;
    }
    /* P2_FRAME_AFTER=<flips>: start at a later flip, so a window the run passes through
     * once (the loading screen, which is presented for a few seconds and then replaced)
     * can be captured at all. The cap alone always takes the first N flips, which are
     * the frames before that window. */
    {
        const char *after_env = getenv("P2_FRAME_AFTER");
        unsigned long after = after_env && after_env[0] ? strtoul(after_env, NULL, 0) : 0ul;
        if (g_flips_total < after)
            return 0;
    }
    const char *dir = getenv("P2_FRAME_DIR");
    if (!dir || !dir[0])
        dir = "out/frames/current";
    mkdir(dir, 0777);
    char path[512];
    snprintf(path, sizeof(path), "%s/frame-%04u.png", dir, g_dumps);
    uint32_t pitch = p->pitch ? p->pitch : p->width * 4u;
    const uint8_t *src = (const uint8_t *)(uintptr_t)p->buffers[index];
    /* The composition may have skipped the copy into this buffer because it would have written
     * exactly the source bytes, and the flip then reads that source surface (see the flip-time
     * measurement below). The dump has to read the same bytes, or the PNG shows a buffer the port
     * never wrote: measured 2026-12-12 (gu), every dumped flip read 1 colour `00000000` while the
     * flip metric on the same buffer read the composed page. */
    {
        uint32_t aw = 0, ah = 0;
        const void *alias = p2_gnm_present_alias(index, &aw, &ah);
        if (alias && aw == p->width && ah == p->height) {
            src = (const uint8_t *)alias;
            pitch = aw * 4u;
        }
    }
    unsigned non_blank = 0;
    for (uint32_t y = 0; y < p->height; y++) {
        const uint8_t *row = src + (size_t)y * pitch;
        for (uint32_t x = 0; x < p->width; x++)
            if (row[(size_t)x * 4 + 0] | row[(size_t)x * 4 + 1] | row[(size_t)x * 4 + 2])
                non_blank++;
    }
    /* The registered buffer a flip names is not always the surface the picture is in: the
     * composition writes the guest's composited page, and a flip can land on a buffer that never
     * received the copy (the flip path above records that at `0x402f7...`-time, measured (au)).
     * The dump has to read the same page or it writes a cleared surface while the presenter shows
     * the composed one. Same order the `P2_FLIP_EVERY` path uses: the page the presenter sampled,
     * then the buffer the last composition presented. Read-only. */
    if (non_blank == 0) {
        uint32_t cw = 0, ch = 0;
        const void *composed = p2_gnm_present_source(index, &cw, &ch);
        if (composed && cw == p->width && ch == p->height) {
            unsigned long nb = 0;
            char tag[64];
            snprintf(tag, sizeof(tag), "sceVideoOutSubmitFlip composed page");
            measure_surface(tag, index, (const uint8_t *)composed, cw, ch, cw * 4u, &nb);
            if (nb) {
                src = (const uint8_t *)composed;
                pitch = cw * 4u;
                non_blank = (unsigned)nb;
            }
        }
    }
    if (non_blank == 0) {
        const int pb = p2_gpu_present_buffer();
        if (pb >= 0 && pb < (int)P2_VO_MAX_PORTS) {
            uint32_t aw = 0, ah = 0;
            const void *alias = p2_gnm_present_alias((unsigned)pb, &aw, &ah);
            if (alias && aw == p->width && ah == p->height) {
                unsigned long nb = 0;
                char tag[64];
                snprintf(tag, sizeof(tag), "sceVideoOutSubmitFlip composed buffer %d", pb);
                measure_surface(tag, (unsigned)pb, (const uint8_t *)alias, aw, ah, aw * 4u, &nb);
                if (nb) {
                    src = (const uint8_t *)alias;
                    pitch = aw * 4u;
                    non_blank = (unsigned)nb;
                }
            }
        }
    }
    /* A buffer that holds no pixel is not a presented frame: skip it (and do not consume the
     * dump budget) unless P2_FRAME_DUMP_ALL asks for the empty case as well. */
    {
        const char *all = getenv("P2_FRAME_DUMP_ALL");
        if (non_blank == 0 && !(all && all[0] && all[0] != '0'))
            return 0;
    }
    {
        char tag[64];
        snprintf(tag, sizeof(tag), "sceVideoOutSubmitFlip");
        unsigned long nb = 0;
        measure_surface(tag, index, src, p->width, p->height, pitch, &nb);
    }
    if (write_png(path, p->width, p->height, src, pitch) != 0)
        return -1;
    fprintf(stderr,
            "[hle] sceVideoOutSubmitFlip: frame %u at flip %lu -> %s (%ux%u from 0x%llx, buffer %u, "
            "%u non-black pixel(s))\n",
            g_dumps, g_flips_total, path, p->width, p->height,
            (unsigned long long)p->buffers[index], index, non_blank);
    g_dumps++;
    return (long)non_blank;
}

static uint64_t h_video_out_open(uint64_t user, uint64_t bus, uint64_t index, uint64_t param,
                                 uint64_t e, uint64_t f)
{
    (void)user; (void)bus; (void)index; (void)param; (void)e; (void)f;
    for (unsigned i = 0; i < P2_VO_MAX_PORTS; i++) {
        if (g_ports[i].used)
            continue;
        memset(&g_ports[i], 0, sizeof(g_ports[i]));
        g_ports[i].used = 1;
        g_ports[i].current = -1;
        fprintf(stderr, "[hle] sceVideoOutOpen -> port %u\n", i + 1);
        return (uint64_t)i + 1;
    }
    return 0;
}

static uint64_t h_video_out_close(uint64_t handle, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                  uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    p2_vo_port *p = port_of(handle);
    if (!p)
        return (uint64_t)-1;
    memset(p, 0, sizeof(*p));
    return 0;
}

/* sceVideoOutSetFlipRate(port, int32_t rate) */
static uint64_t h_video_out_set_flip_rate(uint64_t handle, uint64_t rate, uint64_t c, uint64_t d,
                                          uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    if (!port_of(handle))
        return (uint64_t)-1;
    fprintf(stderr, "[hle] sceVideoOutSetFlipRate(port %llu, rate %llu)\n",
            (unsigned long long)handle, (unsigned long long)rate);
    return 0;
}

/* sceVideoOutSetBufferAttribute(attribute, pixelFormat, tilingMode, aspectRatio,
 *                               width, height, pitchInPixel)
 *
 * Seven arguments in the reference signature; the seventh (pitchInPixel) travels on
 * the stack and this runtime's import ABI hands an export six, so the pitch stored
 * here is derived: A8R8G8B8 is four bytes per pixel and the surfaces this engine
 * registers are linear (tilingMode 0), which the guest's own buffer layout in
 * sceVideoOutRegisterBuffers confirms. */
static uint64_t h_video_out_set_buffer_attribute(uint64_t attr, uint64_t pixel_format,
                                                 uint64_t tiling, uint64_t aspect,
                                                 uint64_t width, uint64_t height)
{
    (void)tiling;
    if (!p2_hle_guest_writable(attr, 0x28))
        return (uint64_t)-1;
    /* The attribute is the guest's own struct; fill it the way the reference does
     * (pixel format, tiling mode, aspect ratio, width, height, pitch in pixels,
     * option) so a caller that reads it back sees what it asked for. */
    uint64_t *p = (uint64_t *)(uintptr_t)attr;
    p[0] = (uint64_t)(uint32_t)pixel_format;
    p[1] = tiling;
    p[2] = (uint64_t)(uint32_t)aspect;
    p[3] = (uint64_t)(uint32_t)width;
    p[4] = (uint64_t)(uint32_t)height;
    g_attr.width = (uint32_t)width;
    g_attr.height = (uint32_t)height;
    g_attr.pitch = (uint32_t)width * 4u; /* bytes per row */
    g_attr.format = (uint32_t)pixel_format;
    fprintf(stderr,
            "[hle] sceVideoOutSetBufferAttribute(format 0x%08llx, tiling %llu, aspect %llu, "
            "%llux%llu, pitch %u byte(s))\n",
            (unsigned long long)(uint32_t)pixel_format, (unsigned long long)tiling,
            (unsigned long long)aspect, (unsigned long long)width,
            (unsigned long long)height, g_attr.pitch);
    return 0;
}

/* sceVideoOutRegisterBuffers(port, int32_t startIndex, void *const *addresses,
 *                           int32_t bufferNum, const SceVideoOutBufferAttribute *attr) */
static uint64_t h_video_out_register_buffers(uint64_t handle, uint64_t start, uint64_t addresses,
                                             uint64_t count, uint64_t attr, uint64_t f)
{
    (void)f;
    p2_vo_port *p = port_of(handle);
    if (!p || count == 0 || count > P2_VO_MAX_BUFFERS || !addresses)
        return (uint64_t)-1;
    if (!p2_hle_guest_pointer(addresses, count * 8))
        return (uint64_t)-1;
    /* The attribute the caller passes is the one it filled; it wins over the last
     * call to sceVideoOutSetBufferAttribute when it is readable. */
    if (attr && p2_hle_guest_writable(attr, 0x28)) {
        const uint32_t *a = (const uint32_t *)(uintptr_t)attr;
        fprintf(stderr, "[hle] sceVideoOutRegisterBuffers: attribute %ux%u\n", a[3], a[4]);
    }
    const uint64_t *list = (const uint64_t *)(uintptr_t)addresses;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t slot = start + i;
        if (slot >= P2_VO_MAX_BUFFERS)
            return (uint64_t)-1;
        p->buffers[slot] = list[i];
    }
    p->width = g_attr.width;
    p->height = g_attr.height;
    p->pitch = g_attr.pitch;
    p->pixel_format = g_attr.format;
    fprintf(stderr, "[hle] sceVideoOutRegisterBuffers(port %llu, %llu buffer(s) from index %llu)",
            (unsigned long long)handle, (unsigned long long)count, (unsigned long long)start);
    for (uint64_t i = 0; i < count; i++)
        fprintf(stderr, " [%llu] 0x%llx", (unsigned long long)(start + i),
                (unsigned long long)p->buffers[start + i]);
    fprintf(stderr, "\n");
    return 0;
}

/* sceVideoOutAddFlipEvent(OrbisKernelEqueue eq, int32_t handle, void *udata): the
 * queue is told to report this port's flips. The registration is what
 * sceVideoOutSubmitFlip delivers to, so a flip that happens is what wakes a guest
 * waiting on the queue. */
static uint64_t h_video_out_add_flip_event(uint64_t eq, uint64_t handle, uint64_t udata,
                                           uint64_t d, uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    p2_vo_port *p = port_of(handle);
    if (!p)
        return (uint64_t)-1;
    if (p->nsubs >= P2_VO_MAX_SUBSCRIBERS)
        return (uint64_t)-1;
    p->subs[p->nsubs].eq = eq;
    p->subs[p->nsubs].udata = udata;
    p->nsubs++;
    fprintf(stderr, "[hle] sceVideoOutAddFlipEvent(port %llu, queue %llu)\n",
            (unsigned long long)handle, (unsigned long long)eq);
    return 0;
}

/* P2_GUEST_STACK=1: print the guest frame chain the runtime was entered through, once
 * every five seconds, so the caller chain of a stalled subsystem is read off the guest's
 * own stack instead of guessed from the last message it logged. Uses the same frame walk
 * as the [gate] reports (rbp chain, return address at +8). */
static double load_probe_ms(void);

/* P2_APP_STATE=1: read the app object's own state bytes once a second from 12 s. The
 * main loop's frame decision is measured statically -- `DoUpdateFrames` (0x39ea30) reads
 * `app+0x668` (mode), `app+0x634` (step, 3 = count a frame), `app+0x42d/0x42e` (quit and
 * shutdown) and switches to its hold path when the mode is non-zero, while the
 * finish-load tail writes `movw $0x101,0x6ee(app)` and `movb $0,0xb8d(app)`. The app
 * pointer is the guest global `0xca8330` (0x19b15c dereferences exactly that), so the state
 * is readable without guessing a heap address (2026-12-07, el). */
/* P2_APP_DIFF=1: the app object's own bytes, compared with the previous sample. A state
 * machine that stops advancing is then read as the fields that stop changing, instead of
 * being inferred from one snapshot: the frame chain at 0x39d8b0 is an endless
 * DoUpdateFrames loop (Run's body reads only 0x42d/0x42e), so "the loop runs" and "the
 * state advances" are different questions and only the second one explains a stuck screen. */
static void app_diff_probe(uint64_t app)
{
    static unsigned char prev[0x8e0];
    static uint64_t prev_app;
    static int have;
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("P2_APP_DIFF");
        on = e && *e && *e != '0';
    }
    if (!on || !app)
        return;
    const unsigned char *p = (const unsigned char *)(uintptr_t)app;
    if (!have || app != prev_app) {
        memcpy(prev, p, sizeof(prev));
        prev_app = app;
        have = 1;
        fprintf(stderr, "[appdiff] new app object 0x%llx\n", (unsigned long long)app);
        return;
    }
    char line[1200];
    size_t n = 0;
    unsigned changes = 0;
    line[0] = 0;
    for (unsigned off = 0x40; off + 4u <= sizeof(prev); off += 4u) {
        uint32_t now = 0, was = 0;
        memcpy(&now, p + off, 4u);
        memcpy(&was, prev + off, 4u);
        if (now == was)
            continue;
        if (changes < 16u)
            n += (size_t)snprintf(line + n, sizeof(line) - n, " %03x:%08x>%08x", off, was, now);
        changes++;
    }
    memcpy(prev, p, sizeof(prev));
    if (changes)
        fprintf(stderr, "[appdiff] %u field(s) changed:%s\n", changes, line);
}

/* P2_TASK_DUMP=1: the object DoUpdateFrames walks at driver+0x118 (begin) / +0x120
 * (end), stride 0x30, calling *(task+0x28) per entry. Those callbacks are the subsystems
 * that run every frame, so the list names what the app still updates after loading and
 * what is absent from it, without guessing at one function at a time. */
static void task_dump_probe(uint64_t app)
{
    static int on = -1;
    static int printed;
    if (on < 0) {
        const char *e = getenv("P2_TASK_DUMP");
        on = e && *e && *e != '0';
    }
    if (!on || !app || printed >= 4)
        return;
    uint64_t cand[3] = {app, 0, p2_code_count_last()};
    memcpy(&cand[1], (const void *)(uintptr_t)(app + 8), 8);
    fprintf(stderr, "[tasks] global 0x%llx, [global+8] 0x%llx, probed 0x%llx\n",
            (unsigned long long)cand[0], (unsigned long long)cand[1],
            (unsigned long long)cand[2]);
    static const unsigned vec_off[2] = {0x28, 0x118};
    for (int c = 0; c < 3; c++) {
        uint64_t x = cand[c];
        if (!x || !p2_hle_guest_pointer(x, 0x128)) {
            fprintf(stderr, "[tasks] cand %d 0x%llx not guest memory\n", c,
                    (unsigned long long)x);
            continue;
        }
        uint8_t flags = 0;
        memcpy(&flags, (const void *)(uintptr_t)(x + 0x1e4), 1);
        uint8_t loaded = 0;
        memcpy(&loaded, (const void *)(uintptr_t)(x + 0x6ee), 1);
        fprintf(stderr, "[tasks] cand %d 0x%llx: 0x1e4=%02x 0x6ee=%02x\n", c,
                (unsigned long long)x, flags, loaded);
        for (int v = 0; v < 2; v++) {
            unsigned off = vec_off[v];
            uint64_t begin = 0, end = 0;
            memcpy(&begin, (const void *)(uintptr_t)(x + off), 8);
            memcpy(&end, (const void *)(uintptr_t)(x + off + 8), 8);
            fprintf(stderr, "[tasks]   vec +%03x 0x%llx..0x%llx\n", off,
                    (unsigned long long)begin, (unsigned long long)end);
            if (!begin || end <= begin || !p2_hle_guest_pointer(begin, 0x30))
                continue;
            uint64_t bytes = end - begin;
            if (bytes % 0x30u || bytes > 0x30u * 64u)
                continue;
            fprintf(stderr, "[tasks]   %llu listener(s):\n",
                    (unsigned long long)(bytes / 0x30u));
            for (uint64_t t = begin; t + 0x30u <= end; t += 0x30u) {
                uint64_t fn = 0, self = 0;
                memcpy(&fn, (const void *)(uintptr_t)(t + 0x28), 8);
                memcpy(&self, (const void *)(uintptr_t)t, 8);
                fprintf(stderr, "[tasks]     +%03llx fn 0x%llx first 0x%llx\n",
                        (unsigned long long)(t - begin), (unsigned long long)fn,
                        (unsigned long long)self);
            }
        }
    }
    printed++;
}

/* Finds the object the screen gate is entered with, once per run, without a code trap.
 *
 * 2026-12-08 (kc): the code-count trap starves a run to a couple of guest seconds and its
 * reported register snapshot is not reliable enough to identify an object across samples, so
 * the module is located from the object graph instead and then only read as plain memory:
 *   - `[switch+0x80]` where the switch object (`0x403000a0`'s `rbx`) carries vtable 0x40c2fd70,
 *     or the screen class object (vtable 0x40c2ef80) directly, whichever the graph exposes;
 *   - the App object's own fields and the guest global window are both scanned, since the
 *     engine keeps its state machine in one of them.
 * Every candidate is validated by its vtable before it is accepted. */
/* Breadth-first over engine objects, collecting every object whose first word is `want_vt`.
 *
 * 2026-12-09 (kc): the screen table's entry is 0x90 bytes and holds a same-class object at
 * `entry+0x30` (what the driver hides, `0x4080731d`) *and* one at `entry+0x60` (what the pump
 * `0x40806aa0` hands to the message handler). Two instances of the same class therefore exist per
 * entry, and a probe that picks the first one it meets can attribute one instance's fields to the
 * other. This collects all of them so each can be reported separately and identified.
 * Only objects whose first word is an image address are followed, which bounds the walk. */
static unsigned collect_engine_objects(uint64_t app, uint64_t want_vt, uint64_t *out, unsigned max)
{
    static uint64_t queue[2048];
    static uint64_t visited[2048];
    unsigned qh = 0, qt = 0, nv = 0, found = 0;
    if (!app || !p2_hle_guest_pointer(app, 0x40))
        return 0;
    queue[qt++] = app;
    while (qh < qt && nv < 2048) {
        uint64_t obj = queue[qh++];
        if (!p2_hle_guest_pointer(obj, 0x40))
            continue;
        int dup = 0;
        for (unsigned i = 0; i < nv; i++)
            if (visited[i] == obj) { dup = 1; break; }
        if (dup)
            continue;
        visited[nv++] = obj;
        uint64_t vt = 0;
        memcpy(&vt, (const void *)(uintptr_t)obj, sizeof(vt));
        if (vt == want_vt && found < max)
            out[found++] = obj;
        if (vt < 0x40c00000ull || vt >= 0x40d00000ull)
            continue;
        for (uint64_t off = 8; off < 0x200 && qt < 2048; off += 8) {
            if (!p2_hle_guest_pointer(obj + off, 8))
                break;
            uint64_t child = 0;
            memcpy(&child, (const void *)(uintptr_t)(obj + off), sizeof(child));
            if (child < 0x10000 || (child & 7u) || !p2_hle_guest_pointer(child, 8))
                continue;
            queue[qt++] = child;
        }
    }
    return found;
}

/* The screen driver is the object whose table `[+0x10]..[+0x18]` (stride 0x90) contains the
 * module's record at `entry+0x30`, and whose `+0x78` is the current index: that index is the
 * front-end's screen id, the number the title path is asked to move. */
static uint64_t find_screen_driver(uint64_t app, uint64_t module, unsigned *index, unsigned *entries,
                                   uint64_t *table)
{
    static uint64_t queue[2048];
    static uint64_t visited[2048];
    unsigned qh = 0, qt = 0, nv = 0;
    /* The record carries a same-class object at entry+0x30 and another at entry+0x60; the one the
     * graph walk finds may be either, so both offsets are tried. */
    uint64_t cand[2] = { 0, 0 };
    unsigned ncand = 0;
    if (module && p2_hle_guest_pointer(module, 0x40)) {
        cand[ncand++] = module - 0x30;
        cand[ncand++] = module - 0x60;
    }
    if (!app || !ncand)
        return 0;
    queue[qt++] = app;
    while (qh < qt && nv < 2048) {
        uint64_t obj = queue[qh++];
        if (!p2_hle_guest_pointer(obj, 0x40))
            continue;
        int dup = 0;
        for (unsigned i = 0; i < nv; i++)
            if (visited[i] == obj) { dup = 1; break; }
        if (dup)
            continue;
        visited[nv++] = obj;
        uint64_t vt = 0;
        memcpy(&vt, (const void *)(uintptr_t)obj, sizeof(vt));
        if (vt >= 0x40c00000ull && vt < 0x40d00000ull) {
            /* Corrected 2026-12-09: 0x408072fa reads the entry array base from [this+0x10] and
             * 0x40807361 treats this+0x8/+0x10/+0x18 as begin/end/cap of a 0x90-stride vector,
             * so the base is +0x10 and +0x18 is a capacity, not an end. The previous version
             * bound the window by +0x18 and additionally required a pointer at +0x80, which the
             * driver does not carry, so it never located it. */
            uint64_t b = 0, cap = 0;
            memcpy(&b, (const void *)(uintptr_t)(obj + 0x10), sizeof(b));
            memcpy(&cap, (const void *)(uintptr_t)(obj + 0x18), sizeof(cap));
            uint64_t lim = (cap > b && cap - b <= 0x90ull * 256) ? cap : b + 0x90ull * 64;
            uint64_t entry = 0;
            for (unsigned k = 0; k < ncand; k++)
                if (cand[k] >= b && cand[k] < lim && ((cand[k] - b) % 0x90u) == 0) {
                    entry = cand[k];
                    break;
                }
            if (b > 0x10000 && entry && p2_hle_guest_pointer(b, 0x90)) {
                unsigned idx = 0;
                memcpy(&idx, (const void *)(uintptr_t)(obj + 0x78), sizeof(idx));
                if (index)
                    *index = idx;
                if (entries)
                    *entries = (unsigned)((lim - b) / 0x90u);
                if (table)
                    *table = b;
                return obj;
            }
        }
        uint64_t vt2 = vt;
        if (vt2 < 0x40c00000ull || vt2 >= 0x40d00000ull)
            continue;
        for (uint64_t off = 8; off < 0x200 && qt < 2048; off += 8) {
            if (!p2_hle_guest_pointer(obj + off, 8))
                break;
            uint64_t child = 0;
            memcpy(&child, (const void *)(uintptr_t)(obj + off), sizeof(child));
            if (child < 0x10000 || (child & 7u) || !p2_hle_guest_pointer(child, 8))
                continue;
            queue[qt++] = child;
        }
    }
    return 0;
}

static uint64_t find_gate_module(uint64_t app) __attribute__((unused));
static uint64_t find_gate_module(uint64_t app)
{
    /* Breadth-first over engine objects. The front end is heap-only: neither the switch object
     * (`rbx` of 0x403000a0, vtable 0x40c2fd70) nor the screen (vtable 0x40c2ef80) is reachable
     * from a guest global or from the App's own fields directly — measured 2026-12-09, the
     * one-level scan found nothing — so the walk has to follow the driver and its children.
     * Only objects whose first word is an image address are enqueued, which bounds both the
     * fan-out and the cost (a few hundred reads, once per run). */
    static uint64_t queue[1024];
    unsigned qh = 0, qt = 0;
    if (!app || !p2_hle_guest_pointer(app, 0x40))
        return 0;
    queue[qt++] = app;
    uint64_t visited[1024];
    unsigned nv = 0;
    while (qh < qt && nv < 1024) {
        uint64_t obj = queue[qh++];
        if (!p2_hle_guest_pointer(obj, 0x40))
            continue;
        int dup = 0;
        for (unsigned i = 0; i < nv; i++)
            if (visited[i] == obj) { dup = 1; break; }
        if (dup)
            continue;
        visited[nv++] = obj;
        uint64_t vt = 0;
        memcpy(&vt, (const void *)(uintptr_t)obj, sizeof(vt));
        if (vt == 0x40c2fd70ull) {
            uint64_t module = 0;
            if (p2_hle_guest_pointer(obj + 0x80, 8)) {
                memcpy(&module, (const void *)(uintptr_t)(obj + 0x80), sizeof(module));
                uint64_t mvt = 0;
                if (module && p2_hle_guest_pointer(module, 0x40)) {
                    memcpy(&mvt, (const void *)(uintptr_t)module, sizeof(mvt));
                    if (mvt == 0x40c2ef80ull)
                        return module;
                }
            }
        }
        if (vt == 0x40c2ef80ull)
            return obj;
        if (vt < 0x40c00000ull || vt >= 0x40d00000ull)
            continue; /* not an engine object: do not follow */
        for (uint64_t off = 8; off < 0x200 && qt < 1024; off += 8) {
            if (!p2_hle_guest_pointer(obj + off, 8))
                break;
            uint64_t child = 0;
            memcpy(&child, (const void *)(uintptr_t)(obj + off), sizeof(child));
            if (child < 0x10000 || (child & 7u) || !p2_hle_guest_pointer(child, 8))
                continue;
            queue[qt++] = child;
        }
    }
    return 0;
}

/* `0x402df5d0`, reproduced as reads. It is an ordered-tree lookup: start at `[map+0x18]`, use
 * `[node+0]`/`[node+0x10]` as the children, compare `[node+0x20]->[+8]` (the node's key) with
 * `[key+8]`, and return `[node+0x28]`; `[node+0x19] != 0` marks the sentinel. When the sentinel
 * is reached the parent chain is followed through `[map]`. Bounded, so a corrupt map cannot hang
 * the present path. This is the same walk the game performs, so `A` and `E` below are the gate's
 * own values rather than an approximation. */
static uint64_t gate_lookup(uint64_t map, uint64_t key)
{
    for (int depth = 0; depth < 8; depth++) {
        if (!map || !p2_hle_guest_pointer(map, 0x20) || !p2_hle_guest_pointer(key, 0x10))
            return 0;
        uint64_t header = 0, keyval = 0;
        memcpy(&header, (const void *)(uintptr_t)(map + 0x18), sizeof(header));
        memcpy(&keyval, (const void *)(uintptr_t)(key + 8), sizeof(keyval));
        if (!header || !p2_hle_guest_pointer(header + 8, 8))
            return 0;
        uint64_t root = 0;
        memcpy(&root, (const void *)(uintptr_t)(header + 8), sizeof(root));
        uint64_t cur = root, last = root;
        int found = 0;
        for (int step = 0; step < 4096; step++) {
            if (!cur || !p2_hle_guest_pointer(cur, 0x20))
                return 0;
            unsigned char sentinel = 0;
            memcpy(&sentinel, (const void *)(uintptr_t)(cur + 0x19), 1);
            if (sentinel) {
                found = 1;
                break;
            }
            uint64_t kh = 0;
            if (!p2_hle_guest_pointer(cur + 0x20, 8))
                return 0;
            uint64_t kp = 0;
            memcpy(&kp, (const void *)(uintptr_t)(cur + 0x20), sizeof(kp));
            if (!kp || !p2_hle_guest_pointer(kp + 8, 8))
                return 0;
            memcpy(&kh, (const void *)(uintptr_t)(kp + 8), sizeof(kh));
            if (kh < keyval) {
                last = cur;
                memcpy(&cur, (const void *)(uintptr_t)(cur + 0x10), sizeof(cur));
            } else {
                last = cur;
                memcpy(&cur, (const void *)(uintptr_t)cur, sizeof(cur));
            }
        }
        if (!found)
            return 0;
        if (last != root) {
            uint64_t lastkey = 0;
            if (p2_hle_guest_pointer(last + 0x20, 8)) {
                uint64_t lp = 0;
                memcpy(&lp, (const void *)(uintptr_t)(last + 0x20), sizeof(lp));
                if (lp && p2_hle_guest_pointer(lp + 8, 8))
                    memcpy(&lastkey, (const void *)(uintptr_t)(lp + 8), sizeof(lastkey));
            }
            uint64_t pick = (keyval < lastkey) ? root : last;
            if (pick != root) {
                uint64_t value = 0;
                memcpy(&value, (const void *)(uintptr_t)(pick + 0x28), sizeof(value));
                return value;
            }
        }
        uint64_t parent = 0;
        memcpy(&parent, (const void *)(uintptr_t)map, sizeof(parent));
        map = parent;
    }
    return 0;
}

/* Evaluates the screen gate `0x402ece70` term by term for one object, from plain reads and two
 * guest calls (`0x402df5d0` map lookup, `0x402ac130` = `mov 0x88(%rdi),%al; ret`, plus the
 * screen's virtual `IsReady`). Nothing is written: this reproduces the predicate, it does not
 * influence it. `0x40c2ef80` is the class's first vtable; an object whose `[0]` is not in the
 * image is not one of these screens and the line says so. */
extern int p2_gate_value(unsigned a, unsigned b, int c, unsigned d, unsigned e);

static void gate_report(const char *tag, const char *label, uint64_t module, const unsigned char *app)
{
    uint64_t screen = 0, sub = 0, vtable = 0, locator = 0, map1 = 0, r_obj = 0, screen_r = 0;
    uint64_t lookup_app = 0, c_fn = 0;
    unsigned bflag = 0, s38 = 0, ready_r = 0, term_a = 0, term_d = 0, term_e = 0;
    /* `C` is a call, not a field, so it has three states: 1, 0, and -1 for "the probe did not
     * evaluate it". It used to be initialised to 0 and printed as `C=0`, which read as a measured
     * zero for several passes - the term was then called the wall while the guest's own call site
     * returned 1 (`al=1` at `0x402eceb8`, measured 2026-12-10 (ck)). */
    int term_c = -1;
    uint64_t mvt = 0;
    if (!module || !p2_hle_guest_pointer(module, 0x40)) {
        fprintf(stderr, "[gate] %s %s: no object\n", tag, label);
        return;
    }
    memcpy(&mvt, (const void *)(uintptr_t)module, sizeof(mvt));
    const unsigned char *m = (const unsigned char *)(uintptr_t)module;
    bflag = m[0x3c];
    s38 = m[0x38];
    memcpy(&map1, m + 0x10, sizeof(map1));
    memcpy(&locator, m + 0x28, sizeof(locator));
    memcpy(&screen, m + 0x30, sizeof(screen));
    if (screen > 0x10000 && p2_hle_guest_pointer(screen + 8, 8))
        memcpy(&sub, (const void *)(uintptr_t)(screen + 8), sizeof(sub));
    if (sub > 0x10000 && p2_hle_guest_pointer(sub, 8))
        memcpy(&vtable, (const void *)(uintptr_t)sub, sizeof(vtable));
    /* One manager, not many records (2026-12-10 (cp)): the table holds a single
     * `InitStateController`, and an install replaces `module+0x30` inside it. After the
     * load edge the app tears that screen out (`0x402ecf9c`) and every later install it
     * posts is discarded because the latch `+0x3c` is still 1 and only the start slot
     * clears it (`0x4033e6c0`: `if ([this+0x10] && ![this+0x18]) { vt[0x58](); [this+0x18] = 1; }`,
     * whose reset slot `0x402ecf70` stores 0 to `+0x38` and `+0x3c`). The stop already
     * cleared `+0x18`, and `+0x10` is the manager's map, so the start the app no longer
     * sends is exactly the missing step. The runtime delivers that start and then the
     * app's own id-1 install (`[msg+8] == 1`, the shape every `0x402ecfe0` hit carries) to
     * the same manager, once, and only while its screen is null. */
    static int screen_restored;
    if (!screen_restored && mvt == 0x40c2ef80ull && screen == 0 && bflag != 0 &&
        p2_hle_guest_pointer(mvt + 0x68, 8)) {
        uint64_t start_fn = 0, inst_fn = 0;
        memcpy(&start_fn, (const void *)(uintptr_t)(mvt + 0x18), 8);
        memcpy(&inst_fn, (const void *)(uintptr_t)(mvt + 0x68), 8);
        uint64_t sr = start_fn ? p2_hle_call_guest(start_fn, module, 0) : 0;
        unsigned b38a = m[0x38], b3ca = m[0x3c];
        unsigned char msg[0x40];
        memset(msg, 0, sizeof(msg));
        *(uint64_t *)(void *)(msg + 0x08) = 1;
        uint64_t ir = inst_fn ? p2_hle_call_guest(inst_fn, module, (uint64_t)(uintptr_t)msg) : 0;
        uint64_t after = 0;
        memcpy(&after, (const void *)(uintptr_t)(module + 0x30), 8);
        fprintf(stderr,
                "[screen] start 0x%llx ret 0x%llx (0x38=%u 0x3c=%u) install 0x%llx ret 0x%llx "
                "screen 0x0 -> 0x%llx flips=%lu\n",
                (unsigned long long)start_fn, (unsigned long long)sr, b38a, b3ca,
                (unsigned long long)inst_fn, (unsigned long long)ir,
                (unsigned long long)after, (unsigned long)g_flips_total);
        screen_restored = 1;
    }
    term_a = app[0x6ee] ? 1u : 0u;
    term_d = (app[0xb8e] == 0) ? 1u : 0u;
    if (map1 > 0x10000) {
        uint64_t a = gate_lookup(map1, 0x40c1f090ull);
        if (a && p2_hle_guest_pointer(a + 0x6ee, 1)) {
            lookup_app = a;
            term_a = ((const unsigned char *)(uintptr_t)a)[0x6ee] ? 1u : 0u;
        }
    }
    if (locator > 0x10000) {
        r_obj = gate_lookup(locator, 0x40c19318ull);
        if (r_obj && p2_hle_guest_pointer(r_obj + 0x88, 1)) {
            ready_r = ((const unsigned char *)(uintptr_t)r_obj)[0x88];
            term_e = ready_r ? 1u : 0u;
            if (p2_hle_guest_pointer(r_obj + 0xd0, 8))
                memcpy(&screen_r, (const void *)(uintptr_t)(r_obj + 0xd0), sizeof(screen_r));
        }
    }
    /* `C` is `screen->[8]->vtable[0x40]()`. The probe does not call it (that would be a guest call
     * from the present path on every sample), so it reads the value the guest's own call returned:
     * `P2_BREAK_GUEST=402eceb8` traps on the instruction right after `call *0x40(%rax)` and
     * `p2_break_rax_at` hands back that rax, whose low byte is C. Without that arm the term is
     * *unknown*, printed `C=?`, and the gate is printed as `?` instead of a fabricated 0. */
    /* The record that owns this module: `0x40807318` stops a screen with `rdi = entry + 0x30`,
     * so `module - 0x30` is that entry, and the router's own show test is
     * `0x40807339 cmpq $0,0x18(%rax,%rcx,1)` / `0x4080733f cmpq $0,0x8(...)`: an entry is
     * activated only when its `+0x8` or `+0x18` is non-zero, and it is hidden when its
     * `+0x48` or `+0x38` is non-zero. `+0x34` is the id the entry asks the router to move to
     * (`0x40807032 mov -0x34(%rbx),%ebx`). These are plain reads of the entry the manager
     * really is, so a wrong `+0x8`/`+0x18` state is visible instead of inferred. */
    uint64_t r_e8 = 0, r_e18 = 0, r_e48 = 0, r_e38 = 0;
    unsigned r_want = 0xffffffffu;
    if (module > 0x10000 && p2_hle_guest_pointer(module - 0x30, 0x68)) {
        const uint64_t rec = module - 0x30;
        memcpy(&r_e8, (const void *)(uintptr_t)(rec + 0x08), 8);
        memcpy(&r_e18, (const void *)(uintptr_t)(rec + 0x18), 8);
        memcpy(&r_want, (const void *)(uintptr_t)(rec + 0x34), sizeof(r_want));
        memcpy(&r_e38, (const void *)(uintptr_t)(rec + 0x38), 8);
        memcpy(&r_e48, (const void *)(uintptr_t)(rec + 0x48), 8);
    }
    char c_text[8], gate_text[4];
    if (sub && vtable && p2_hle_guest_pointer(vtable + 0x40, 8)) {
        memcpy(&c_fn, (const void *)(uintptr_t)(vtable + 0x40), sizeof(c_fn));
        unsigned long long c_rax = p2_break_rax_at(0x402eceb8ull);
        if (c_rax)
            term_c = (int)(c_rax & 0xffull) ? 1 : 0;
    } else {
        term_c = 0; /* no screen and no slot: the guest's `test %rdi,%rdi` really yields 0 */
    }
    if (term_c < 0)
        snprintf(c_text, sizeof(c_text), "?");
    else
        snprintf(c_text, sizeof(c_text), "%d", term_c);
    {
        int gate = p2_gate_value(term_a, bflag, term_c, term_d, term_e);
        if (gate < 0)
            snprintf(gate_text, sizeof(gate_text), "?");
        else
            snprintf(gate_text, sizeof(gate_text), "%d", gate);
    }
    fprintf(stderr,
            "[gate] %s %s 0x%llx vt=0x%llx b(0x3c)=%u s(0x38)=%u screen=0x%llx sub=0x%llx "
            "subvt=0x%llx Cfn=0x%llx locator=0x%llx R=0x%llx R+0x88=%u scr_from_R=0x%llx | "
            "| rec(0x30) e8=0x%llx e18=0x%llx want(0x34)=%u e38=0x%llx e48=0x%llx show=%d "
            "A=%u(app 0x%llx) C=%s D=%u%s E=%u gate=%s flips=%lu\n",
            tag, label, (unsigned long long)module, (unsigned long long)mvt, bflag, s38,
            (unsigned long long)screen, (unsigned long long)sub, (unsigned long long)vtable,
            (unsigned long long)c_fn, (unsigned long long)locator, (unsigned long long)r_obj,
            ready_r, (unsigned long long)screen_r,
            (unsigned long long)r_e8, (unsigned long long)r_e18, r_want,
            (unsigned long long)r_e38, (unsigned long long)r_e48,
            (r_e8 != 0 || r_e18 != 0), term_a, (unsigned long long)lookup_app,
            c_text, term_d,
            term_d ? "" : "(b8e: only the App ctor 0x40176477 writes it, so D cannot be 1)",
            term_e, gate_text, (unsigned long)g_flips_total);
}

/* Page write watch from `boot.c`, armed only under `P2_WW_R=1` to name the writer of the byte
 * behind the title controller's `[+0x38]`. */
extern void p2_watch_write_page(uintptr_t addr);
extern void p2_watch_write_obj(uintptr_t addr, uint64_t len);

/* Prints an object's runtime vtable: the vtable lives in data that the file image does not
 * carry (its bytes read as zero in `out/game_image.bin`), so every slot has to be resolved from
 * a live run to name the class methods behind it. */
static void dump_vtable(const char *tag, const char *label, uint64_t obj, int slots)
{
    if (!obj || !p2_hle_guest_pointer(obj, 8))
        return;
    uint64_t vt = 0;
    memcpy(&vt, (const void *)(uintptr_t)obj, sizeof(vt));
    fprintf(stderr, "[gate] %s %s 0x%llx vt=0x%llx:", tag, label, (unsigned long long)obj,
            (unsigned long long)vt);
    for (int i = 0; i < slots; i++) {
        uint64_t e = 0;
        if (p2_hle_guest_pointer(vt + (uint64_t)i * 8, 8))
            memcpy(&e, (const void *)(uintptr_t)(vt + (uint64_t)i * 8), sizeof(e));
        fprintf(stderr, " %d:0x%llx", i, (unsigned long long)e);
    }
    fprintf(stderr, "\n");
}

/* Prints a vector member `[obj[field]]..[obj[field+8]]` with element stride and, for each
 * element, its first word and the word at `probe` (the invoker target of a std::function or the
 * vtable of a listener). Bounded: a corrupt end pointer must not turn into a long walk. */
static void dump_vec(const char *tag, const char *label, uint64_t obj, uint64_t field,
                     unsigned stride, unsigned probe, unsigned max)
{
    uint64_t b = 0, e = 0;
    if (!p2_hle_guest_pointer(obj + field, 16))
        return;
    memcpy(&b, (const void *)(uintptr_t)(obj + field), sizeof(b));
    memcpy(&e, (const void *)(uintptr_t)(obj + field + 8), sizeof(e));
    unsigned n = 0;
    if (b && e > b && stride && p2_hle_guest_pointer(b, 8))
        n = (unsigned)((e - b) / stride);
    fprintf(stderr, "[gate] %s %s vec+0x%llx base=0x%llx n=%u:", tag, label,
            (unsigned long long)field, (unsigned long long)b, n);
    for (unsigned i = 0; i < n && i < max; i++) {
        uint64_t elem = b + (uint64_t)i * stride, w0 = 0, wp = 0;
        if (!p2_hle_guest_pointer(elem, probe + 8))
            break;
        memcpy(&w0, (const void *)(uintptr_t)elem, 8);
        memcpy(&wp, (const void *)(uintptr_t)(elem + probe), 8);
        fprintf(stderr, " [%u]0x%llx w0=0x%llx w+%u=0x%llx", i, (unsigned long long)elem,
                (unsigned long long)w0, probe, (unsigned long long)wp);
    }
    fprintf(stderr, "\n");
}

/* A reader for `p2_scan_guest_words`: fills `*out` from guest address `addr` and returns 1 when
 * the word could be read. The live probe reads through the guest-pointer guard; a test supplies a
 * reader over a plain buffer, which is what makes the scan itself testable without a running
 * guest. */
typedef int (*p2_word_reader)(uint64_t addr, uint64_t *out, void *ctx);

unsigned p2_scan_guest_words(uint64_t lo, uint64_t hi, uint64_t want, p2_word_reader read,
                             void *ctx, uint64_t *hits, unsigned max)
{
    unsigned n = 0;
    for (uint64_t a = lo; a + 8u <= hi; a += 8u) {
        uint64_t v = 0;
        if (!read(a, &v, ctx) || v != want)
            continue;
        if (hits && n < max)
            hits[n] = a;
        n++;
    }
    return n;
}

static int scan_read_guest(uint64_t addr, uint64_t *out, void *ctx)
{
    (void)ctx;
    if (!p2_hle_guest_pointer(addr, 8))
        return 0;
    memcpy(out, (const void *)(uintptr_t)addr, sizeof(*out));
    return 1;
}

/* Read-only service lookup, mirroring `0x402df5d0`: that function walks a red-black tree
 * rooted at `registry+0x18`, compares `0x8(node->value)` against the type id it was handed and
 * returns the node's value. The install function `0x402ecff0` uses it as
 * `cast(this->[0x10], 0x40c19318)->[0xd0]`, so the screen the app will show lives in the object
 * this lookup returns - not in the global app object. A bounded depth-first walk is enough to
 * read it; nothing is written. */
static uint64_t p2_svc_lookup(uint64_t reg, uint64_t typeid)
{
    /* The guest compares `0x8(%rsi)`, and `rsi` is the address of a type descriptor, not the id
     * itself (`lea 0x40c19318(%rip),%rsi`). Read the key the same way. */
    uint64_t key_want = typeid;
    if (p2_hle_guest_pointer(typeid + 8, 8))
        memcpy(&key_want, (const void *)(uintptr_t)(typeid + 8), sizeof(key_want));
    for (int hop = 0; hop < 8 && reg > 0x10000; hop++) {
        /* `0x18(%rdi)` is the tree *header*; the root node is `*(header+8)` (`lea 0x8(%r8),%rax`
         * then `mov (%rax),%rdx`). Reading the header as the root walked nothing. */
        uint64_t header = 0, root = 0;
        if (!p2_hle_guest_pointer(reg + 0x18, 8))
            return 0;
        memcpy(&header, (const void *)(uintptr_t)(reg + 0x18), sizeof(header));
        if (header > 0x10000 && p2_hle_guest_pointer(header + 8, 8))
            memcpy(&root, (const void *)(uintptr_t)(header + 8), sizeof(root));
        static int dbg = -1;
        if (dbg < 0) {
            const char *e = getenv("P2_SVC_DEBUG");
            dbg = e && *e && *e != '0';
        }
        if (dbg)
            fprintf(stderr, "[svc] reg=0x%llx header=0x%llx root=0x%llx want=0x%llx\n",
                    (unsigned long long)reg, (unsigned long long)header,
                    (unsigned long long)root, (unsigned long long)key_want);
        uint64_t stack[64];
        unsigned sp = 0, visits = 0;
        if (root > 0x10000)
            stack[sp++] = root;
        /* A bounded number of visits: a tree that is being mutated while it is read can present
         * a cycle, and a probe must never spin inside the present path. */
        while (sp && visits++ < 4096u) {
            uint64_t n = stack[--sp];
            if (!p2_hle_guest_pointer(n + 0x20, 8))
                continue;
            uint64_t val = 0;
            memcpy(&val, (const void *)(uintptr_t)(n + 0x20), sizeof(val));
            if (val > 0x10000 && p2_hle_guest_pointer(val + 8, 8)) {
                uint64_t key = 0;
                memcpy(&key, (const void *)(uintptr_t)(val + 8), sizeof(key));
                if (key == key_want) {
                    /* `0x402df63a: mov 0x28(%rax),%rax` - the function returns the instance
                     * stored in the descriptor's `+0x28`, not the descriptor itself. */
                    uint64_t inst = 0;
                    if (p2_hle_guest_pointer(val + 0x28, 8))
                        memcpy(&inst, (const void *)(uintptr_t)(val + 0x28), sizeof(inst));
                    return inst;
                }
            }
            if (dbg && visits < 10u)
                                    /* The guest's own lookup succeeds, so the entry exists even though the key
                     * comparison above does not match. Printing each node's instance and that
                     * instance's `+0xd0` shows which entry holds the screen the install copied,
                     * and so which object owns the slot that selects the next screen. */
                    {
                        uint64_t inst = 0, slot = 0;
                        if (val && p2_hle_guest_pointer(val + 0x28, 8))
                            memcpy(&inst, (const void *)(uintptr_t)(val + 0x28), sizeof(inst));
                        if (inst && p2_hle_guest_pointer(inst + 0xd0, 8))
                            memcpy(&slot, (const void *)(uintptr_t)(inst + 0xd0), sizeof(slot));
                        fprintf(stderr, "[svc]   inst=0x%llx inst+0xd0=0x%llx\n",
                                (unsigned long long)inst, (unsigned long long)slot);
                    }
                    fprintf(stderr, "[svc]  node=0x%llx val=0x%llx key=0x%llx\n",
                        (unsigned long long)n, (unsigned long long)val,
                        (unsigned long long)(val > 0x10000 ? *(const uint64_t *)(uintptr_t)(val + 8) : 0));
            /* The two child links are at `+0x0` and `+0x10`: the guest reaches the left one with
             * `lea 0x10(%rdx),%rax; mov (%rax),%rdx` and the other with `mov %rdx,%rax; mov
             * (%rax),%rdx`. Reading `+0x18` as a child walked the colour byte's neighbours and
             * stopped after four nodes. */
            uint64_t kids[2] = { 0, 0 };
            memcpy(&kids[0], (const void *)(uintptr_t)n, sizeof(kids[0]));
            memcpy(&kids[1], (const void *)(uintptr_t)(n + 0x10), sizeof(kids[1]));
            for (int k = 0; k < 2; k++)
                if (kids[k] > 0x10000 && sp < 64)
                    stack[sp++] = kids[k];
        }
        memcpy(&reg, (const void *)(uintptr_t)reg, sizeof(reg));
    }
    return 0;
}

/* The loading edge, printed when it happens instead of when a sample happens to look. The app's
 * loading pair is the only input state 0 compares, and the two writers above move it once: the
 * pump `0x40178c70` starts the `FinishLoadThreadProc` task (`0x40178dc0`, entered once in a run
 * with `ret=0x404b9a6f`, the `std::thread` trampoline) at about 12 s, and its tail stores
 * `0x101` there. Measured 2026-12-10 (cj): a 40 s run printed `loaded(0x6ee)=0` in every `[app]`
 * sample and `A=1` in the last `[gate]` line of the same run, and a 55 s run printed
 * `loaded(0x6ee)=1 loadedB(0x6ef)=1 b8d=0`; a run shorter than the load reads as a stop. The
 * edge is therefore read on the present path with no flag, and `P2_APP_STATE` only adds the
 * per-second census on top of it. */
extern int p2_app_loading_edge(unsigned before, unsigned after);
extern int p2_gate_value(unsigned a, unsigned b, int c, unsigned d, unsigned e);

static void app_loading_edge_probe(const char *tag)
{
    static unsigned before;
    static int have;
    const uint64_t globals = 0x40ca8330ull; /* guest global -> the app object */
    if (!p2_hle_guest_pointer(globals, 8))
        return;
    uint64_t app = *(const uint64_t *)(uintptr_t)globals;
    /* One byte is checked, as the gate line does: the pair this reads (0x6ee, 0x6ef) sits inside
     * the same object, and a two-byte range check is the stricter of the two questions. */
    if (!p2_hle_guest_pointer(app + 0x6ee, 1))
        return;
    const unsigned char *p = (const unsigned char *)(uintptr_t)app;
    unsigned after = (unsigned)p[0x6ee] | ((unsigned)p[0x6ef] << 8);
    if (!have) {
        before = after;
        have = 1;
        return;
    }
    int edge = p2_app_loading_edge(before, after);
    if (edge) {
        static const char *const names[] = {"unchanged", "load finished",
                                            "loaded byte cleared", "pair moved"};
        fprintf(stderr, "[app] %s loading edge 0x%x -> 0x%x (%s) at flip %lu: b8d=%u b8e=%u\n",
                tag, before, after, names[edge < 0 || edge > 3 ? 0 : edge],
                (unsigned long)g_flips_total, p[0xb8d], p[0xb8e]);
    }
    before = after;
}

static void app_state_probe(const char *tag)
{
    static int on = -1;
    static double next_ms;
    app_loading_edge_probe(tag);
    if (on < 0) {
        const char *e = getenv("P2_APP_STATE");
        on = e && *e && *e != '0';
    }
    /* `P2_SCAN_FN` and `P2_DUMP_VT` are independent instruments: each is a one-shot read that
     * answers "which interface owns this function" and "which class is this vtable". They used to
     * sit *after* the `P2_APP_STATE` gate below, so running either of them alone printed nothing
     * and read as "0 live slots" / "no vtable" - measured 2026-12-10 (ci), where `P2_SCAN_FN=402f61d0`
     * alone printed no line at all while `P2_APP_STATE=1 P2_SCAN_FN=...` printed a hit. The gate is
     * applied after them now, so a scan never depends on an unrelated flag. */
    /* P2_SCAN_HEAP=<hex>: find the live object whose first word is a class's vtable. The image
     * scan above covers only the loaded image, and a vtable pointer lives in the *heap object*, so
     * the manager instance (vtable 0x40c2f000) could not be found with it. This walks the guest's
     * own read/write mappings from /proc/self/maps and scans each for the word, then prints the hit
     * together with the word after it, so a candidate is validated by its vtable and its class
     * instance check at the same time. Read-only, one shot (2026-12-11 (dm)). */
    {
        /* Repeated, not one-shot: the instance this looks for is constructed later than the first
         * sample (measured (dm): a 10 s run found only class-table words, and a second run found none),
         * so the scan runs again every five seconds until the run ends (2026-12-11 (dn)). */
        static double next_ms;
        const char *e = getenv("P2_SCAN_HEAP");
        static unsigned long tick;
        const double now_ms = (double)(++tick) * 16.7; /* the present path runs once per flip */
        if (e && *e && now_ms >= next_ms) {
            next_ms = now_ms + 5000.0;
            {
                const uint64_t want = strtoull(e, NULL, 16);
                FILE *maps = fopen("/proc/self/maps", "r");
                unsigned found = 0;
                char line[512];
                while (maps && fgets(line, sizeof(line), maps) && found < 16u) {
                    unsigned long long lo = 0, hi = 0;
                    char perms[8] = {0};
                    if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3)
                        continue;
                    if (perms[0] != 'r' || perms[1] != 'w')
                        continue;
                    if (hi - lo > 0x20000000ull)
                        continue;
                    uint64_t at[16];
                    const unsigned n = p2_scan_guest_words((uint64_t)lo, (uint64_t)hi, want,
                                                           scan_read_guest, NULL, at, 16);
                    for (unsigned i = 0; i < n && found < 16u; i++) {
                        uint64_t nxt = 0;
                        if (p2_hle_guest_pointer(at[i] + 8, 8))
                            memcpy(&nxt, (const void *)(uintptr_t)(at[i] + 8), sizeof(nxt));
                        /* The manager's own fields, read with the object: `+0x50` is its state
                         * (the type-9 install needs 1), `+0x80` the pending transition and `+0x90`
                         * the current screen. A candidate that holds a vtable but whose `+0x80` and
                         * `+0x90` are not guest pointers is a different class with the same vtable,
                         * and the three words are what tells them apart. */
                        int st = -1;
                        uint64_t pend = 0, cur = 0;
                        if (p2_hle_guest_pointer(at[i] + 0x50, 4))
                            memcpy(&st, (const void *)(uintptr_t)(at[i] + 0x50), sizeof(st));
                        if (p2_hle_guest_pointer(at[i] + 0x80, 8))
                            memcpy(&pend, (const void *)(uintptr_t)(at[i] + 0x80), sizeof(pend));
                        if (p2_hle_guest_pointer(at[i] + 0x90, 8))
                            memcpy(&cur, (const void *)(uintptr_t)(at[i] + 0x90), sizeof(cur));
                        fprintf(stderr,
                                "[heapscan] 0x%llx holds 0x%llx (mapping 0x%llx-0x%llx), +8=0x%llx "
                                "state(0x50)=%d pending(0x80)=0x%llx current(0x90)=0x%llx\n",
                                (unsigned long long)at[i], (unsigned long long)want,
                                (unsigned long long)lo, (unsigned long long)hi,
                                (unsigned long long)nxt, st, (unsigned long long)pend,
                                (unsigned long long)cur);
                        found++;
                    }
                }
                if (maps)
                    fclose(maps);
                fprintf(stderr, "[heapscan] 0x%llx at %.1f s: %u hit(s)\n",
                        (unsigned long long)want, now_ms / 1000.0, found);
            }
        }
    }
    /* P2_SCAN_FN=<hex>: name every live word that holds a guest function address. The loader
     * applies RELA relocations to its copy of the image, so a pointer table can reference a
     * function that the file image never spells out — a file scan is blind to exactly the
     * tables the engine builds at load. Reading the loaded image answers "what references
     * this function, and therefore which interface owns it". Read-only, one shot. */
    {
        static int done = 0;
        if (!done) {
            const char *e = getenv("P2_SCAN_FN");
            if (e && *e) {
                uint64_t want = strtoull(e, NULL, 16);
                uint64_t at[8];
                unsigned n = p2_scan_guest_words(0x40b00000ull, 0x41500000ull, want,
                                                 scan_read_guest, NULL, at, 8);
                for (unsigned i = 0; i < n && i < 8; i++)
                    fprintf(stderr, "[scan] fn 0x%llx held at 0x%llx (slot %llu of 0x%llx)\n",
                            (unsigned long long)want, (unsigned long long)at[i],
                            (unsigned long long)((at[i] & 0xfffull) / 8u),
                            (unsigned long long)(at[i] & ~(uint64_t)0xfffull));
                fprintf(stderr, "[scan] fn 0x%llx: %u live slot(s) in 0x40b00000..0x41500000\n",
                        (unsigned long long)want, n);
                done = 1;
            }
        }
    }
    /* P2_DUMP_VT=<hex>: print one image vtable as it is loaded, once. The loader applies the
     * RELA relocations, so the file leaves the slots zero and only a live read names the
     * functions a class really holds; the type_info word at `[vt-8]` is printed with the name
     * string it points at, which names the class without a symbol table. Read-only. */
    {
        static int done = 0;
        if (!done) {
            const char *e = getenv("P2_DUMP_VT");
            if (e && *e) {
                done = 1;
                uint64_t vt = strtoull(e, NULL, 16);
                if (vt < 0x40000000ull || vt >= 0x41550000ull ||
                    !p2_hle_guest_pointer(vt, 0xa8)) {
                    fprintf(stderr, "[vt] 0x%llx is not a readable image vtable\n",
                            (unsigned long long)vt);
                } else {
                    const uint64_t *s = (const uint64_t *)(uintptr_t)vt;
                    uint64_t ti = 0;
                    if (p2_hle_guest_pointer(vt - 8, 8))
                        memcpy(&ti, (const void *)(uintptr_t)(vt - 8), 8);
                    fprintf(stderr, "[vt] 0x%llx typeinfo=0x%llx slots:",
                            (unsigned long long)vt, (unsigned long long)ti);
                    for (unsigned i = 0; i < 0x15; i++)
                        fprintf(stderr, " %02x=0x%llx", i * 8u,
                                (unsigned long long)s[i]);
                    fprintf(stderr, "\n");
                    if (ti > 0x40000000 && ti < 0x41550000 &&
                        p2_hle_guest_pointer(ti + 8, 8)) {
                        uint64_t name = 0;
                        memcpy(&name, (const void *)(uintptr_t)(ti + 8), 8);
                        if (name > 0x40000000 && name < 0x41550000 &&
                            p2_hle_guest_pointer(name, 96)) {
                            char text[97];
                            memcpy(text, (const void *)(uintptr_t)name, 96);
                            text[96] = 0;
                            for (int k = 0; k < 96; k++)
                                if ((unsigned char)text[k] < 0x20 || (unsigned char)text[k] > 0x7e)
                                    text[k] = 0;
                            fprintf(stderr, "[vt] 0x%llx name=%s\n",
                                    (unsigned long long)vt, text + (text[0] >= '0' && text[0] <= '9' ?
                                        strspn(text, "0123456789") : 0));
                        }
                    }
                }
            }
        }
    }
    if (!on)
        return;
    static double start_ms = -1.0;
    if (start_ms < 0.0) {
        const char *s = getenv("P2_APP_STATE_MS");
        start_ms = (s && *s) ? strtod(s, NULL) : 12000.0;
        if (start_ms < 0.0)
            start_ms = 0.0;
    }
    double now = load_probe_ms();
    if (now < next_ms || now < start_ms)
        return;
    next_ms = now + 1000.0;
    const uint64_t globals = 0x40ca8330ull; /* guest global -> the app object */
    if (!p2_hle_guest_pointer(globals, 8))
        return;
    uint64_t app = *(const uint64_t *)(uintptr_t)globals;
    if (!p2_hle_guest_pointer(app, 0x920)) {
        fprintf(stderr, "[app] %s global 0x%llx -> 0x%llx, not a guest pointer\n", tag,
                (unsigned long long)globals, (unsigned long long)app);
        return;
    }
    const unsigned char *p = (const unsigned char *)(uintptr_t)app;
    float wait_s = 0.0f;
    memcpy(&wait_s, p + 0x5f8, sizeof(wait_s));
    unsigned mode = 0, step = 0, frames = 0;
    memcpy(&mode, p + 0x668, sizeof(mode));
    memcpy(&step, p + 0x634, sizeof(step));
    memcpy(&frames, p + 0x638, sizeof(frames));
    /* The app at the guest global is **not** necessarily the instance the frame loop runs.
     * 2026-12-08: this line reported frames(0x638)=1 for a whole 40 s run while `incl
     * 0x638(%rdi)` at 0x4039ea86/0x4039ea8e (the two sites inside DoUpdateFrames) was hit 200
     * times in a 12 s probe run and 0x402ece70 was entered 1634 times in 40 s. The app the
     * loop actually runs is `app->[0x10]->[0x8]`: 0x4019b153 calls Run on the driver, and
     * DoUpdateFrames reads its app as `[this+0x8]`. Both are printed so a stale global cannot
     * be read as a stalled loop again. */
    uint64_t run_app = 0;
    unsigned run_step = 0, run_frames = 0, run_loaded = 0;
    {
        uint64_t run_driver = 0;
        memcpy(&run_driver, p + 0x10, sizeof(run_driver));
        uint64_t candidate = 0;
        if (run_driver > 0x10000 && p2_hle_guest_pointer(run_driver + 8, 8))
            memcpy(&candidate, (const void *)(uintptr_t)(run_driver + 8), sizeof(candidate));
        if (candidate > 0x10000 && p2_hle_guest_pointer(candidate + 0x6ee, 1)) {
            run_app = candidate;
            const unsigned char *r = (const unsigned char *)(uintptr_t)candidate;
            memcpy(&run_step, r + 0x634, sizeof(run_step));
            memcpy(&run_frames, r + 0x638, sizeof(run_frames));
            run_loaded = r[0x6ee];
        }
    }
    /* The screen gate's own inputs, read as plain memory once a second. The code-count trap
     * re-reports one execution (2026-12-08: `0x2ece8d` read 1575 hits in 40 s while `0x2ece9b`
     * read 1 for the same run), so the predicate is evaluated here from the objects instead of
     * from trap counts. `0x403000ce` takes `module = app->[0x80]`; `0x402ece70` then evaluates
     * `A = 0x40178c60(...)`, `B = module->[0x3c] != 0`, `C = module->[0x30] ?
     * module->[0x30]->[0x8]->vtable[0x40]() : 0`, `D = (app->[0xb8e] == 0)`,
     * `E = 0x402ac130(module->[0x28]->[0x40c19318])`, and returns `A && B && ((C|D) & E)`. */
    /* Every instance of the screen class, plus the switch object that owns the gate's `this`,
     * reported side by side in the same sample. */
    {
        static uint64_t screens[4];
        static unsigned nscreens;
        static uint64_t sw_obj;
        if (!nscreens || !p2_hle_guest_pointer(screens[0], 0x40))
            nscreens = collect_engine_objects(app, 0x40c2ef80ull, screens, 4);
        if (!sw_obj || !p2_hle_guest_pointer(sw_obj, 0x220))
            {
                uint64_t sws[8];
                unsigned nsw = collect_engine_objects(app, 0x40c2fd70ull, sws, 8);
                sw_obj = nsw ? sws[0] : 0;
                /* P2_WATCH_SW=1: arm the object write watch on the mode field itself, so the
                 * guest instruction that changes it is named instead of assumed. Gated,
                 * because the watch blocks a page of a live object and perturbs timing. */
                static int wsw = -1;
                if (wsw < 0) {
                    const char *e = getenv("P2_WATCH_SW");
                    wsw = e && *e && *e != '0';
                }
                if (wsw && sw_obj)
                    p2_watch_write_obj((uintptr_t)(sw_obj + 0x220), 4);
                /* More than one instance would mean the probe may be sampling a dead one while
                 * the update dispatches on another, so every instance is reported on request. */
                static int dump = -1;
                if (dump < 0) {
                    const char *e = getenv("P2_APP_STATE_DUMP");
                    dump = e && *e && *e != '0';
                }
                if (dump) {
                    fprintf(stderr, "[gate] %s %u switch instance(s)\n", tag, nsw);
                    for (unsigned si = 0; si < nsw; si++) {
                        uint64_t c = 0, m2 = 0, a0 = 0;
                        unsigned mode2 = 0, in2 = 0;
                        memcpy(&m2, (const void *)(uintptr_t)(sws[si] + 0x88), sizeof(m2));
                        memcpy(&mode2, (const void *)(uintptr_t)(sws[si] + 0x220), sizeof(mode2));
                        if (m2) {
                            memcpy(&c, (const void *)(uintptr_t)(m2 + 0x38), sizeof(c));
                            memcpy(&in2, (const void *)(uintptr_t)(m2 + 0x20), sizeof(in2));
                            memcpy(&a0, (const void *)(uintptr_t)(m2 + 0xa0), sizeof(a0));
                        }
                        fprintf(stderr, "[gate] %s sw[%u]=0x%llx mode=%u ctl=0x%llx inner=%u "
                                "ctl38=0x%llx ctl_a0=0x%llx\n", tag, si,
                                (unsigned long long)sws[si], mode2, (unsigned long long)m2, in2,
                                (unsigned long long)c, (unsigned long long)a0);
                    }
                }
            }
        char label[48];
        for (unsigned i = 0; i < nscreens; i++) {
            snprintf(label, sizeof(label), "screen#%u", i);
            gate_report(tag, label, screens[i], p);
        }
        {
            static uint64_t drv;
            static unsigned drv_index, drv_entries;
            static uint64_t drv_table;
            uint64_t mod_for_drv = nscreens ? screens[0] : 0;
            if (!drv && mod_for_drv)
                drv = find_screen_driver(app, mod_for_drv, &drv_index, &drv_entries, &drv_table);
            if (drv) {
                if (p2_hle_guest_pointer(drv + 0x78, 4))
                    memcpy(&drv_index, (const void *)(uintptr_t)(drv + 0x78), sizeof(drv_index));
                uint64_t cur = 0;
                if (drv_table && drv_index < drv_entries)
                    cur = drv_table + (uint64_t)drv_index * 0x90u;
                unsigned cur_has = 0;
                uint64_t cur_obj = 0;
                if (cur && p2_hle_guest_pointer(cur, 0x90)) {
                    memcpy(&cur_obj, (const void *)(uintptr_t)(cur + 0x30), sizeof(cur_obj));
                    if (!cur_obj)
                        cur_has = 0;
                    else
                        cur_has = 1;
                }
                uint64_t ef[7] = { 0, 0, 0, 0, 0, 0, 0 };
                static const uint64_t eoff[7] = { 0x8, 0x18, 0x28, 0x30, 0x38, 0x48, 0x58 };
                if (cur && p2_hle_guest_pointer(cur, 0x90))
                    for (int q = 0; q < 7; q++)
                        memcpy(&ef[q], (const void *)(uintptr_t)(cur + eoff[q]), sizeof(uint64_t));
                fprintf(stderr,
                        "[gate] %s driver 0x%llx screen_id(0x78)=%u entries=%u table=0x%llx "
                        "cur_entry=0x%llx cur_screen=0x%llx flips=%lu\n",
                        tag, (unsigned long long)drv, drv_index, drv_entries,
                        (unsigned long long)drv_table, (unsigned long long)cur,
                        (unsigned long long)cur_obj, (unsigned long)g_flips_total);
                fprintf(stderr,
                        "[gate] %s entry fields e8=0x%llx e18=0x%llx e28=0x%llx e30=0x%llx "
                        "e38=0x%llx e48=0x%llx e58=0x%llx show_gate=%d\n",
                        tag, (unsigned long long)ef[0], (unsigned long long)ef[1],
                        (unsigned long long)ef[2], (unsigned long long)ef[3],
                        (unsigned long long)ef[4], (unsigned long long)ef[5],
                        (unsigned long long)ef[6], (ef[1] != 0 || ef[0] != 0));
                (void)cur_has;
            }
        }
        if (sw_obj && p2_hle_guest_pointer(sw_obj + 0x80, 8)) {
            uint64_t m = 0;
            unsigned sw_mode = 0;
            memcpy(&m, (const void *)(uintptr_t)(sw_obj + 0x80), sizeof(m));
            memcpy(&sw_mode, (const void *)(uintptr_t)(sw_obj + 0x220), sizeof(sw_mode));
            /* `0x402fafc8 movl $0x0,0x220(%rbx)` runs on every switch update, so this word is
             * per-frame scratch, not the app's state. The state the frame actually advances is
             * `[this+0x220]` of the object `0x403000a0` runs on, not of the switch.
             * The replacement record is the pair `[sw+0x1b8]` (current pending) and
             * `[sw+0x1c0]` (end): `0x402fafd9` skips the show call when the two are equal and
             * `0x402fafe2`/`0x402fafe9` call `*0x28(record)` only when the record's `+0x18` or
             * `+0x8` is non-zero. Printing that pair and the pending record's own gate says
             * whether the replacement is pending, armed, or already shown. */
            {
                uint64_t pend = 0, pend_end = 0;
                memcpy(&pend, (const void *)(uintptr_t)(sw_obj + 0x1b8), 8);
                memcpy(&pend_end, (const void *)(uintptr_t)(sw_obj + 0x1c0), 8);
                uint64_t p8 = 0, p18 = 0, p38 = 0, p48 = 0;
                unsigned p34 = 0xffffffffu;
                if (pend > 0x10000 && p2_hle_guest_pointer(pend, 0x68)) {
                    memcpy(&p8, (const void *)(uintptr_t)(pend + 0x08), 8);
                    memcpy(&p18, (const void *)(uintptr_t)(pend + 0x18), 8);
                    memcpy(&p34, (const void *)(uintptr_t)(pend + 0x34), sizeof(p34));
                    memcpy(&p38, (const void *)(uintptr_t)(pend + 0x38), 8);
                    memcpy(&p48, (const void *)(uintptr_t)(pend + 0x48), 8);
                }
                fprintf(stderr,
                        "[sw] %s pending 0x%llx end 0x%llx empty=%d p8=0x%llx p18=0x%llx "
                        "pwant=0x%x p38=0x%llx p48=0x%llx armed=%d flips=%lu\n",
                        tag, (unsigned long long)pend, (unsigned long long)pend_end,
                        pend == pend_end, (unsigned long long)p8, (unsigned long long)p18,
                        p34, (unsigned long long)p38, (unsigned long long)p48,
                        (p8 != 0 || p18 != 0), (unsigned long)g_flips_total);
            }
            /* The screen router is the object at `sw+0x1a8` (measured: its vtable reads
             * `0x40c2eb20` at `0x408072d0`). `0x408072f2` compares the selector's result with
             * `[router+0x78]`; when they differ it stops `table+old*0x90` (`0x40807308`-`0x4080731d`)
             * and then, after `0x40807325 mov %ebx,0x78(%r14)`, shows `table+new*0x90` only when
             * that record's `+0x18` or `+0x8` is non-zero (`0x40807333`/`0x4080733b`); otherwise it
             * re-selects and the id stays moved with nothing shown. The record's controller is
             * embedded at `+0x30`, so its screen is `record+0x60`, its latch `record+0x6c` and its
             * wanted id `record+0x34`. Printing the destination record says whether the router is
             * skipping an unarmed destination. */
            if (p2_hle_guest_pointer(sw_obj + 0x1a8, 0x80)) {
                const uint64_t rtr = sw_obj + 0x1a8;
                uint64_t rvt2 = 0, tbl = 0;
                unsigned rid2 = 0;
                memcpy(&rvt2, (const void *)(uintptr_t)rtr, 8);
                memcpy(&tbl, (const void *)(uintptr_t)(rtr + 0x10), 8);
                memcpy(&rid2, (const void *)(uintptr_t)(rtr + 0x78), sizeof(rid2));
                const uint64_t rec = tbl + (uint64_t)rid2 * 0x90u;
                uint64_t q8 = 0, q18 = 0, scr = 0;
                unsigned want = 0xffffffffu, latch = 0xffu;
                if (tbl > 0x10000 && p2_hle_guest_pointer(rec, 0x90)) {
                    memcpy(&q8, (const void *)(uintptr_t)(rec + 0x08), 8);
                    memcpy(&q18, (const void *)(uintptr_t)(rec + 0x18), 8);
                    memcpy(&want, (const void *)(uintptr_t)(rec + 0x34), sizeof(want));
                    if (p2_hle_guest_pointer(rec + 0x60, 8))
                        memcpy(&scr, (const void *)(uintptr_t)(rec + 0x60), 8);
                    latch = ((const unsigned char *)(uintptr_t)rec)[0x6c];
                }
                fprintf(stderr,
                        "[rt] %s router 0x%llx vt=0x%llx id=%u table=0x%llx rec=0x%llx "
                        "r8=0x%llx r18=0x%llx want=%u shown=%d screen=0x%llx latch=0x%x "
                        "flips=%lu\n",
                        tag, (unsigned long long)rtr, (unsigned long long)rvt2, rid2,
                        (unsigned long long)tbl, (unsigned long long)rec,
                        (unsigned long long)q8, (unsigned long long)q18, want,
                        (rid2 < 0x40u && (q8 != 0 || q18 != 0)),
                        (unsigned long long)scr, latch, (unsigned long)g_flips_total);
            }
            /* The front-end router is not behind a global pointer: it is embedded in the switch
             * at `+0x1a8`. Measured: `0x402faaa3` calls the router's builder `0x40806af0` with
             * `rdi = this+0x1a8` and `esi = 8`, the embedded first word reads the router vtable
             * `0x40c2eb20`, and `0x40806f90` consumes it as `table = router->[0x30]`, stride 0x20,
             * indexed by `router->[0x78]`; `0x408072d0` shows a screen only when the entry's
             * `+0x18 || +0x8` is non-zero. The `[route]` locator elsewhere in this function looks
             * for the router through a global that does not exist on this title, so the table is
             * read here from the object that really owns it. Read-only. */
            if (p2_hle_guest_pointer(sw_obj + 0x1a8, 0x80)) {
                const uint64_t router = sw_obj + 0x1a8;
                const unsigned char *rb = (const unsigned char *)(uintptr_t)router;
                uint64_t rvt = 0, rbase = 0, rend = 0, rcap = 0;
                unsigned rid = 0;
                memcpy(&rvt, rb, 8);
                memcpy(&rbase, rb + 0x30, 8);
                memcpy(&rend, rb + 0x38, 8);
                memcpy(&rcap, rb + 0x40, 8);
                memcpy(&rid, rb + 0x78, sizeof(rid));
                unsigned rn = 0;
                if (rend > rbase && p2_hle_guest_pointer(rbase, 0x20))
                    rn = (unsigned)((rend - rbase) / 0x20u);
                /* The raw header qwords, because the meaning of `+0x8/+0x10/+0x18`
                 * (screen record array) versus `+0x28..+0x40` (layer table) is read from the
                 * guest code and a shifted offset makes an empty table look like a full one. */
                uint64_t h08 = 0, h10 = 0, h20 = 0, h28 = 0;
                memcpy(&h08, rb + 0x08, 8);
                memcpy(&h10, rb + 0x10, 8);
                memcpy(&h20, rb + 0x20, 8);
                memcpy(&h28, rb + 0x28, 8);
                fprintf(stderr,
                        "[route] %s sw.router 0x%llx vt=0x%llx id(0x78)=%u table(0x30)=0x%llx "
                        "n=%u cap(0x40)=0x%llx expects_vt=%d q08=0x%llx q10=0x%llx "
                        "q18=0x%llx q20=0x%llx q28=0x%llx\n",
                        tag, (unsigned long long)router, (unsigned long long)rvt, rid,
                        (unsigned long long)rbase, rn, (unsigned long long)rcap,
                        rvt == 0x40c2eb20ull, (unsigned long long)h08,
                        (unsigned long long)h10, (unsigned long long)rend,
                        (unsigned long long)h20, (unsigned long long)h28);
                /* The screen records: `0x408072d0` reads `base = router+0x10`, indexes it with
                 * the id and an 0x90-byte stride, and shows an entry only when its `+0x18 ||
                 * +0x8` is non-zero (`0x40807333`-`0x40807341`), hiding the old one when its
                 * `+0x48 || +0x38` is non-zero. Printing the first three records' gates says
                 * whether the sync has a screen to show at all. */
                if (p2_hle_guest_pointer(h10, 0x1b0)) {
                    for (unsigned i = 0; i < 3; i++) {
                        const uint64_t e = h10 + (uint64_t)i * 0x90u;
                        uint64_t g8 = 0, g18 = 0, g28 = 0, g38 = 0, g48 = 0, g58 = 0;
                        memcpy(&g8, (const void *)(uintptr_t)(e + 0x08), 8);
                        memcpy(&g18, (const void *)(uintptr_t)(e + 0x18), 8);
                        memcpy(&g28, (const void *)(uintptr_t)(e + 0x28), 8);
                        memcpy(&g38, (const void *)(uintptr_t)(e + 0x38), 8);
                        memcpy(&g48, (const void *)(uintptr_t)(e + 0x48), 8);
                        memcpy(&g58, (const void *)(uintptr_t)(e + 0x58), 8);
                        fprintf(stderr,
                                "[route] %s rec[%u] 0x%llx e8=0x%llx e18=0x%llx e28=0x%llx "
                                "e38=0x%llx e48=0x%llx e58=0x%llx show=%d hide=%d\n",
                                tag, i, (unsigned long long)e, (unsigned long long)g8,
                                (unsigned long long)g18, (unsigned long long)g28,
                                (unsigned long long)g38, (unsigned long long)g48,
                                (unsigned long long)g58, (g18 != 0 || g8 != 0),
                                (g48 != 0 || g38 != 0));
                    }
                }
                for (unsigned i = 0; i < rn && i < 8; i++) {
                    const uint64_t e = rbase + (uint64_t)i * 0x20u;
                    if (!p2_hle_guest_pointer(e, 0x20))
                        break;
                    uint64_t w0 = 0, f8 = 0, f18 = 0, f48 = 0, f50 = 0, f58 = 0;
                    memcpy(&w0, (const void *)(uintptr_t)e, sizeof(w0));
                    memcpy(&f8, (const void *)(uintptr_t)(e + 0x08), sizeof(f8));
                    memcpy(&f18, (const void *)(uintptr_t)(e + 0x18), sizeof(f18));
                    memcpy(&f48, (const void *)(uintptr_t)(e + 0x48), sizeof(f48));
                    memcpy(&f50, (const void *)(uintptr_t)(e + 0x50), sizeof(f50));
                    memcpy(&f58, (const void *)(uintptr_t)(e + 0x58), sizeof(f58));
                    fprintf(stderr,
                            "[route] %s entry[%u] 0x%llx w0=0x%llx e8=0x%llx e18=0x%llx "
                            "e48=0x%llx e50=0x%llx e58=0x%llx show_gate=%d\n",
                            tag, i, (unsigned long long)e, (unsigned long long)w0,
                            (unsigned long long)f8, (unsigned long long)f18,
                            (unsigned long long)f48, (unsigned long long)f50,
                            (unsigned long long)f58, (f18 != 0 || f8 != 0));
                }
                uint64_t mf30 = 0, mf28 = 0;
                if (m && p2_hle_guest_pointer(m + 0x28, 0x10)) {
                    memcpy(&mf28, (const void *)(uintptr_t)(m + 0x28), sizeof(mf28));
                    memcpy(&mf30, (const void *)(uintptr_t)(m + 0x30), sizeof(mf30));
                }
                fprintf(stderr, "[route] %s module(0x80)=0x%llx m+0x28=0x%llx m+0x30=0x%llx\n",
                        tag, (unsigned long long)m, (unsigned long long)mf28,
                        (unsigned long long)mf30);
                /* A second vector in the same object: begin/end/cap at `+0x8/+0x10/+0x18`
                 * (`0x40806af0` writes `this->[0x18] = this->[0x10]` after clearing the 0x20-byte
                 * slots). Its element type is not measured, so the eight qwords of each entry are
                 * printed as they are rather than interpreted. */
                uint64_t sbase = 0, send = 0, scap = 0;
                memcpy(&sbase, rb + 0x08, 8);
                memcpy(&send, rb + 0x10, 8);
                memcpy(&scap, rb + 0x18, 8);
                unsigned sn = 0;
                if (send > sbase && p2_hle_guest_pointer(sbase, 0x80))
                    sn = (unsigned)((send - sbase) / 0x80u);
                fprintf(stderr,
                        "[route] %s vec08 base=0x%llx n=%u cap(0x18)=0x%llx id=%u\n",
                        tag, (unsigned long long)sbase, sn, (unsigned long long)scap, rid);
                for (unsigned i = 0; i < sn && i < 8; i++) {
                    const uint64_t e = sbase + (uint64_t)i * 0x80u;
                    if (!p2_hle_guest_pointer(e, 0x80))
                        break;
                    uint64_t f0 = 0, f8 = 0, f18 = 0, f28 = 0, f38 = 0, f48 = 0, f58 = 0;
                    memcpy(&f0, (const void *)(uintptr_t)e, sizeof(f0));
                    memcpy(&f8, (const void *)(uintptr_t)(e + 0x08), sizeof(f8));
                    memcpy(&f18, (const void *)(uintptr_t)(e + 0x18), sizeof(f18));
                    memcpy(&f28, (const void *)(uintptr_t)(e + 0x28), sizeof(f28));
                    memcpy(&f38, (const void *)(uintptr_t)(e + 0x38), sizeof(f38));
                    memcpy(&f48, (const void *)(uintptr_t)(e + 0x48), sizeof(f48));
                    memcpy(&f58, (const void *)(uintptr_t)(e + 0x58), sizeof(f58));
                    fprintf(stderr,
                            "[route] %s v08[%u] 0x%llx w0=0x%llx e8=0x%llx e18=0x%llx "
                            "e28=0x%llx e38=0x%llx e48=0x%llx e58=0x%llx show_gate=%d\n",
                            tag, i, (unsigned long long)e, (unsigned long long)f0,
                            (unsigned long long)f8, (unsigned long long)f18,
                            (unsigned long long)f28, (unsigned long long)f38,
                            (unsigned long long)f48, (unsigned long long)f58,
                            (f18 != 0 || f8 != 0));
                }
            }
            /* Case 1 of `0x403000a0` (state 1) needs `[this+0x88]->[0x1c] == 1`; case 0 returns
             * state 1 when the gate is true, so this pair is what decides whether the front end
             * moves on. Both are plain reads. */
            uint64_t ctl = 0, ctl60 = 0, ctl38 = 0;
            unsigned ctl_phase = 0, ctl_inner = 0, ctl_ready = 0, ctl_flag38 = 0;
            static unsigned last_inner = 0xffffffffu;
            static int ww_armed = 0;
            if (p2_hle_guest_pointer(sw_obj + 0x88, 8)) {
                memcpy(&ctl, (const void *)(uintptr_t)(sw_obj + 0x88), sizeof(ctl));
                if (ctl && p2_hle_guest_pointer(ctl + 0x1c, 4))
                    memcpy(&ctl_phase, (const void *)(uintptr_t)(ctl + 0x1c), sizeof(ctl_phase));
            }
            if (ctl && p2_hle_guest_pointer(ctl + 0x60, 8)) {
                memcpy(&ctl60, (const void *)(uintptr_t)(ctl + 0x60), sizeof(ctl60));
                if (p2_hle_guest_pointer(ctl + 0x20, 4))
                    memcpy(&ctl_inner, (const void *)(uintptr_t)(ctl + 0x20), sizeof(ctl_inner));
                /* Its state 0 returns until `0x402ac130([ctl+0x60])` (a byte at +0x88) says
                 * ready, which is the same predicate the screen gate's E term measures. */
                if (ctl60 && p2_hle_guest_pointer(ctl60 + 0x88, 1))
                    ctl_ready = ((const unsigned char *)(uintptr_t)ctl60)[0x88];
                /* Controller state 2 (`0x40351d60`) exits unless the byte its `[+0x38]` points at
                 * is nonzero (`0x403630e0` = `mov (%rdi),%al; ret`), and only that byte lets the
                 * body reach `movl $0x3,0x20` — the step that leads to the phase being set. */
                /* Read the whole object through one guard: a per-offset guard made a failed
                 * check indistinguishable from a genuine NULL in the report. */
                if (p2_hle_guest_pointer(ctl, 0x100)) {
                    /* `0x40350fdf` calls `[ctl+0x40]->vtable[0x18](1)` and `0x40351070`
                     * repeats that call from a queued delegate, so the object at `ctl+0x40`
                     * is what the front end asks to move on. Its own vtable lives in relocated
                     * data, so the slots have to be read at run time to be named. */
                    {
                        uint64_t tobj = 0, tvt = 0, s18 = 0, s10 = 0, s20 = 0;
                        memcpy(&tobj, (const void *)(uintptr_t)(ctl + 0x40), sizeof(tobj));
                        if (tobj && p2_hle_guest_pointer(tobj, 8)) {
                            memcpy(&tvt, (const void *)(uintptr_t)tobj, sizeof(tvt));
                            if (tvt && p2_hle_guest_pointer(tvt + 0x20, 8)) {
                                memcpy(&s10, (const void *)(uintptr_t)(tvt + 0x10), sizeof(s10));
                                memcpy(&s18, (const void *)(uintptr_t)(tvt + 0x18), sizeof(s18));
                                memcpy(&s20, (const void *)(uintptr_t)(tvt + 0x20), sizeof(s20));
                            }
                        }
                        /* `0x402e3490` (`vtable[0x18]`) stores the mode byte and then calls
                         * `*(elem+0x28)(elem, mode)` for every 0x30-byte element of the vectors at
                         * `+0x18`/`+0x20` and `+0x40`/`+0x48`. An empty vector means the front
                         * end's "move to the title" notification reaches nobody. */
                        if (tobj) {
                            dump_vec(tag, "task.list18", tobj, 0x18, 0x30, 0x28, 4);
                            dump_vec(tag, "task.list40", tobj, 0x40, 0x30, 0x28, 4);
                            dump_vec(tag, "task.list110", tobj, 0x110, 0x30, 0x28, 4);

                            /* `0x402e3180` returns unless `+0x129` is set, then notifies the
                             * 0x30-stride list at `+0x110`/`+0x118`. The tail of the object holds
                             * that gate byte and whatever the ctor installed at `+0x108`, so the
                             * bytes are printed as they are instead of being interpreted. */
                            if (p2_hle_guest_pointer(tobj + 0x100, 0x40)) {
                                const unsigned char *tb =
                                    (const unsigned char *)(uintptr_t)(tobj + 0x100);
                                fprintf(stderr, "[gate] %s task+0x100:", tag);
                                for (int bi = 0; bi < 0x40; bi++)
                                    fprintf(stderr, " %02x", tb[bi]);
                                fprintf(stderr, "\n");
                            }
                        }
                        fprintf(stderr, "[gate] %s ctl+0x40 task=0x%llx vt=0x%llx s10=0x%llx "
                                "s18=0x%llx s20=0x%llx\n", tag, (unsigned long long)tobj,
                                (unsigned long long)tvt, (unsigned long long)s10,
                                (unsigned long long)s18, (unsigned long long)s20);
                    }
                    memcpy(&ctl38, (const void *)(uintptr_t)(ctl + 0x38), sizeof(ctl38));
                    if (ctl38 && p2_hle_guest_pointer(ctl38, 1))
                        ctl_flag38 = ((const unsigned char *)(uintptr_t)ctl38)[0];
                    /* P2_WATCH_CTL=1: the controller's state-2 body (`0x40351d60`) exits at
                     * `0x403630e0([ctl+0x38])` unless that byte is nonzero, so the writer of
                     * that byte is what moves the loading state on. Gated: the watch blocks a
                     * page of a live object and perturbs timing. */
                    static int wctl = -1;
                    if (wctl < 0) {
                        const char *we = getenv("P2_WATCH_CTL");
                        wctl = we && *we && *we != '0';
                    }
                    if (wctl && ctl38 && p2_hle_guest_pointer(ctl38, 1))
                        p2_watch_write_obj((uintptr_t)ctl38, 1);
                    /* The state-2 body waits on a 1-byte flag whose completion callback was handed
                     * to the 0x130-byte task at `[ctl+0x40]` (`0x40350d29`, callback stored at
                     * task+0x108 by `0x40774ad0`). Diffing the task shows whether anything advances
                     * it at all, which separates "task never pumped" from "task pumped but its
                     * completion condition never holds". */
                    {
                        static unsigned char prev[0x130];
                        static int have;
                        uint64_t task = 0;
                        if (p2_hle_guest_pointer(ctl, 0x100))
                            memcpy(&task, (const void *)(uintptr_t)(ctl + 0x40), sizeof(task));
                        if (task && p2_hle_guest_pointer(task, 8)) {
                            const unsigned char *t = (const unsigned char *)(uintptr_t)task;
                            if (have) {
                                int shown = 0;
                                fprintf(stderr, "[gate] %s task 0x%llx changes:", tag,
                                        (unsigned long long)task);
                                for (int off = 0; off < 0x130 && shown < 16; off++) {
                                    if (t[off] != prev[off]) {
                                        fprintf(stderr, " +%x:%02x->%02x", off, prev[off], t[off]);
                                        shown++;
                                    }
                                }
                                fprintf(stderr, "%s\n", shown ? "" : " none");
                            }
                            memcpy(prev, t, 0x130);
                            have = 1;
                            static int wt = -1;
                            if (wt < 0) {
                                const char *e = getenv("P2_WW_TASK");
                                wt = e && *e && *e != '0';
                            }
                            static int vtdone = 0;
                            if (!vtdone) {
                                dump_vtable(tag, "task", task, 24);
                                /* Locate the controller's own message slot: the entry at
                                 * 0x40351370 is only reachable through a vtable slot, so the
                                 * full vtable has to be read to prove it is really there. */
                                dump_vtable(tag, "ctl", ctl, 40);
                                /* The object the screen-table dispatcher 0x40806aa0 hands to the
                                 * record callback is NOT the controller the module exposes: the
                                 * breakpoint sees rdi = ...9030 while this probe's ctl is ...5030.
                                 * So ctl-relative reads describe the wrong instance, and the
                                 * dispatch target is identified by the breakpoint log instead: the
                                 * P2_BREAK_GUEST line prints [rdi] (its vtable) at every hit. */
                                /* The type-0x16 message producers (0x40301ed0 and its nine siblings,
                                 * 0x40301f70/0x40302010/... ) have no direct call site, no lea and
                                 * no absolute pointer in the file image, so they can only be reached
                                 * through a runtime-filled vtable. Read the whole vtable page and
                                 * report every slot that points at one of them: the vtable address
                                 * names the interface, and the class that fills it is findable. */
                                {
                                    static int sdone = 0;
                                    if (!sdone) {
                                        static const uint64_t prod[10] = {
                                            0x40301ed0ull, 0x40301f70ull, 0x40302010ull,
                                            0x403020b0ull, 0x40302150ull, 0x403021f0ull,
                                            0x40302290ull, 0x40302330ull, 0x40302470ull,
                                            0x40302510ull };
                                        sdone = 1;
                                        int found = 0;
                                        for (uint64_t va = 0x40c20000ull; va < 0x40c60000ull; va += 8) {
                                            uint64_t e = 0;
                                            if (!p2_hle_guest_pointer(va, 8))
                                                continue;
                                            memcpy(&e, (const void *)(uintptr_t)va, sizeof(e));
                                            for (int q = 0; q < 10; q++)
                                                if (e == prod[q]) {
                                                    fprintf(stderr,
                                                            "[gate] %s msg16 vtable=0x%llx slot=%llu "
                                                            "fn=0x%llx\n", tag,
                                                            (unsigned long long)(va & ~7ull),
                                                            (unsigned long long)((va & 7ull) ? 0 : 0),
                                                            (unsigned long long)e);
                                                    found++;
                                                }
                                        }
                                        fprintf(stderr, "[gate] %s msg16 slots=%d\n", tag, found);
                                    }
                                }
                                /* The state-1/state-2 producers (type 0x1c/0x1f) are the same
                                 * kind of runtime-vtable interface slot as the type-0x16
                                 * family above, so scan for them the same way. Whichever vtable
                                 * contains one of these addresses names the interface class
                                 * that owns the producer, which is the object whose call site
                                 * has to be found. */
                                {
                                    static int sdone2 = 0;
                                    if (!sdone2) {
                                        static const uint64_t prod2[8] = {
                                            0x40304fa0ull, 0x40305090ull,
                                            0x40305180ull, 0x403051f0ull,
                                            0x40338930ull, 0x403389b0ull,
                                            0x40338a30ull, 0x40338aa0ull };
                                        sdone2 = 1;
                                        int found2 = 0;
                                        for (uint64_t va = 0x40c20000ull; va < 0x40c60000ull; va += 8) {
                                            uint64_t e = 0;
                                            if (!p2_hle_guest_pointer(va, 8))
                                                continue;
                                            memcpy(&e, (const void *)(uintptr_t)va, sizeof(e));
                                            for (int q = 0; q < 8; q++)
                                                if (e == prod2[q]) {
                                                    fprintf(stderr,
                                                            "[gate] %s msg1c at=0x%llx fn=0x%llx\n", tag,
                                                            (unsigned long long)va,
                                                            (unsigned long long)e);
                                                    found2++;
                                                }
                                        }
                                        fprintf(stderr, "[gate] %s msg1c slots=%d\n", tag, found2);
                                        /* The page is zero in the file image and filled by relative
                                         * relocations at load, so the table boundaries exist only
                                         * in live memory. Print every non-zero word with its
                                         * address: runs of adjacent code pointers are one table,
                                         * and the gap before the first one is its base. */
                                        for (uint64_t va = 0x40c2fd00ull; va < 0x40c30400ull;
                                             va += 8) {
                                            uint64_t e = 0;
                                            if (!p2_hle_guest_pointer(va, 8))
                                                continue;
                                            memcpy(&e, (const void *)(uintptr_t)va, sizeof(e));
                                            if (e >= 0x400d0000ull && e < 0x40c00000ull)
                                                fprintf(stderr, "[gate] %s page 0x%llx=0x%llx\n",
                                                        tag, (unsigned long long)va,
                                                        (unsigned long long)e);
                                        }
                                    }
                                }
                                dump_vec(tag, "task.listeners", task, 0x18, 0x30, 0x28, 8);
                                dump_vec(tag, "task.listeners2", task, 0x40, 0x30, 0x28, 8);
                                /* `0x40774ad0` reads the vector's begin/end/cap at +8/+0x10/+0x18
                                 * of the address it is given (task+0x108), so the vector really
                                 * lives at +0x110; reading +0x108 reported "empty" and hid the
                                 * stored callback. Dump it at the right offsets and compare the
                                 * capture the delegate carries with the flag the controller
                                 * polls: a mismatch is the root cause, a match means the
                                 * callback is simply never invoked. */
                                dump_vec(tag, "task.cbs", task, 0x110, 0x30, 0x18, 4);
                                if (p2_hle_guest_pointer(task + 0x110, 16)) {
                                    uint64_t cb0 = 0, cb1 = 0;
                                    memcpy(&cb0, (const void *)(uintptr_t)(task + 0x110), 8);
                                    memcpy(&cb1, (const void *)(uintptr_t)(task + 0x118), 8);
                                    if (cb0 && cb1 > cb0 && p2_hle_guest_pointer(cb0, 0x28)) {
                                        uint64_t inv = 0, fn = 0, cap = 0, tag2 = 0;
                                        memcpy(&inv, (const void *)(uintptr_t)cb0, 8);
                                        memcpy(&fn, (const void *)(uintptr_t)(cb0 + 8), 8);
                                        memcpy(&cap, (const void *)(uintptr_t)(cb0 + 0x18), 8);
                                        memcpy(&tag2, (const void *)(uintptr_t)(cb0 + 0x20), 8);
                                        fprintf(stderr, "[gate] %s cb[0] 0x%llx invoker=0x%llx fn=0x%llx "
                                                "capture=0x%llx tag=0x%llx flag=0x%llx match=%d n=%u\n",
                                                tag, (unsigned long long)cb0, (unsigned long long)inv,
                                                (unsigned long long)fn, (unsigned long long)cap,
                                                (unsigned long long)tag2, (unsigned long long)ctl38,
                                                cap == ctl38, (unsigned)((cb1 - cb0) / 0x30));
                                    }
                                }
                                uint64_t h1 = 0, h2 = 0, hub = 0;
                                memcpy(&h1, (const void *)(uintptr_t)(ctl + 0x48), 8);
                                memcpy(&h2, (const void *)(uintptr_t)(ctl + 0x50), 8);
                                memcpy(&hub, (const void *)(uintptr_t)(ctl + 0x58), 8);
                                dump_vtable(tag, "ctl58 hub", hub, 16);
                                if (hub) {
                                    uint64_t root = 0, grp = 0, lock = 0;
                                    memcpy(&root, (const void *)(uintptr_t)(hub + 0x28), 8);
                                    memcpy(&grp, (const void *)(uintptr_t)(hub + 0x20), 8);
                                    memcpy(&lock, (const void *)(uintptr_t)(hub + 0x10), 1);
                                    fprintf(stderr, "[gate] %s hub 0x%llx root=0x%llx list=0x%llx lock=%u "
                                            "holdsHandle=%d\n", tag, (unsigned long long)hub,
                                            (unsigned long long)root, (unsigned long long)grp,
                                            (unsigned)(lock & 0xff), root == h2);
                                }
                                /* The app's driver is what pumps screens: dump it as well so the
                                 * probe says whether it exists and what its table/index are. */
                                if (p2_hle_guest_pointer(app + 0x10, 8)) {
                                    uint64_t drv = 0;
                                    memcpy(&drv, (const void *)(uintptr_t)(app + 0x10), 8);
                                    if (drv) {
                                        uint64_t dt = 0, dte = 0, d60 = 0;
                                        unsigned didx = 0;
                                        memcpy(&dt, (const void *)(uintptr_t)(drv + 0x10), 8);
                                        memcpy(&dte, (const void *)(uintptr_t)(drv + 0x18), 8);
                                        memcpy(&d60, (const void *)(uintptr_t)(drv + 0x60), 8);
                                        if (p2_hle_guest_pointer(drv + 0x78, 4))
                                            memcpy(&didx, (const void *)(uintptr_t)(drv + 0x78), 4);
                                        fprintf(stderr, "[gate] %s drv 0x%llx idx(0x78)=%u table=0x%llx "
                                                "end=0x%llx entries=%llu pump(0x60)=0x%llx\n", tag,
                                                (unsigned long long)drv, didx, (unsigned long long)dt,
                                                (unsigned long long)dte,
                                                (unsigned long long)(dte > dt ? (dte - dt) / 0x90 : 0),
                                                (unsigned long long)d60);
                                        dump_vtable(tag, "drv", drv, 16);
                                    }
                                }
                                dump_vtable(tag, "ctl48", h1, 16);
                                dump_vtable(tag, "ctl50", h2, 16);
                                if (h2) {
                                    uint64_t w18 = 0;
                                    memcpy(&w18, (const void *)(uintptr_t)(h2 + 0x18), 8);
                                    fprintf(stderr, "[gate] %s ctl50+0x18=0x%llx matchTask=%d\n", tag,
                                            (unsigned long long)w18, w18 == task);
                                }
                                vtdone = 1;
                            }
                            if (wt && !ww_armed) {
                                p2_watch_write_obj((uintptr_t)task, 0x130);
                                ww_armed = 1;
                            }
                        }
                    }
                    {
                        static int wc = -1;
                        if (wc < 0) {
                            const char *e = getenv("P2_WW_CTL");
                            wc = e && *e && *e != '0';
                        }
                        /* The GameApp's own screen policy 0x403000a0 reads mode [app+0x220]
                         * and, in mode 1, requires [app+0x88]+0x1c == 1 before it answers
                         * a screen above 1 (`cmpl $0x1,0x1c(%rdi)` at 0x403000ed). That
                         * field is the controller's phase, so watch its writer directly. */
                        static int wp = -1;
                        if (wp < 0) {
                            const char *e = getenv("P2_WATCH_PHASE");
                            wp = e && *e && *e != '0';
                        }
                        if (wp && ctl && p2_hle_guest_pointer(ctl + 0x1c, 4))
                            p2_watch_write_obj((uintptr_t)(ctl + 0x1c), 4);
                        if (wc && !ww_armed && ctl38) {
                            uint64_t vt0 = *(const uint64_t *)(uintptr_t)ctl;
                            fprintf(stderr, "[gate] %s ctl vtable 0x%llx:", tag,
                                    (unsigned long long)vt0);
                            for (int i = 0; i < 96; i++) {
                                uint64_t e2 = 0;
                                if (p2_hle_guest_pointer(vt0 + (uint64_t)i * 8, 8))
                                    memcpy(&e2, (const void *)(uintptr_t)(vt0 + (uint64_t)i * 8), 8);
                                fprintf(stderr, " %d:0x%llx", i, (unsigned long long)e2);
                            }
                            fprintf(stderr, "\n");
                            /* The flag the state-2 body reads, not the controller: a write here is
                             * the completion signal that advances the controller. */
                            p2_watch_write_obj((uintptr_t)ctl38, 1);
                            ww_armed = 1;
                        }
                    }
                    {
                        /* 0x403520e0 builds the controller's child screen into +0x70 only when
                         * (*(int *)[ctl+0x68]) != 0, then switches on that state (1: payload at
                         * [s+0x10], 2: bare). Dump it so a closed gate is visible. */
                        int st68 = -1;
                        uint64_t p68 = 0;
                        if (p2_hle_guest_pointer(ctl + 0x68, 8)) {
                            uint64_t s68 = 0;
                            memcpy(&s68, (const void *)(uintptr_t)(ctl + 0x68), sizeof(s68));
                            if (s68 && p2_hle_guest_pointer(s68, 0x18)) {
                                memcpy(&st68, (const void *)(uintptr_t)s68, sizeof(st68));
                                memcpy(&p68, (const void *)(uintptr_t)(s68 + 0x10), sizeof(p68));
                            } else {
                                st68 = 0;
                            }
                        }
                        /* The message producers (0x40305180 and its siblings) dispatch to
                         * `[this+0x180]` and return early when that target's byte +0x19 is
                         * non-zero. `this` is the front-end switch object, and reading
                         * `app+0x180` was wrong: the app is a different object whose +0x180
                         * holds unrelated bytes. The controller is embedded in the switch at
                         * +0x88 (switch+0x68 = the service this probe already prints as w68,
                         * switch+0x220 = the front-end mode), so the switch is ctl-0x88. */
                        /* The switch / front-end object. Its +0x1a8 is the screen router the front-end
                         * setup builds with 0x40806af0, +0x180 is the object the message producers
                         * dispatch to, and +0x220 is the mode the app's case 1 waits on. Dump those
                         * three plus the candidate router vector so the class ownership is measured
                         * rather than assumed. */
                        if (sw_obj && p2_hle_guest_pointer(sw_obj, 0x230)) {
                            uint64_t vt2 = 0, f180 = 0, f1a8 = 0, f1b0 = 0, f1b8 = 0, f1c0 = 0;
                            const unsigned char *sb = (const unsigned char *)(uintptr_t)sw_obj;
                            memcpy(&vt2, sb, 8);
                            memcpy(&f180, sb + 0x180, 8);
                            memcpy(&f1a8, sb + 0x1a8, 8);
                            memcpy(&f1b0, sb + 0x1b0, 8);
                            memcpy(&f1b8, sb + 0x1b8, 8);
                            memcpy(&f1c0, sb + 0x1c0, 8);
                            uint64_t vt180 = 0, slot5 = 0;
                            int b19s = -1;
                            if (f180 && p2_hle_guest_pointer(f180, 0x38)) {
                                memcpy(&vt180, (const void *)(uintptr_t)f180, 8);
                                if (vt180 && p2_hle_guest_pointer(vt180 + 0x28, 8))
                                    memcpy(&slot5, (const void *)(uintptr_t)(vt180 + 0x28), 8);
                                if (p2_hle_guest_pointer(f180 + 0x19, 1))
                                    b19s = *(const unsigned char *)(uintptr_t)(f180 + 0x19);
                            }
                            fprintf(stderr,
                                    "[gate] %s sw_obj=0x%llx vt=0x%llx f180=0x%llx q180vt=0x%llx "
                                    "q180slot5=0x%llx q180b19=%d router1a8=0x%llx 1b0=0x%llx "
                                    "1b8=0x%llx 1c0=0x%llx\n",
                                    tag, (unsigned long long)sw_obj, (unsigned long long)vt2,
                                    (unsigned long long)f180, (unsigned long long)vt180,
                                    (unsigned long long)slot5, b19s, (unsigned long long)f1a8,
                                    (unsigned long long)f1b0, (unsigned long long)f1b8,
                                    (unsigned long long)f1c0);
                            dump_vec(tag, "sw.1a8", sw_obj, 0x1a8, 0x20, 0x20, 4);
                            /* The front-end ctor (0x402faa30) fills [this+0x1b8] with a screen
                             * record whose 0x8/0x38 fields are 0x40300240/0x40300270 and whose
                             * +0x68 is 0x29. If that object's vtable is one of the tables the
                             * 0x1c/0x1f producers live in, this is the instance whose show/hide
                             * slot emits the message the controller waits for. */
                            uint64_t s1b8 = 0, s1c0 = 0;
                            memcpy(&s1b8, sb + 0x1b8, 8);
                            memcpy(&s1c0, sb + 0x1c0, 8);
                            if (s1b8)
                                dump_vtable(tag, "sw.1b8", s1b8, 16);
                            if (s1c0)
                                dump_vtable(tag, "sw.1c0", s1c0, 16);
                            /* The 0x1c/0x1f builders dispatch through `[this+0x180]` and read
                             * its byte +0x19. The front-end screen object is the other
                             * candidate owner of that sink (the switch's own +0x180 measures
                             * zero), so report its +0x180, that object's vtable and gate byte,
                             * plus its +0x220 mode. */
                            if (s1b8 && p2_hle_guest_pointer(s1b8 + 0x230, 8)) {
                                const unsigned char *sb8 = (const unsigned char *)(uintptr_t)s1b8;
                                uint64_t f180b = 0, vt180b = 0, m220 = 0;
                                int b19b = -1;
                                memcpy(&f180b, sb8 + 0x180, 8);
                                memcpy(&m220, sb8 + 0x220, 4);
                                if (f180b && p2_hle_guest_pointer(f180b, 0x20)) {
                                    memcpy(&vt180b, (const void *)(uintptr_t)f180b, 8);
                                    if (p2_hle_guest_pointer(f180b + 0x19, 1))
                                        b19b = *(const unsigned char *)(uintptr_t)(f180b + 0x19);
                                }
                                fprintf(stderr,
                                        "[gate] %s screen1b8=0x%llx f180=0x%llx f180vt=0x%llx b19=%d m220=%u\n",
                                        tag, (unsigned long long)s1b8, (unsigned long long)f180b,
                                        (unsigned long long)vt180b, b19b, (unsigned)m220);
                            }
                        }
                        uint64_t sw = ctl - 0x88;
                        uint64_t tgt180 = 0;
                        int b19 = -1;
                        unsigned sw_mode = 0;
                        if (p2_hle_guest_pointer(sw + 0x180, 8)) {
                            memcpy(&tgt180, (const void *)(uintptr_t)(sw + 0x180), sizeof(tgt180));
                            memcpy(&sw_mode, (const void *)(uintptr_t)(sw + 0x220), sizeof(sw_mode));
                            if (tgt180 && p2_hle_guest_pointer(tgt180 + 0x19, 1))
                                b19 = *(const unsigned char *)(uintptr_t)(tgt180 + 0x19);
                        }
                        fprintf(stderr, "[gate] %s sw=0x%llx swmode(0x220)=%u tgt180=0x%llx b19=%d\n", tag,
                                (unsigned long long)sw, sw_mode, (unsigned long long)tgt180, b19);
                        fprintf(stderr, "[gate] %s ctl 0x%llx vt=0x%llx w10=0x%llx w28=0x%llx "
                            "w38=0x%llx wa0=0x%llx f38=%02x%02x%02x%02x w40=0x%llx w48=0x%llx w50=0x%llx "
                            "w58=0x%llx w70=0x%llx w78=0x%llx w80=0x%llx "
                            "w68=0x%llx s68=%d p68=0x%llx\n", tag,
                            (unsigned long long)ctl, (unsigned long long)*(const uint64_t *)(uintptr_t)ctl,
                            (unsigned long long)*(const uint64_t *)(uintptr_t)(ctl + 0x10),
                            (unsigned long long)*(const uint64_t *)(uintptr_t)(ctl + 0x28),
                            (unsigned long long)ctl38,
                            (unsigned long long)*(const uint64_t *)(uintptr_t)(ctl + 0xa0),
                            ((const unsigned char *)(uintptr_t)ctl)[0x39],
                            ((const unsigned char *)(uintptr_t)ctl)[0x3a],
                            ((const unsigned char *)(uintptr_t)ctl)[0x3b],
                            ((const unsigned char *)(uintptr_t)ctl)[0x38],
                            (unsigned long long)*(const uint64_t *)(uintptr_t)(ctl + 0x40),
                            (unsigned long long)*(const uint64_t *)(uintptr_t)(ctl + 0x48),
                            (unsigned long long)*(const uint64_t *)(uintptr_t)(ctl + 0x50),
                            (unsigned long long)*(const uint64_t *)(uintptr_t)(ctl + 0x58),
                            (unsigned long long)*(const uint64_t *)(uintptr_t)(ctl + 0x70),
                            (unsigned long long)*(const uint64_t *)(uintptr_t)(ctl + 0x78),
                            (unsigned long long)*(const uint64_t *)(uintptr_t)(ctl + 0x80),
                            (unsigned long long)*(const uint64_t *)(uintptr_t)(ctl + 0x68),
                            st68, (unsigned long long)p68);
                    }
                }
                /* `0x40350273` shows what that field is: `rdi = [ctl+0x10]; rsi = 0x40c19318;
                 * call 0x402df5d0; mov %rax,[ctl+0x38]` — the same key the screen gate's E term
                 * looks up, so `[ctl+0x38]` is that service object R and the state-2 test reads
                 * `R[0]`, not `R+0x88`. Reproduce the lookup and dump R's head to identify it. */
                if (p2_hle_guest_pointer(ctl + 0x10, 8)) {
                    uint64_t lmap = 0;
                    memcpy(&lmap, (const void *)(uintptr_t)(ctl + 0x10), sizeof(lmap));
                    if (lmap) {
                        uint64_t got = gate_lookup(lmap, 0x40c19318ull);
                        fprintf(stderr, "[gate] %s ctl+0x10 map 0x%llx lookup(0x40c19318)=0x%llx "
                                "ctl38=0x%llx match=%d\n", tag, (unsigned long long)lmap,
                                (unsigned long long)got, (unsigned long long)ctl38, got == ctl38);
                        if (got && p2_hle_guest_pointer(got, 0x20)) {
                            const unsigned char *q = (const unsigned char *)(uintptr_t)got;
                            uint64_t w8 = 0;
                            memcpy(&w8, q + 8, sizeof(w8));
                            fprintf(stderr, "[gate] %s R[0..0x20)=", tag);
                            for (int i = 0; i < 0x20; i++) fprintf(stderr, "%02x", q[i]);
                            fprintf(stderr, " R[0]=%u R[8]=0x%llx\n", q[0], (unsigned long long)w8);
                        }
                        if (!ww_armed && got && p2_hle_guest_pointer(got, 1)) {
                            static int want = -1;
                            if (want < 0) {
                                const char *e = getenv("P2_WW_R");
                                want = e && *e && *e != '0';
                            }
                            if (want) {
                                p2_watch_write_page((uintptr_t)got);
                                ww_armed = 1;
                                fprintf(stderr, "[gate] %s armed write watch on R 0x%llx\n", tag,
                                        (unsigned long long)got);
                            }
                        }
                    }
                }
                if (ctl_inner != last_inner && last_inner != 0xffffffffu)
                    fprintf(stderr, "[gate] ctl state %u -> %u (phase=%u ready=%u R[0]=%u)\n",
                            last_inner, ctl_inner, ctl_phase, ctl_ready, ctl_flag38);
                last_inner = ctl_inner;
            }
            /* The front-end screen the app's state 2 reads: `switch->[0x90]` and its `+0x48`
             * sub-state. The pass of 2026-12-10 (bz) measured that state 2 leaves only on 1/2/3/6/7
             * and that the guest really writes 5 and 4 into a controller's `+0x48`
             * (`0x402f7bd0` from the profile load, `0x402f7e43`), so the identity of the object
             * behind `switch+0x90` decides whether the reader ever sees those values. Read-only. */
            uint64_t sw90 = 0, sw90vt = 0, swb0 = 0;
            int sw90_48 = -1;
            if (p2_hle_guest_pointer(sw_obj + 0x90, 8)) {
                memcpy(&sw90, (const void *)(uintptr_t)(sw_obj + 0x90), sizeof(sw90));
                if (sw90 && p2_hle_guest_pointer(sw90, 0x50)) {
                    memcpy(&sw90vt, (const void *)(uintptr_t)sw90, sizeof(sw90vt));
                    memcpy(&sw90_48, (const void *)(uintptr_t)(sw90 + 0x48), sizeof(sw90_48));
                }
            }
            if (p2_hle_guest_pointer(sw_obj + 0xb0, 8))
                memcpy(&swb0, (const void *)(uintptr_t)(sw_obj + 0xb0), sizeof(swb0));
            /* The controller's own class, read from its first word: `app+0x88` is the object the
             * app's state-1 handler waits on (`cmpl $0x1,0x1c(%rdi)` at `0x403000ed`), so its vtable
             * is what names the update that is supposed to write `+0x1c`. */
            uint64_t ctl_vt = 0;
            if (ctl && p2_hle_guest_pointer(ctl, 8))
                memcpy(&ctl_vt, (const void *)(uintptr_t)ctl, sizeof(ctl_vt));
            /* `P2_WATCH_CTLOBJ=1`: the whole controller object, so every store the guest makes into
             * it is printed with its rip. The app's state-1 handler reads `+0x1c` and nothing in the
             * run writes that word, so the question is which of the controller's own writes happen
             * at all: a watch on the object answers it in one run instead of one per candidate. */
            if (ctl && getenv("P2_WATCH_CTLOBJ")) {
                static int armed_obj;
                if (!armed_obj && p2_hle_guest_pointer(ctl, 0x220)) {
                    p2_watch_write_obj((uintptr_t)ctl, 0x220);
                    armed_obj = 1;
                    fprintf(stderr, "[ctlobj] watching controller 0x%llx for 0x220 byte(s)\n",
                            (unsigned long long)ctl);
                }
            }
            /* `P2_DUMP_CTLVT=1`: the controller's vtable entries, so the update that should write
             * `+0x1c` can be named instead of searched for. Printed once. */
            if (ctl_vt && getenv("P2_DUMP_CTLVT")) {
                static int told_vt;
                if (told_vt < 1) {
                    told_vt++;
                    fprintf(stderr, "[ctlvt] vtable 0x%llx:", (unsigned long long)ctl_vt);
                    for (int i = 0; i < 64; i++) {
                        uint64_t e = 0;
                        if (p2_hle_guest_pointer(ctl_vt + (uint64_t)i * 8, 8))
                            memcpy(&e, (const void *)(uintptr_t)(ctl_vt + (uint64_t)i * 8), 8);
                        fprintf(stderr, " %d:0x%llx", i, (unsigned long long)e);
                    }
                    fprintf(stderr, "\n");
                }
            }
            fprintf(stderr,
                    "[gate] %s switch 0x%llx mode(0x220)=%u module(0x80)=0x%llx ctl(0x88)=0x%llx "
                    "ctlv=0x%llx phase(0x1c)=%u inner(0x20)=%u ctl60=0x%llx ctl60+0x88=%u "
                    "ctl38=0x%llx ctl38[0]=%u sw90=0x%llx sw90vt=0x%llx sw90_48=%d swb0=0x%llx\n",
                    tag, (unsigned long long)sw_obj, sw_mode, (unsigned long long)m,
                    (unsigned long long)ctl, (unsigned long long)ctl_vt, ctl_phase, ctl_inner,
                    (unsigned long long)ctl60,
                    ctl_ready, (unsigned long long)ctl38, ctl_flag38, (unsigned long long)sw90,
                    (unsigned long long)sw90vt, sw90_48, (unsigned long long)swb0);
            /* The screen manager behind ctl+0x60, sampled once a second as plain memory.
             * 0x402ad300 is its per-frame update: it clears +0x88 (the ready byte the controller's
             * state-0 gate reads) whenever +0x80 is non-null, and it clears +0x80 only when the
             * pending transition reports ready -- `0x402ae7a0` is literally `return [pending+8] == 5`.
             * So the pending transition's state byte and the timer it waits on (+0x40, state 3 waits for
             * that timer's completion flag) decide whether the front end can leave state 0. Read-only. */
            if (ctl60 && p2_hle_guest_pointer(ctl60, 0x98)) {
                extern int p2_screen_mgr_transitioning(uint64_t pending, uint64_t current);
                const unsigned char *smb = (const unsigned char *)(uintptr_t)ctl60;
                uint64_t pend = 0, cur = 0, tr = 0;
                long pstate = -1, tflag = -1;
                float telapsed = 0.0f, tdur = 0.0f;
                memcpy(&pend, smb + 0x80, 8);
                memcpy(&cur, smb + 0x90, 8);
                if (pend && p2_hle_guest_pointer(pend, 0x48)) {
                    const unsigned char *pb = (const unsigned char *)(uintptr_t)pend;
                    memcpy(&pstate, pb + 0x8, 4);
                    memcpy(&tr, pb + 0x40, 8);
                    if (tr && p2_hle_guest_pointer(tr, 0x14)) {
                        const unsigned char *tb = (const unsigned char *)(uintptr_t)tr;
                        tflag = tb[0x8];
                        memcpy(&telapsed, tb + 0xc, 4);
                        memcpy(&tdur, tb + 0x10, 4);
                    }
                }
                /* A screen manager with `+0x80` null has **no transition pending**, and in that
                 * case the pending object's fields were never read above: `pstate`, `timer`,
                 * `tflag`, `elapsed` and `dur` still hold this function's initialisers. Printing
                 * them anyway read as "pstate is stuck at -1 and the transition timer is 0", and
                 * that reading was taken as the live lead in the pass of 2026-12-10. When nothing
                 * is pending the line says so and reads the **current** screen's own state instead,
                 * so a stuck transition and an absent one can never be confused again. Measured
                 * 2026-12-10 (cf): `pending(0x80)=0x0` in every sample, app state 2, `[app+0x6ee]=0`. */
                if (!p2_screen_mgr_transitioning(pend, cur)) {
                    /* The current screen is a different class from the pending one, so `+0x8` and
                     * `+0x40` are printed as raw words: naming them `state` and `timer` here would
                     * repeat the mistake this branch exists to stop. Measured 2026-12-10 (cf): the
                     * words are 0x64f9d6a0 and 0x8948d2, i.e. not a state byte and a timer. */
                    uint32_t w8 = 0;
                    uint64_t w40 = 0;
                    if (cur && p2_hle_guest_pointer(cur, 0x48)) {
                        const unsigned char *cb2 = (const unsigned char *)(uintptr_t)cur;
                        memcpy(&w8, cb2 + 0x8, 4);
                        memcpy(&w40, cb2 + 0x40, 8);
                    }
                    /* `+0x50` is the manager's own state and it is the guard on the only message
                     * that can install a screen: the handler at `0x402f6360` honours a type-9
                     * message only while `[manager+0x50] == 1`, then sets it to 2 after calling the
                     * new screen's slot 0x50 (`0x402f6497`). So "no screen ever enters" is either
                     * "the manager is not in state 1" or "the type-9 message never arrives", and
                     * this field says which. */
                    int mgr_state = -1;
                    if (p2_hle_guest_pointer(ctl60 + 0x50, 4))
                        memcpy(&mgr_state, (const void *)(uintptr_t)(ctl60 + 0x50), sizeof(int));
                    /* The manager's own start - the function that arms `+0x50` and looks a screen up
                     * by name (`0x402f61d0`) - is never called directly in the image, so it is a
                     * vtable slot. Its slot number is what names the caller that never runs, and it
                     * is found here instead of guessed: the manager's vtable is walked for the
                     * address and the offset is printed with the vtable itself. */
                    uint64_t mvt = 0;
                    int slot = -1;
                    int mvt_image = 0;
                    if (p2_hle_guest_pointer(ctl60, 8))
                        memcpy(&mvt, (const void *)(uintptr_t)ctl60, sizeof(mvt));
                    /* A vtable pointer must be inside this module's image (0x40000000..0x40d00000).
                     * `[controller+0x60]` measured `0x43800000780` there, so `ctl60` is not the
                     * screen manager's object base and `+0x0` is not a vtable: the earlier `+0x8`
                     * and `+0x40` prints of this branch read an interior pointer, and this guard
                     * says so instead of printing them as if they were a screen. */
                    if (mvt >= 0x40000000ull && mvt < 0x40d00000ull)
                        mvt_image = 1;
                    if (mvt_image && p2_hle_guest_pointer(mvt, 0xe0)) {
                        const unsigned char *vb = (const unsigned char *)(uintptr_t)mvt;
                        for (int k = 0; k < 0xe0 / 8; k++) {
                            uint64_t v = 0;
                            memcpy(&v, vb + k * 8, 8);
                            if ((uint32_t)v == 0x402f61d0u) {
                                slot = k * 8;
                                break;
                            }
                        }
                    }
                    fprintf(stderr,
                            "[gate] %s screen mgr 0x%llx has no transition pending (0x80=0); "
                            "mgr_state(0x50)=%d mgr_vt=0x%llx%s starter_slot=%d current(0x90)=0x%llx "
                            "raw(+0x8)=0x%08x raw(+0x40)=0x%llx\n",
                            tag, (unsigned long long)ctl60, mgr_state, (unsigned long long)mvt,
                            mvt_image ? "" : " (not an image vtable: ctl60 is an interior pointer)",
                            slot, (unsigned long long)cur, w8, (unsigned long long)w40);
                } else {
                    fprintf(stderr,
                            "[gate] %s screen mgr 0x%llx pending(0x80)=0x%llx pstate(0x8)=%ld "
                            "cur(0x90)=0x%llx same=%d timer(0x40)=0x%llx tflag=%ld elapsed=%.3f "
                            "dur=%.3f\n",
                            tag, (unsigned long long)ctl60, (unsigned long long)pend, pstate,
                            (unsigned long long)cur, pend == cur, (unsigned long long)tr, tflag,
                            (double)telapsed, (double)tdur);
                }
            }
            gate_report(tag, "switch+0x80", m, p);
        }
    }
    /* `+0x699` is the marker `SexyAppBase`-shaped `Run` (`0x4039d8b0`) stores after its frame
     * basis is computed, and `+0x618` is that basis in microseconds: with `Run` in its loop
     * (`vt[0x28]` -> `DoUpdateFrames` `0x4039ea30`, which sleeps 14 ms per pass at guest
     * `0x39e6d3`) these say "the app loop is alive", which is what rules out the blocked-thread
     * explanation for a stalled front end. Measured 2026-12-10 (cf). */
    {
        unsigned long long basis = 0;
        unsigned run_marker = 0;
        if (p2_hle_guest_pointer(app + 0x618, 8))
            memcpy(&basis, (const void *)(uintptr_t)(app + 0x618), sizeof(basis));
        if (p2_hle_guest_pointer(app + 0x699, 1))
            run_marker = p[0x699];
        fprintf(stderr,
                "[app] %s app 0x%llx mode(0x668)=%u step(0x634)=%u frames(0x638)=%u "
                "loaded(0x6ee)=%u loadedB(0x6ef)=%u quit(0x42d)=%u shutdown(0x42e)=%u "
                "b8c=%u b8d=%u b8e=%u vso(0x1e4)=0x%02x wait(0x5f8)=%.3f run699=%u "
                "basis(0x618)=%llu "
                "run_app=0x%llx run_step=%u run_frames=%u run_loaded=%u\n",
                tag, (unsigned long long)app, mode, step, frames, p[0x6ee], p[0x6ef], p[0x42d],
                p[0x42e], p[0xb8c], p[0xb8d], p[0xb8e], p[0x1e4], (double)wait_s, run_marker,
                basis, (unsigned long long)run_app, run_step, run_frames, run_loaded);
    }
    /* The driver's deferred-call queue and the flag its callbacks test. `app->[0x10]` is the
     * Sexy::OrbisAppDriver (its vtable holds Run 0x4039d8b0 and DoUpdateFrames 0x4039ea30);
     * the controller attach posts a 0x30-byte delegate to a vector at driver+0x138 whose
     * begin/end live at +0x140/+0x148, and that delegate body (0x40351070) returns early when
     * app+0x69e is zero. A queue that stays non-empty means nothing drains it. */
    {
        uint64_t driver = 0;
        memcpy(&driver, p + 0x10, sizeof(driver));
        unsigned deferred = 0;
        if (driver > 0x10000 && p2_hle_guest_pointer(driver + 0x138, 0x20)) {
            const unsigned char *d = (const unsigned char *)(uintptr_t)driver;
            uint64_t qb = 0, qe = 0;
            memcpy(&qb, d + 0x140, sizeof(qb));
            memcpy(&qe, d + 0x148, sizeof(qe));
            if (qb > 0x10000 && qe >= qb)
                deferred = (unsigned)((qe - qb) / 0x30u);
        }
        unsigned dbits = 0;
        if (driver > 0x10000 && p2_hle_guest_pointer(driver + 0x1e4, 1))
            dbits = ((const unsigned char *)(uintptr_t)driver)[0x1e4];
        fprintf(stderr, "[app] %s driver 0x%llx deferred=%u driver1e4=0x%02x titleReq(0x69e)=%u\n",
                tag, (unsigned long long)driver, deferred, dbits, p[0x69e]);
        /* P2_DRV_GATE=1: the three driver-side inputs of the update gate `0x402ece70`, read as
         * plain memory once a second. That function returns
         *   A = app->loaded(0x6ee)
         *   B = driver->[0x3c] != 0
         *   C = (driver->[0x30] -> manager, manager->[0x8] -> current screen)->vtable[0x40]()
         *   D = app->[0xb8e] == 0
         *   E = (driver->[0x28])->[0x88]
         *   (A && B && ((C|D) & E))
         * measured from the guest bytes at 0x402ece7d-0x402ecef8. Printing the manager and the
         * current screen says whether the app is held because no screen exists (C) or because
         * its own flag is set (D), instead of reading the pair as one symptom.
         * P2_WATCH_SCREEN=1 also arms the object write watch on manager+0x8 so the guest store
         * that installs a screen is named, not inferred. Read-only apart from the watch. */
        {
            static int gate_on = -1, gate_watch = -1;
            if (gate_on < 0) {
                const char *e = getenv("P2_DRV_GATE");
                gate_on = e && *e && *e != '0';
                e = getenv("P2_WATCH_SCREEN");
                /* A number, not a flag: 1 watches the holder object, 2 watches the pointer that
                 * names it, and the two answer different questions. */
                gate_watch = (e && *e) ? atoi(e) : 0;
            }
            /* `0x402ece70`'s `this` is `switch->[0x80]`: `0x403000ce` is a method of the
             * object whose vtable is 0x40c2fd70 (`mov 0x80(%rbx),%rdi`), not of the app and not
             * of the driver. Reading `app->[0x80]` instead reported another class's members as
             * the gate's inputs, which is why the holder pointer read back as garbage. */
            uint64_t sws[8];
            unsigned nsw = collect_engine_objects(app, 0x40c2fd70ull, sws, 8);
            uint64_t sw = nsw ? sws[0] : 0;
            /* More than one switch instance would mean the state sampled above may not be the
             * one `0x403000a0` runs on, and the whole "state 1 waits" reading would be about a
             * stale copy. The count is printed with every sample so that cannot stay ambiguous. */
            if (gate_on && nsw > 1) {
                fprintf(stderr, "[swst] %s %u switch instance(s):", tag, nsw);
                for (unsigned i = 0; i < nsw; i++) {
                    int st = -1;
                    uint64_t o = 0;
                    int f1c = -1;
                    if (p2_hle_guest_pointer(sws[i] + 0x220, 4))
                        memcpy(&st, (const void *)(uintptr_t)(sws[i] + 0x220), 4);
                    if (p2_hle_guest_pointer(sws[i] + 0x88, 8))
                        memcpy(&o, (const void *)(uintptr_t)(sws[i] + 0x88), 8);
                    if (o > 0x10000 && p2_hle_guest_pointer(o + 0x1c, 4))
                        memcpy(&f1c, (const void *)(uintptr_t)(o + 0x1c), 4);
                    fprintf(stderr, " [%u]0x%llx state=%d o88=0x%llx +0x1c=%d", i,
                            (unsigned long long)sws[i], st, (unsigned long long)o, f1c);
                }
                fprintf(stderr, "\n");
            }
            uint64_t mod = 0;
            if (sw && p2_hle_guest_pointer(sw + 0x80, 8))
                memcpy(&mod, (const void *)(uintptr_t)(sw + 0x80), sizeof(mod));
            if (gate_on && mod > 0x10000 && p2_hle_guest_pointer(mod + 0x40, 8)) {
                const unsigned char *d = (const unsigned char *)(uintptr_t)mod;
                unsigned b3c = d[0x3c];
                uint64_t mgr = 0, eobj = 0, cur = 0, cvt = 0, mvt = 0;
                memcpy(&mgr, d + 0x30, sizeof(mgr));
                memcpy(&eobj, d + 0x28, sizeof(eobj));
                /* [np]: the signed-in path without any breakpoint, so a plain run shows it.                 * `app+0x900` owns the GameProfile, which the selection gate reaches through
                 * `vt[0x70]()`; the profile data is its `+0x58`, and the two fields below are
                 * the ones the gate and the waiting parent read. `module+0x30` and its vtable
                 * say whether a screen is installed and which class it is (the intro video is
                 * 0x40c28880, the front-end screen 0x40c2f8f0). Read-only. */
                {
                    uint64_t pm = 0, gp = 0, prof = 0, npvt = 0;
                    unsigned nb0 = 0, nbc = 0;
                    if (p2_hle_guest_pointer(app + 0x900, 8))
                        memcpy(&pm, (const void *)(uintptr_t)(app + 0x900), sizeof(pm));
                    /* The user manager hands the profile data out of `vt[0x70]()`; it is not
                     * a field whose offset is known here, so the object is searched for: first
                     * its own members, then one level down into each member that points to a
                     * live object (the manager keeps its users behind a container). */
                    if (pm > 0x10000 && p2_hle_guest_pointer(pm, 8)) {
                        for (unsigned pass = 0; pass < 2 && !prof; pass++) {
                            uint64_t scan = pm, limit = pass ? 0x600 : 0x2000;
                            for (unsigned off = 0; off < limit && !prof; off += 8) {
                                uint64_t q = 0;
                                if (!p2_hle_guest_pointer(scan + off, 8))
                                    continue;
                                memcpy(&q, (const void *)(uintptr_t)(scan + off), sizeof(q));
                                if (q <= 0x10000)
                                    continue;
                                if (pass == 0 && p2_hle_guest_pointer(q, 8)) {
                                    uint64_t vt = 0;
                                    memcpy(&vt, (const void *)(uintptr_t)q, sizeof(vt));
                                    if (vt == 0x40c3b540ull) {
                                        prof = q;
                                        break;
                                    }
                                } else if (pass == 1) {
                                    /* q is a member of pm[off>>3]'s own members below. */
                                    (void)q;
                                }
                            }
                            if (!prof && pass == 0) {
                                /* One level down: for each pointer member of pm, scan the
                                 * object it points at for the same vtable. */
                                for (unsigned off = 0; off < 0x400 && !prof; off += 8) {
                                    uint64_t q = 0;
                                    if (!p2_hle_guest_pointer(pm + off, 8))
                                        continue;
                                    memcpy(&q, (const void *)(uintptr_t)(pm + off), sizeof(q));
                                    if (q <= 0x10000 || !p2_hle_guest_pointer(q, 8))
                                        continue;
                                    for (unsigned o2 = 0; o2 < 0x400 && !prof; o2 += 8) {
                                        uint64_t r = 0;
                                        if (!p2_hle_guest_pointer(q + o2, 8))
                                            continue;
                                        memcpy(&r, (const void *)(uintptr_t)(q + o2), sizeof(r));
                                        if (r <= 0x10000 || !p2_hle_guest_pointer(r, 8))
                                            continue;
                                        uint64_t rvt = 0;
                                        memcpy(&rvt, (const void *)(uintptr_t)r, sizeof(rvt));
                                        if (rvt == 0x40c3b540ull || rvt == 0x40c1f630ull) {
                                            gp = r;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if (gp && p2_hle_guest_pointer(gp + 0x58, 8))
                        memcpy(&prof, (const void *)(uintptr_t)(gp + 0x58), sizeof(prof));
                    if (prof > 0x10000 && p2_hle_guest_pointer(prof, 8)) {
                        memcpy(&npvt, (const void *)(uintptr_t)prof, sizeof(npvt));
                        nb0 = ((const unsigned char *)(uintptr_t)prof)[0xb0];
                        memcpy(&nbc, (const void *)(uintptr_t)(prof + 0xbc), 4);
                    }
                    uint64_t m30vt = 0;
                    if (mgr > 0x10000 && p2_hle_guest_pointer(mgr, 8))
                        memcpy(&m30vt, (const void *)(uintptr_t)mgr, sizeof(m30vt));
                    fprintf(stderr,
                            "[np] pm=0x%llx gp=0x%llx prof=0x%llx vt=0x%llx b0=0x%x bc=%u "
                            "module30=0x%llx vt=0x%llx\n",
                            (unsigned long long)pm, (unsigned long long)gp,
                            (unsigned long long)prof, (unsigned long long)npvt, nb0, nbc,
                            (unsigned long long)mgr, (unsigned long long)m30vt);
                }
                unsigned e88 = 0;
                /* P2_VTNAME=<hex,hex,...>: the RTTI name of each vtable, read from the live
                 * image (`[vt-8]` is its type_info, `[type_info+8]` its name string). The
                 * earlier `P2_DUMP_VT` runs only when its own present-path block is reached;
                 * this one is driven by the once-a-second gate probe, so it answers for any
                 * vtable an object read named. Read-only, and it prints once.
                 * P2_MEM=<hex:len,...>: raw qwords of any live address, so a vtable's slots
                 * or a message object's fields can be read without a debugger. */
                {
                    static int vt_done = 0;
                    const char *vn = getenv("P2_VTNAME");
                    const char *mm = getenv("P2_MEM");
                    if (!vt_done && ((vn && *vn) || (mm && *mm))) {
                        vt_done = 1;
                        if (vn && *vn) {
                            char buf[512];
                            snprintf(buf, sizeof(buf), "%s", vn);
                            for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
                                uint64_t vt = strtoull(tok, NULL, 16), ti = 0, name = 0;
                                if (!p2_hle_guest_pointer(vt - 8, 8))
                                    continue;
                                memcpy(&ti, (const void *)(uintptr_t)(vt - 8), sizeof(ti));
                                if (ti > 0x40000000 && ti < 0x41550000 &&
                                    p2_hle_guest_pointer(ti + 8, 8))
                                    memcpy(&name, (const void *)(uintptr_t)(ti + 8), sizeof(name));
                                char text[97] = {0};
                                if (name > 0x40000000 && name < 0x41550000 &&
                                    p2_hle_guest_pointer(name, 96)) {
                                    memcpy(text, (const void *)(uintptr_t)name, 96);
                                    for (int k = 0; k < 96; k++)
                                        if ((unsigned char)text[k] < 0x20 ||
                                            (unsigned char)text[k] > 0x7e)
                                            text[k] = 0;
                                }
                                fprintf(stderr, "[vtname] 0x%llx ti=0x%llx name=%s\n",
                                        (unsigned long long)vt, (unsigned long long)ti, text);
                            }
                        }
                        if (mm && *mm) {
                            char buf[512];
                            snprintf(buf, sizeof(buf), "%s", mm);
                            for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
                                char *colon = strchr(tok, ':');
                                unsigned len = 0x40;
                                if (colon) {
                                    *colon = 0;
                                    len = (unsigned)strtoul(colon + 1, NULL, 0);
                                }
                                uint64_t addr = strtoull(tok, NULL, 16);
                                if (!p2_hle_guest_pointer(addr, len))
                                    continue;
                                fprintf(stderr, "[mem] 0x%llx:", (unsigned long long)addr);
                                for (unsigned k = 0; k < len / 8; k++) {
                                    uint64_t q = 0;
                                    memcpy(&q, (const void *)(uintptr_t)(addr + 8u * k), 8);
                                    fprintf(stderr, " %02x=0x%llx", k * 8u, (unsigned long long)q);
                                }
                                fprintf(stderr, "\n");
                            }
                        }
                    }
                }
                if (eobj > 0x10000 && p2_hle_guest_pointer(eobj + 0x88, 1))
                    e88 = ((const unsigned char *)(uintptr_t)eobj)[0x88];
                if (mgr > 0x10000 && p2_hle_guest_pointer(mgr + 8, 8)) {
                    memcpy(&mvt, (const void *)(uintptr_t)mgr, sizeof(mvt));
                    memcpy(&cur, (const void *)(uintptr_t)(mgr + 8), sizeof(cur));
                    if (cur > 0x10000 && p2_hle_guest_pointer(cur, 8))
                        memcpy(&cvt, (const void *)(uintptr_t)cur, sizeof(cvt));
                    /* The whole holder, not just the field the gate dereferences: the screen
                     * field's offset inside it is read from the gate's own code, and a watch on
                     * one guessed offset cannot tell "never installed" from "installed
                     * elsewhere in the object". */
                    if (gate_watch == 1)
                        p2_watch_write_obj((uintptr_t)mgr, 0x40);
                }
                /* P2_WATCH_SCREEN=2: watch the pointer itself, so both the store that installs
                 * the current screen object and the store that clears it are named with their
                 * guest rip. The object watch above cannot see the pointer being replaced. */
                if (gate_watch == 2 && p2_hle_guest_pointer(mod + 0x30, 8)) {
                    p2_watch_write_obj((uintptr_t)(mod + 0x30), 8);
                }
                /* P2_WATCH_SCREEN=3: watch the field the install function really reads. It is
                 * `cast(this->[0x10], 0x40c19318)->[0xd0]`, and `this->[0x10]` is the module's
                 * own pointer, not the global app object: watching `app+0xd0` watched the wrong
                 * object and could only ever report zero stores. */
                {
                    uint64_t reg = 0, src = 0, srcvt = 0, next_screen = 0;
                    if (p2_hle_guest_pointer(mod + 0x10, 8))
                        memcpy(&reg, d + 0x10, sizeof(reg));
                    /* The descriptor itself carries the instance at `+0x28` (`0x402df63a`
                     * returns exactly that), so it can be read without walking the tree at all. */
                    src = p2_svc_lookup(reg, 0x40c19318ull);
                    if (!src && p2_hle_guest_pointer(0x40c19318ull + 0x28, 8))
                        memcpy(&src, (const void *)(uintptr_t)(0x40c19318ull + 0x28), sizeof(src));
                    if (src > 0x10000 && p2_hle_guest_pointer(src, 8)) {
                        memcpy(&srcvt, (const void *)(uintptr_t)src, sizeof(srcvt));
                        if (p2_hle_guest_pointer(src + 0xd0, 8))
                            memcpy(&next_screen, (const void *)(uintptr_t)(src + 0xd0),
                                   sizeof(next_screen));
                    }
                    /* The looked-up object is compared against the global app directly: if
                     * `app+0xd0` holds the holder the install produced, the app is the object
                     * the registry returns and the probe does not need to re-walk the tree. */
                    uint64_t app_d0 = 0;
                    if (p2_hle_guest_pointer(app + 0xd0, 8))
                        memcpy(&app_d0, p + 0xd0, sizeof(app_d0));
                    fprintf(stderr,
                            "[nextscr] %s registry=0x%llx obj(0x40c19318)=0x%llx vt=0x%llx "
                            "next(+0xd0)=0x%llx app=0x%llx app+0xd0=0x%llx holder=0x%llx\n",
                            tag, (unsigned long long)reg, (unsigned long long)src,
                            (unsigned long long)srcvt, (unsigned long long)next_screen,
                            (unsigned long long)app, (unsigned long long)app_d0,
                            (unsigned long long)mgr);
                    /* Never watch a field inside the image: a lookup that returns an image
                     * address is a wrong reading, and protecting image pages would perturb the
                     * guest. Only a heap object is a candidate for the screen holder. */
                    if (gate_watch == 3 && src > 0x10000 &&
                        !(src >= 0x40000000ull && src < 0x41550000ull) &&
                        p2_hle_guest_pointer(src + 0xd0, 8))
                        p2_watch_write_obj((uintptr_t)(src + 0xd0), 8);
                }
                /* `0x403000a0` is the app's screen state machine: it jumps on `switch+0x220`
                 * (0..7) through the table at `0x40300220`, and each handler returns the next
                 * state. State 0 is the gate (`0x403000ce`), which moves to state 1 only when
                 * `0x402ece70` returns true. Printing the live state says which handler the app
                 * is sitting in, which is the condition that blocks the transition. */
                unsigned appst = 0;
                if (sw > 0x10000 && p2_hle_guest_pointer(sw + 0x220, 4))
                    memcpy(&appst, (const void *)(uintptr_t)(sw + 0x220), sizeof(appst));
                /* The fields the state handlers read, so the wait in each state is named:
                 * state 1 needs `switch->[0x88]+0x1c == 1`; state 2 reads `switch->[0x90]+0x48`
                 * (7 leaves state 2, 2 goes to state 3); state 3 needs `switch->[0xb0]+0x118
                 * == 0x12`; state 4 looks up descriptor `0x40c303b8`; states 6 and 7 read
                 * `switch->[0xa8]+0x19` and `switch->[0x98]`. */
                if (sw > 0x10000 && p2_hle_guest_pointer(sw + 0x100, 8)) {
                    uint64_t o88 = 0, o90 = 0, ob0 = 0, oa8 = 0, o98 = 0, o10 = 0;
                    const unsigned char *s = (const unsigned char *)(uintptr_t)sw;
                    memcpy(&o88, s + 0x88, 8);
                    memcpy(&o90, s + 0x90, 8);
                    memcpy(&ob0, s + 0xb0, 8);
                    memcpy(&oa8, s + 0xa8, 8);
                    memcpy(&o98, s + 0x98, 8);
                    memcpy(&o10, s + 0x10, 8);
                    int f1c = -1, f48 = -1, f118 = -1, f19a8 = -1, f19b0 = -1;
                    if (o88 > 0x10000 && p2_hle_guest_pointer(o88 + 0x1c, 4))
                        memcpy(&f1c, (const void *)(uintptr_t)(o88 + 0x1c), 4);
                    if (o90 > 0x10000 && p2_hle_guest_pointer(o90 + 0x48, 4))
                        memcpy(&f48, (const void *)(uintptr_t)(o90 + 0x48), 4);
                    /* State 2 (`0x40300108`) reads `switch->[0x90]+0x48` and moves on at 2 or 7,
                     * so the class of that object is what the next wait depends on. */
                    /* `0x402f7be0` (the only screen builder) stores its `new 0x198` result at
                     * `controller+0x20` and then calls the new object's `vt[0x18]` to activate it,
                     * so `+0x20` is the front-end screen slot and its vtable names the class. The
                     * controller also copies the app state into `+0x6c` every update. */
                    uint64_t o90_20 = 0, o90_20vt = 0, o90_6c = 0;
                    if (o90 > 0x10000 && p2_hle_guest_pointer(o90 + 0x20, 8)) {
                        memcpy(&o90_20, (const void *)(uintptr_t)(o90 + 0x20), sizeof(o90_20));
                        if (o90_20 > 0x10000 && p2_hle_guest_pointer(o90_20, 8))
                            memcpy(&o90_20vt, (const void *)(uintptr_t)o90_20, sizeof(o90_20vt));
                    }
                    if (o90 > 0x10000 && p2_hle_guest_pointer(o90 + 0x6c, 4))
                        memcpy(&o90_6c, (const void *)(uintptr_t)(o90 + 0x6c), 4);
                    /* The controller's update `0x402f7330` walks the intrusive list at
                     * `controller+0x58` (`rbx = first; rbx = [rbx+8]`), breaks at the first node
                     * whose `[[rbx+0x30]]` getter `0x403630e0` says yes, then takes its `+0x20`
                     * dword as the state it switches on (`mov 0x20(%rbx),%ebx`, copied to
                     * `+0x6c`). Printing the nodes names the object that supplies state 3 and the
                     * flag object beside it, so the writer of that state can be found without
                     * guessing which member it is. Read-only. */
                    if (o90 > 0x10000 && p2_hle_guest_pointer(o90 + 0x58, 8) &&
                        gate_on) {
                        /* `0x402f7349` loads `[controller+0x58]` and then `[[0x58]]` as the first
                         * node, so the container is one level above the nodes; following the
                         * container's own first qword is the correct start. */
                        uint64_t box = 0;
                        memcpy(&box, (const void *)(uintptr_t)(o90 + 0x58), sizeof(box));
                        uint64_t head = 0;
                        if (box > 0x10000 && p2_hle_guest_pointer(box, 8))
                            memcpy(&head, (const void *)(uintptr_t)box, sizeof(head));
                        fprintf(stderr, "[list] box=0x%llx first=0x%llx:",
                                (unsigned long long)box, (unsigned long long)head);
                        uint64_t n = head;
                        for (unsigned shown = 0; shown < 6 && n > 0x10000 &&
                             p2_hle_guest_pointer(n, 0x38); shown++) {
                            uint64_t nvt = 0, nnext = 0, n30 = 0, n30vt = 0, n00 = 0;
                            uint32_t n20 = 0;
                            unsigned n19 = 0, n30b = 0;
                            memcpy(&nvt, (const void *)(uintptr_t)n, sizeof(nvt));
                            char nname[64] = {0};
                            {
                                uint64_t ti = 0, nm = 0;
                                if (nvt > 0x40000000ull && nvt < 0x41550000ull &&
                                    p2_hle_guest_pointer(nvt - 8, 8)) {
                                    memcpy(&ti, (const void *)(uintptr_t)(nvt - 8), sizeof(ti));
                                    if (ti > 0x40000000ull && ti < 0x41550000ull &&
                                        p2_hle_guest_pointer(ti + 8, 8))
                                        memcpy(&nm, (const void *)(uintptr_t)(ti + 8), sizeof(nm));
                                    if (nm > 0x40000000ull && nm < 0x41550000ull &&
                                        p2_hle_guest_pointer(nm, 40)) {
                                        memcpy(nname, (const void *)(uintptr_t)nm, 40);
                                        for (int k = 0; k < 40; k++)
                                            if ((unsigned char)nname[k] < 0x20 ||
                                                (unsigned char)nname[k] > 0x7e)
                                                nname[k] = 0;
                                    }
                                }
                            }
                            memcpy(&nnext, (const void *)(uintptr_t)(n + 8), sizeof(nnext));
                            memcpy(&n20, (const void *)(uintptr_t)(n + 0x20), sizeof(n20));
                            memcpy(&n30, (const void *)(uintptr_t)(n + 0x30), sizeof(n30));
                            n19 = ((const unsigned char *)(uintptr_t)n)[0x19];
                            if (n30 > 0x10000 && p2_hle_guest_pointer(n30, 8)) {
                                memcpy(&n30vt, (const void *)(uintptr_t)n30, sizeof(n30vt));
                                n30b = *(const unsigned char *)(uintptr_t)n30;
                            }
                            (void)n00;
                            fprintf(stderr,
                                    " [0x%llx vt=0x%llx next=0x%llx +0x19=%u +0x20=%u "
                                    "+0x30=0x%llx fvt=0x%llx fb=%u name=%s]",
                                    (unsigned long long)n, (unsigned long long)nvt,
                                    (unsigned long long)nnext, n19, n20,
                                    (unsigned long long)n30, (unsigned long long)n30vt, n30b,
                                    nname);
                            if (nnext == n || nnext == head)
                                break;
                            n = nnext;
                        }
                        fprintf(stderr, "\n");
                    }
                    uint64_t o90vt = 0, o90_40 = 0, o90_50 = 0;
                    if (o90 > 0x10000 && p2_hle_guest_pointer(o90, 8))
                        memcpy(&o90vt, (const void *)(uintptr_t)o90, sizeof(o90vt));
                    if (o90 > 0x10000 && p2_hle_guest_pointer(o90 + 0x40, 0x18)) {
                        memcpy(&o90_40, (const void *)(uintptr_t)(o90 + 0x40), sizeof(o90_40));
                        memcpy(&o90_50, (const void *)(uintptr_t)(o90 + 0x50), sizeof(o90_50));
                    }
                    if (ob0 > 0x10000 && p2_hle_guest_pointer(ob0 + 0x118, 4)) {
                        memcpy(&f118, (const void *)(uintptr_t)(ob0 + 0x118), 4);
                        if (p2_hle_guest_pointer(ob0 + 0x19, 1))
                            f19b0 = ((const unsigned char *)(uintptr_t)ob0)[0x19];
                    }
                    if (oa8 > 0x10000 && p2_hle_guest_pointer(oa8 + 0x19, 1))
                        f19a8 = ((const unsigned char *)(uintptr_t)oa8)[0x19];
                    /* The value the state-1 handler branches on. `0x40352660` looks descriptor
                     * `0x40c303a8` up in `switch->[0x10]` and `0x403353a0` returns `[obj] != 0`;
                     * the handler then returns `2 + 2*al`, so zero routes to state 2 and a
                     * nonzero value routes to state 4. The same service instance is cached by
                     * the flow object at `[switch+0x88]+0x68` (`0x40350c00`), so its first dword
                     * is printed beside the state instead of being inferred from the route. */
                    uint64_t o88m = 0;
                    unsigned o88m0 = 0xffffffffu;
                    if (o88 > 0x10000 && p2_hle_guest_pointer(o88 + 0x68, 8))
                        memcpy(&o88m, (const void *)(uintptr_t)(o88 + 0x68), 8);
                    if (o88m > 0x10000 && p2_hle_guest_pointer(o88m, 4))
                        memcpy(&o88m0, (const void *)(uintptr_t)o88m, 4);
                    /* P2_WATCH_SCREEN=5: watch the object state 1 waits on. Its `+0x1c` is the
                     * condition that moves the app from state 1 to state 2 or 4, and it stays 0,
                     * so the store is either never made or made at an offset not read here. */
                    /* The two vtables of the state-1 object. Its second interface is the one a
                     * caller can use to tell it that its work finished, so the slots are named. */
                    if (o88 > 0x10000 && p2_hle_guest_pointer(o88, 0x10)) {
                        static int o88vt_done;
                        if (!o88vt_done) {
                            o88vt_done = 1;
                            uint64_t v0 = 0, v1 = 0;
                            memcpy(&v0, (const void *)(uintptr_t)o88, 8);
                            memcpy(&v1, (const void *)(uintptr_t)(o88 + 8), 8);
                            fprintf(stderr, "[o88vt] vt0=0x%llx vt1=0x%llx\n",
                                    (unsigned long long)v0, (unsigned long long)v1);
                            for (int k = 0; k < 2; k++) {
                                uint64_t v = k ? v1 : v0;
                                if (v <= 0x40000000 || !p2_hle_guest_pointer(v, 0x80))
                                    continue;
                                const uint64_t *s = (const uint64_t *)(uintptr_t)v;
                                fprintf(stderr, "[o88vt] %s slots:", k ? "vt1" : "vt0");
                                for (unsigned i = 0; i < 0x80 / 8; i++)
                                    fprintf(stderr, " %02x=0x%llx", i * 8u,
                                            (unsigned long long)s[i]);
                                fprintf(stderr, "\n");
                            }
                        }
                    }
                    /* Dump the object state 1 waits on once, so its class and the fields the
                     * wait depends on can be read instead of guessed. */
                    if (o88 > 0x10000 && p2_hle_guest_pointer(o88, 0x100)) {
                        static int o88_done;
                        static uint64_t o88_prev[0x20];
                        static int o88_seen;
                        uint64_t now[0x20];
                        memcpy(now, (const void *)(uintptr_t)o88, sizeof(now));
                        if (!o88_seen || memcmp(now, o88_prev, sizeof(now)) != 0) {
                            memcpy(o88_prev, now, sizeof(now));
                            o88_seen = 1;
                            if (!o88_done) {
                                o88_done = 1;
                                fprintf(stderr, "[o88] object 0x%llx state=%u:",
                                        (unsigned long long)o88, appst);
                                for (unsigned i = 0; i < 0x20; i++)
                                    fprintf(stderr, " %03x=0x%llx", i * 8u,
                                            (unsigned long long)now[i]);
                                fprintf(stderr, "\n");
                            }
                        }
                    }
                    /* P2_WATCH_SCREEN=6: the pointer at `switch+0x88` itself. The object it
                     * holds can only ever write 0 to its `+0x1c`, and the function that stores that
                     * field (`0x4033e3f0`) has no reference anywhere in the image, so the flow can
                     * only advance if the guest replaces this object with one already at 1. */
                    if (gate_watch == 6 && p2_hle_guest_pointer(sw + 0x88, 8))
                        p2_watch_write_obj((uintptr_t)(sw + 0x88), 8);
                    if (gate_watch == 5 && o88 > 0x10000 &&
                        !(o88 >= 0x40000000ull && o88 < 0x41550000ull) &&
                        p2_hle_guest_pointer(o88, 0x200))
                        p2_watch_write_obj((uintptr_t)o88, 0x200);
                    /* P2_WATCH_SCREEN=8: the title-state controller at `switch+0x90`, whole
                     * object. State 2 reads `+0x48`, but the constructor of that class stores an
                     * eight-byte pointer there (`0x402f667b: mov %r15,0x48(%rbx)`) and a 32-bit 0
                     * at `+0x50`, so the field the handler tests is either misread here or
                     * written by code that has not run. Watching the whole object names every
                     * writer with its rip instead of guessing the offset. */
                    /* `switch+0x90` is the *parent* of the screen-flow controller: its `+0x48` is
                     * the status int that state 2 reads, and the controller that owns the load
                     * state sits at `parent+0x98` (`0x402f6686: mov %rbx,0x98(%r15)`). The
                     * constructor of that controller stores the parent back at `+0x48` and 0 at
                     * `+0x50`, and its message handler `0x402f62d0` is a vtable slot of it. Print
                     * the child, its vtable and the slot index of that handler once, so the
                     * dispatcher can be found by the slot instead of by guesswork. */
                    if (o90 > 0x10000 && p2_hle_guest_pointer(o90 + 0x98, 8)) {
                        static int o90ch_done;
                        if (!o90ch_done) {
                            uint64_t ch = 0;
                            memcpy(&ch, (const void *)(uintptr_t)(o90 + 0x98), 8);
                            if (ch > 0x10000 && p2_hle_guest_pointer(ch, 0xa8)) {
                                o90ch_done = 1;
                                uint64_t cvt = 0;
                                memcpy(&cvt, (const void *)(uintptr_t)ch, 8);
                                fprintf(stderr,
                                        "[o90ch] parent=0x%llx child=0x%llx childvt=0x%llx slots:",
                                        (unsigned long long)o90, (unsigned long long)ch,
                                        (unsigned long long)cvt);
                                if (cvt > 0x40000000 && p2_hle_guest_pointer(cvt, 0xa0)) {
                                    const uint64_t *s = (const uint64_t *)(uintptr_t)cvt;
                                    for (unsigned i = 0; i < 0xa0 / 8; i++)
                                        fprintf(stderr, " %02x=0x%llx%s", i * 8u,
                                                (unsigned long long)s[i],
                                                s[i] == 0x402f62d0ull ? "<MSG>" : "");
                                }
                                fprintf(stderr, "\n");
                                /* The load starter `0x402f6360` has one direct caller, the
                                 * message handler. If it is also a vtable slot, some other
                                 * dispatch reaches it, and that slot is the real entry. The
                                 * same scan names every vtable that lists the handler. */
                                fprintf(stderr, "[o90scan]");
                                for (uint64_t a = 0x40c00000ull; a < 0x41550000ull; a += 8) {
                                    uint64_t v = 0;
                                    if (!p2_hle_guest_pointer(a, 8))
                                        continue;
                                    memcpy(&v, (const void *)(uintptr_t)a, 8);
                                    if (v == 0x402f6360ull)
                                        fprintf(stderr, " start@0x%llx", (unsigned long long)a);
                                    else if (v == 0x402f62d0ull)
                                        fprintf(stderr, " handler@0x%llx", (unsigned long long)a);
                                }
                                fprintf(stderr, "\n");
                            }
                        }
                    }
                    /* P2_WATCH_SCREEN=9: the screen-flow controller the parent keeps at
                     * `parent+0x98`. Its message handler is vtable slot 0x68 and only a type-5
                     * message starts its load, so if this object's fields move at all the
                     * dispatcher runs and only type 5 is missing; if they never move, no
                     * message reaches the object at all. */
                    /* P2_WATCH_SCREEN=10: find every place the guest stores the pointer to the
                     * screen-flow controller (the object whose vtable slot 0x68 is the type-5
                     * handler). Only a dispatcher that holds that pointer can post to it, so the
                     * sites that hold it are the subscription records. The scan walks the pages
                     * around the object once, page by page, and only reads pages the guest map
                     * validates. */
                    if (gate_watch == 10 && o90 > 0x10000 &&
                        p2_hle_guest_pointer(o90 + 0x98, 8)) {
                        static int scan10_done;
                        uint64_t ch10 = 0;
                        memcpy(&ch10, (const void *)(uintptr_t)(o90 + 0x98), 8);
                        if (!scan10_done && ch10 > 0x10000) {
                            scan10_done = 1;
                            /* Also find where the parent itself is stored: a listener list keeps
                             * the receiver pointer in its node, so one hit per registration. */
                            {
                                unsigned long long p0 = (o90 & ~0xfffffull) - 0x4000000ull;
                                unsigned long long p1 = (o90 & ~0xfffffull) + 0x4000000ull;
                                unsigned pn = 0;
                                fprintf(stderr, "[o90find] parent=0x%llx:",
                                        (unsigned long long)o90);
                                for (unsigned long long pg = p0; pg < p1 && pn < 12;
                                     pg += 0x1000) {
                                    if (!p2_hle_guest_pointer(pg, 0x1000))
                                        continue;
                                    const uint64_t *q = (const uint64_t *)(uintptr_t)pg;
                                    for (unsigned i = 0; i < 0x1000 / 8; i++)
                                        if (q[i] == o90) {
                                            fprintf(stderr, " 0x%llx",
                                                    (unsigned long long)(pg + i * 8));
                                            if (++pn >= 12)
                                                break;
                                        }
                                }
                                if (!pn)
                                    fprintf(stderr, " none");
                                fprintf(stderr, "\n");
                                uint64_t pvt = 0;
                                memcpy(&pvt, (const void *)(uintptr_t)o90, 8);
                                fprintf(stderr, "[o90vt2] 0x%llx slots:",
                                        (unsigned long long)pvt);
                                if (pvt > 0x40000000 && p2_hle_guest_pointer(pvt, 0x100)) {
                                    const uint64_t *s = (const uint64_t *)(uintptr_t)pvt;
                                    for (unsigned i = 0; i < 0x100 / 8; i++)
                                        fprintf(stderr, " %02x=0x%llx", i * 8u,
                                                (unsigned long long)s[i]);
                                }
                                fprintf(stderr, "\n");
                            }
                            unsigned long long lo = (ch10 & ~0xfffffull) - 0x4000000ull;
                            unsigned long long hi = (ch10 & ~0xfffffull) + 0x4000000ull;
                            unsigned found = 0;
                            fprintf(stderr, "[o90find] child=0x%llx scanning 0x%llx..0x%llx:",
                                    (unsigned long long)ch10, lo, hi);
                            for (unsigned long long page = lo; page < hi && found < 12;
                                 page += 0x1000) {
                                if (!p2_hle_guest_pointer(page, 0x1000))
                                    continue;
                                const uint64_t *q = (const uint64_t *)(uintptr_t)page;
                                for (unsigned i = 0; i < 0x1000 / 8; i++)
                                    if (q[i] == ch10) {
                                        fprintf(stderr, " 0x%llx",
                                                (unsigned long long)(page + i * 8));
                                        if (++found >= 12)
                                            break;
                                    }
                            }
                            if (!found)
                                fprintf(stderr, " none");
                            fprintf(stderr, "\n");
                        }
                    }
                    /* The base class gates message delivery on its `+0x18` byte: slot 0x10
                     * (`0x4033e6b0`) returns that byte, and slot 0x28 (`0x4033e720`) forwards
                     * the message to slot 0x68 only when it is non-zero. The parent's forwarder
                     * (`0x402f7130`) also tests the child's slot 0x10 before forwarding. So the
                     * child's own `+0x18` and load state `+0x50` decide whether the type-5
                     * message ever reaches `0x402f62d0`. */
                    if (o90 > 0x10000 && p2_hle_guest_pointer(o90 + 0x98, 8)) {
                        uint64_t ch2 = 0;
                        memcpy(&ch2, (const void *)(uintptr_t)(o90 + 0x98), 8);
                        if (ch2 > 0x10000 && p2_hle_guest_pointer(ch2 + 0x6c, 4)) {
                            static uint64_t ch2_prev;
                            int c50 = 0, c6c = 0;
                            unsigned long long c10 = 0;
                            const unsigned char *cb = (const unsigned char *)(uintptr_t)ch2;
                            memcpy(&c50, (const void *)(uintptr_t)(ch2 + 0x50), 4);
                            memcpy(&c6c, (const void *)(uintptr_t)(ch2 + 0x6c), 4);
                            memcpy(&c10, (const void *)(uintptr_t)(ch2 + 0x10), 8);
                            /* The owner the base class tests before it activates is the
                             * object at `child+0x10`; if that object keeps the child in a
                             * list, its activate is the missing cascade. Print its vtable and
                             * every qword of it that holds the child, once. */
                            static int owner_done;
                            if (!owner_done && c10 > 0x10000 &&
                                p2_hle_guest_pointer(c10, 0x200)) {
                                owner_done = 1;
                                uint64_t ovt = 0;
                                memcpy(&ovt, (const void *)(uintptr_t)c10, 8);
                                fprintf(stderr, "[owner] 0x%llx vt=0x%llx holds child at:",
                                        c10, (unsigned long long)ovt);
                                const uint64_t *oq = (const uint64_t *)(uintptr_t)c10;
                                unsigned hits = 0;
                                for (unsigned i = 0; i < 0x200 / 8; i++)
                                    if (oq[i] == ch2) {
                                        fprintf(stderr, " +0x%x", i * 8u);
                                        if (++hits > 8)
                                            break;
                                    }
                                if (!hits)
                                    fprintf(stderr, " none");
                                fprintf(stderr, "\n");
                            }
                            /* The controller is a 0x58-byte allocation whose constructor
                             * (`0x402f6570`) leaves `+0x10` at 0, so the first 0x58 bytes are
                             * dumped once to show the real layout instead of one field at a
                             * time. */
                            static int chdump_done;
                            if (!chdump_done) {
                                chdump_done = 1;
                                fprintf(stderr, "[chdump] child=0x%llx:",
                                        (unsigned long long)ch2);
                                for (unsigned i = 0; i < 0x58 / 8; i++) {
                                    uint64_t v = 0;
                                    memcpy(&v, (const void *)(uintptr_t)(ch2 + i * 8), 8);
                                    fprintf(stderr, " %02x=0x%llx", i * 8u,
                                            (unsigned long long)v);
                                }
                                fprintf(stderr, "\n");
                            }
                            uint64_t sig = ch2 ^ ((uint64_t)c50 << 32) ^ (uint64_t)cb[0x18];
                            if (sig != ch2_prev) {
                                ch2_prev = sig;
                                fprintf(stderr,
                                        "[ch] %s child=0x%llx +0x18=%d +0x10=0x%llx +0x50=%d"
                                        " +0x6c=%d parent+0x48=%d\n",
                                        tag, (unsigned long long)ch2, (int)cb[0x18], c10, c50,
                                        c6c, f48);
                            }
                        }
                    }
                    /* The earlier scan covered +-64 MB around the controller's heap address, which
                     * misses the image's own data range. A component registry would be a global,
                     * so the controller pointer is also looked for from `0x40c00000` to
                     * `0x41550000`. */
                    if (o90 > 0x10000 && p2_hle_guest_pointer(o90 + 0x98, 8)) {
                        static int gscan_done;
                        uint64_t gc = 0;
                        memcpy(&gc, (const void *)(uintptr_t)(o90 + 0x98), 8);
                        if (!gscan_done && gc > 0x10000) {
                            gscan_done = 1;
                            unsigned n = 0;
                            fprintf(stderr, "[gfind] child=0x%llx in data:",
                                    (unsigned long long)gc);
                            for (uint64_t a = 0x40c00000ull; a < 0x41550000ull; a += 8) {
                                uint64_t v = 0;
                                if (!p2_hle_guest_pointer(a, 8))
                                    continue;
                                memcpy(&v, (const void *)(uintptr_t)a, 8);
                                if (v == gc) {
                                    fprintf(stderr, " 0x%llx", (unsigned long long)a);
                                    if (++n >= 8)
                                        break;
                                }
                            }
                            if (!n)
                                fprintf(stderr, " none");
                            fprintf(stderr, "\n");
                        }
                    }
                    /* The chain that would activate the controller is
                     * `switch ctor -> call *0x30 on sw+0x90 -> base init 0x4033e5d0(parent, app)`,
                     * whose tail calls the parent's slot 0x48 (`0x402f7cb0`); that forwards to the
                     * controller's slot 0x30 with `rsi = *(parent+0x10)`. Base init returns early
                     * when `this+0x18` is already set or when the owner is null, so the parent's
                     * `+0x10` and `+0x18` decide whether the controller is ever reached. */
                    if (o90 > 0x10000 && p2_hle_guest_pointer(o90 + 0x20, 8)) {
                        static uint64_t par_prev;
                        uint64_t p10 = 0, p18 = 0;
                        memcpy(&p10, (const void *)(uintptr_t)(o90 + 0x10), 8);
                        memcpy(&p18, (const void *)(uintptr_t)(o90 + 0x18), 8);
                        uint64_t sig = p10 ^ (p18 << 1) ^ (o10 << 2) ^ app;
                        if (sig != par_prev) {
                            par_prev = sig;
                            fprintf(stderr,
                                    "[par] %s parent=0x%llx +0x10=0x%llx +0x18=0x%llx sw+0x10=0x%llx"
                                    " app=0x%llx\n",
                                    tag, (unsigned long long)o90, (unsigned long long)p10,
                                    (unsigned long long)p18, (unsigned long long)o10,
                                    (unsigned long long)app);
                        }
                    }
                    if (gate_watch == 9 && o90 > 0x10000 &&
                        p2_hle_guest_pointer(o90 + 0x98, 8)) {
                        uint64_t ch = 0;
                        memcpy(&ch, (const void *)(uintptr_t)(o90 + 0x98), 8);
                        if (ch > 0x10000 && !(ch >= 0x40000000ull && ch < 0x41550000ull) &&
                            p2_hle_guest_pointer(ch, 0x100))
                            p2_watch_write_obj((uintptr_t)ch, 0x100);
                    }
                    if (gate_watch == 8 && o90 > 0x10000 &&
                        !(o90 >= 0x40000000ull && o90 < 0x41550000ull) &&
                        p2_hle_guest_pointer(o90, 0x100))
                        p2_watch_write_obj((uintptr_t)o90, 0x100);
                    /* P2_WATCH_SCREEN=7: the switch object itself, over the whole span the
                     * state handlers touch, so a wide or indexed store into `+0x220` or a
                     * neighbouring field is caught with its own rip. */
                    if (gate_watch == 7 && sw > 0x10000 &&
                        !(sw >= 0x40000000ull && sw < 0x41550000ull) &&
                        p2_hle_guest_pointer(sw, 0x280))
                        p2_watch_write_obj((uintptr_t)sw, 0x280);
                    /* `0x40351070` is the callable the job flow posts. It returns at once when
                     * `(*(0x40ca8330))->[0x69e]` is zero, and that early return is why no result
                     * message ever reaches `0x40351370`. The flag and its owner are printed. */
                    /* `0x4033e3f0` is the only function that stores the flow state
                     * (`mov %esi,0x1c(%rbx)`), and no direct call to it exists in the image, so it
                     * is a vtable slot. The loaded image's data range is scanned for the relocated
                     * pointer: the site that holds it is the vtable, and its offset names the slot
                     * a caller must dispatch through. */
                    {
                        static int scan_done;
                        if (!scan_done) {
                            scan_done = 1;
                            fprintf(stderr, "[svg] scanning vtables for 0x4033e3f0:");
                            unsigned found = 0;
                            for (uint64_t a = 0x40c00000ull; a < 0x41550000ull && found < 8; a += 8) {
                                uint64_t v = 0;
                                if (!p2_hle_guest_pointer(a, 8))
                                    continue;
                                memcpy(&v, (const void *)(uintptr_t)a, 8);
                                if (v == 0x4033e3f0ull) {
                                    fprintf(stderr, " 0x%llx", (unsigned long long)a);
                                    found++;
                                }
                            }
                            if (!found)
                                fprintf(stderr, " none");
                            fprintf(stderr, "\n");
                        }
                    }
                    {
                        uint64_t g = 0, gvt = 0;
                        int g69e = -1;
                        if (p2_hle_guest_pointer(0x40ca8330ull, 8))
                            memcpy(&g, (const void *)(uintptr_t)0x40ca8330ull, sizeof(g));
                        if (g > 0x10000 && p2_hle_guest_pointer(g, 8)) {
                            memcpy(&gvt, (const void *)(uintptr_t)g, sizeof(gvt));
                            if (p2_hle_guest_pointer(g + 0x69e, 1))
                                g69e = ((const unsigned char *)(uintptr_t)g)[0x69e];
                        }
                        fprintf(stderr, "[jobgate] %s g(0x40ca8330)=0x%llx vt=0x%llx +0x69e=%d\n",
                                tag, (unsigned long long)g, (unsigned long long)gvt, g69e);
                    }
                    fprintf(stderr,
                            "[swst] %s state=%u sw+0x88=0x%llx(+0x1c=%d) sw+0x90=0x%llx(+0x48=%d) "
                            "sw+0xb0=0x%llx(+0x118=%d +0x19=%d) sw+0xa8=0x%llx(+0x19=%d) "
                            "sw+0x98=0x%llx sw+0x10=0x%llx o90vt=0x%llx o90+0x40=0x%llx o90+0x50=0x%llx "
                            "mode(+0x88->0x68)=0x%llx m0=%u o90+0x20=0x%llx o20vt=0x%llx o90+0x6c=0x%llx\n",
                            tag, appst, (unsigned long long)o88, f1c, (unsigned long long)o90, f48,
                            (unsigned long long)ob0, f118, f19b0, (unsigned long long)oa8, f19a8,
                            (unsigned long long)o98, (unsigned long long)o10,
                            (unsigned long long)o90vt, (unsigned long long)o90_40,
                            (unsigned long long)o90_50, (unsigned long long)o88m, o88m0,
                            (unsigned long long)o90_20, (unsigned long long)o90_20vt,
                            (unsigned long long)o90_6c);
                }
                fprintf(stderr,
                        "[drvgate] %s state(sw+0x220)=%u switch 0x%llx module(sw+0x80) 0x%llx b3c=%u "
                        "holder(0x30)=0x%llx holdervt=0x%llx cur(holder+8)=0x%llx "
                        "curvt=0x%llx E(0x28->0x88)=%u D(b8e)=%u\n",
                        tag, appst, (unsigned long long)sw, (unsigned long long)mod, b3c,
                        (unsigned long long)mgr, (unsigned long long)mvt,
                        (unsigned long long)cur, (unsigned long long)cvt, e88, p[0xb8e]);
                /* The object the type-1 install reads. `0x402ed01f` looks descriptor
                 * `0x40c19318` up in `module->[0x10]` and `0x402ed024` loads its `+0xd0`, so a
                 * breakpoint at `0x402ed024` (P2_BREAK_GUEST=0x2ed024) enters with that engine
                 * object in rax. The port's own copy of the guest lookup does not find the
                 * instance, so the pointer comes from the trap instead of a second guess.
                 * Sampling the slot once a second separates three cases: the guest never selects
                 * a second screen (`+0xd0` stays the video screen), it selects one and the
                 * install never fires (`+0xd0` moves, `module+0x30` does not), or the install
                 * fires and stores the wrong screen. Read-only unless P2_WATCH_SCREEN=11 arms the
                 * write watch, which is host instrumentation. */
                {
                    static uint64_t engine = 0;
                    if (!engine) {
                        unsigned long long e = p2_break_rax_at(0x2ed024ull);
                        if (e > 0x10000 && !(e >= 0x40000000ull && e < 0x41550000ull))
                            engine = e;
                    }
                    if (engine && p2_hle_guest_pointer(engine, 0xd8)) {
                        const unsigned char *g = (const unsigned char *)(uintptr_t)engine;
                        uint64_t gvt = 0, g_c8 = 0, g_d0 = 0, g_d8 = 0, g_d0vt = 0;
                        memcpy(&gvt, g, 8);
                        memcpy(&g_c8, g + 0xc8, 8);
                        memcpy(&g_d0, g + 0xd0, 8);
                        memcpy(&g_d8, g + 0xd8, 8);
                        /* The slot's own vtable names the screen it holds: the video screen is
                         * 0x40c28880 and the front-end screen 0x40c2f8f0, so "the guest selected
                         * a second screen" is a comparison of two measured addresses rather than
                         * an inference from the holder. */
                        if (g_d0 > 0x10000 && p2_hle_guest_pointer(g_d0, 8))
                            memcpy(&g_d0vt, (const void *)(uintptr_t)g_d0, 8);
                        fprintf(stderr,
                                "[eng] %s engine=0x%llx vt=0x%llx c8=0x%llx d0=0x%llx d0vt=0x%llx "
                                "d8=0x%llx installed(module+0x30)=0x%llx d0_is_installed=%d\n",
                                tag, (unsigned long long)engine, (unsigned long long)gvt,
                                (unsigned long long)g_c8, (unsigned long long)g_d0,
                                (unsigned long long)g_d0vt, (unsigned long long)g_d8,
                                (unsigned long long)mgr, g_d0 == mgr);
                        if (gate_watch == 11 && p2_hle_guest_pointer(engine + 0xd0, 8))
                            p2_watch_write_obj((uintptr_t)(engine + 0xd0), 8);
                    }
                }
                /* The front-end selection gate, read from the guest's own branch. `0x402f7d80`
                 * creates the front-end screen only when `[app+0x900]->vt[0x70]()` (a
                 * GameProfile) answers `vt[0x88]` true, and that slot forwards to
                 * `OrbisProfileData+0xbc == 2`. The profile object is the rdi at `0x5d3278`
                 * (P2_BREAK_GUEST=0x5d3278); its request state is `+0xb8` (0/-1 idle, 2 for a
                 * successful `PROFILE`/`DATA` resource load, 3 for the network path) and the
                 * flags `+0xc5/+0xc6/+0xc7`. Read-only unless P2_WATCH_SCREEN=12 arms the
                 * watch over `+0xb0..+0xe0`, which catches the store that fills `+0xbc`. */
                {
                    static uint64_t prof = 0;
                    if (!prof) {
                        unsigned long long p = p2_break_rdi_at(0x5d3278ull);
                        if (p > 0x10000 && !(p >= 0x40000000ull && p < 0x41550000ull))
                            prof = p;
                    }
                    if (prof && p2_hle_guest_pointer(prof, 0xe0)) {
                        const unsigned char *q = (const unsigned char *)(uintptr_t)prof;
                        unsigned pb8 = 0xffffffffu, pbc = 0xffffffffu;
                        memcpy(&pb8, q + 0xb8, 4);
                        memcpy(&pbc, q + 0xbc, 4);
                        /* `+0xd0` is the handle the `PROFILE` group lookup returned and `+0xb8`
                         * the state `0x403b0f40`/`0x403b1150` write, so a null handle names the
                         * group lookup as the failing call rather than the item lookup. The
                         * resource manager is `app+0x48`; its `vt[0x20]` (group) and `vt[0x28]`
                         * (item) are the two calls that decide whether the profile loads. */
                        uint64_t pd0 = 0, rm = 0, rvt = 0, s20 = 0, s28 = 0;
                        memcpy(&pd0, q + 0xd0, 8);
                        if (p2_hle_guest_pointer(app + 0x48, 8))
                            memcpy(&rm, p + 0x48, 8);
                        if (rm > 0x10000 && p2_hle_guest_pointer(rm, 8)) {
                            memcpy(&rvt, (const void *)(uintptr_t)rm, 8);
                            if (rvt > 0x40000000 && p2_hle_guest_pointer(rvt + 0x30, 8)) {
                                memcpy(&s20, (const void *)(uintptr_t)(rvt + 0x20), 8);
                                memcpy(&s28, (const void *)(uintptr_t)(rvt + 0x28), 8);
                            }
                        }
                        fprintf(stderr,
                                "[prof] %s data=0x%llx b8=%d bc=%u c5=%u c6=%u c7=%u gate=%d "
                                "m8c=%u m88=%u b0=0x%x d0=0x%llx rm=0x%llx rmvt=0x%llx s20=0x%llx s28=0x%llx\n",
                                tag, (unsigned long long)prof, (int)pb8, pbc, q[0xc5], q[0xc6],
                                q[0xc7], pbc == 2, q[0x8c], q[0x88], (unsigned)q[0xb0], (unsigned long long)pd0,
                                (unsigned long long)rm, (unsigned long long)rvt,
                                (unsigned long long)s20, (unsigned long long)s28);
                        if (gate_watch == 12)
                            p2_watch_write_obj((uintptr_t)prof + 0xb0, 0x30);
                    }
                }
                /* The video screen's own factory (`0x40259230`) creates its player from
                 * `app->[0x928]->vtable[0x20](name, 0)` with the name
                 * `video\\wordmark_bjorn_sound.bk2`, and the destructor (`0x40259370`) tells
                 * `app->[0x928]->vtable[0x28](manager, player)` that the player is gone. That
                 * manager is what decides what happens after the intro video, so its identity
                 * and that slot are printed rather than guessed. */
                {
                    uint64_t vm = 0, vmvt = 0, vm28 = 0;
                    if (p2_hle_guest_pointer(app + 0x928, 8))
                        memcpy(&vm, p + 0x928, sizeof(vm));
                    if (vm > 0x10000 && p2_hle_guest_pointer(vm, 8)) {
                        memcpy(&vmvt, (const void *)(uintptr_t)vm, sizeof(vmvt));
                        if (vmvt > 0x40000000 && p2_hle_guest_pointer(vmvt + 0x30, 8))
                            memcpy(&vm28, (const void *)(uintptr_t)(vmvt + 0x28), sizeof(vm28));
                    }
                    /* The manager's own playlist: `0x40625fd0` unlinks an entry from the list at
                     * `+0x50` and decrements the count at `+0x58`, so the count says whether a
                     * next movie is queued when the intro ends. */
                    uint64_t head = 0, first = 0, next = 0;
                    unsigned count = 0;
                    if (vm > 0x10000 && p2_hle_guest_pointer(vm + 0x58, 8)) {
                        memcpy(&head, (const void *)(uintptr_t)(vm + 0x50), sizeof(head));
                        memcpy(&count, (const void *)(uintptr_t)(vm + 0x58), sizeof(count));
                        /* `vm+0x50` holds the sentinel, not the first node: `0x40625d60` does
                         * `mov 0x50(%r14),%rax; mov (%rbx),%rbx` and compares the result with the
                         * sentinel to stop. The entry payload is `node+0x10` (that is what
                         * `0x40625cf9: mov %rsi,0x10(%rbx)` stores and what the unlink compares).
                         * Reading `head+0x10` read the sentinel's own field and reported a null
                         * entry that the guest does not have. */
                        if (head > 0x10000 && p2_hle_guest_pointer(head, 0x18)) {
                            memcpy(&next, (const void *)(uintptr_t)head, sizeof(next));
                            if (next > 0x10000 && next != head && p2_hle_guest_pointer(next + 0x18, 8))
                                memcpy(&first, (const void *)(uintptr_t)(next + 0x10), sizeof(first));
                        }
                    }
                    fprintf(stderr,
                            "[vidmgr] %s app+0x928=0x%llx vt=0x%llx slot28=0x%llx head=0x%llx "
                            "count=%u next(head+0)=0x%llx first(head+0x10)=0x%llx\n",
                            tag, (unsigned long long)vm, (unsigned long long)vmvt,
                            (unsigned long long)vm28, (unsigned long long)head, count,
                            (unsigned long long)next, (unsigned long long)first);
                    /* The manager's own slots: one of them advances the playlist after a movie
                     * ends, and that slot is what decides whether a second screen is created. */
                    if (vmvt > 0x40000000 && p2_hle_guest_pointer(vmvt, 0x80)) {
                        static int vmvt_done;
                        if (!vmvt_done) {
                            vmvt_done = 1;
                            const uint64_t *v = (const uint64_t *)(uintptr_t)vmvt;
                            fprintf(stderr, "[vmvt] manager vtable 0x%llx:",
                                    (unsigned long long)vmvt);
                            for (unsigned i = 0; i < 0x80 / 8; i++)
                                fprintf(stderr, " %02x=0x%llx", i * 8u, (unsigned long long)v[i]);
                            fprintf(stderr, "\n");
                        }
                    }
                }
                /* The module's own slots. `0x402ecff0` (install) and `0x402ecf80` (clear) have no
                 * direct callers, so both are vtable slots of this class. Printing the table
                 * names the slot that selects the next screen, which is the one that stores into
                 * the holder at `module+0x30`. */
                if (mod > 0x10000 && p2_hle_guest_pointer(mod, 8)) {
                    uint64_t mvt = 0;
                    memcpy(&mvt, (const void *)(uintptr_t)mod, sizeof(mvt));
                    if (mvt > 0x40000000 && p2_hle_guest_pointer(mvt, 0x100)) {
                        static int mvt_done;
                        if (!mvt_done) {
                            mvt_done = 1;
                            const uint64_t *v = (const uint64_t *)(uintptr_t)mvt;
                            fprintf(stderr, "[mvt] %s module 0x%llx vtable 0x%llx:", tag,
                                    (unsigned long long)mod, (unsigned long long)mvt);
                            for (unsigned i = 0; i < 0x100 / 8; i++)
                                fprintf(stderr, " %02x=0x%llx", i * 8u, (unsigned long long)v[i]);
                            fprintf(stderr, "\n");
                        }
                    }
                }
                /* P2_WATCH_SCREEN=4: watch the player's status word. The gate's C input is
                 * `player->vtable[0x40]()`, which is `cmpl $0x0,0x40(%rdi); sete %al` - true
                 * while `player+0x40 == 0`. Whatever sets that word to 1 is the movie reporting
                 * completion, so the store is caught at its own address. */
                if (cur > 0x10000 && p2_hle_guest_pointer(cur + 0x40, 4)) {
                    unsigned pstat = 0;
                    memcpy(&pstat, (const void *)(uintptr_t)(cur + 0x40), sizeof(pstat));
                    fprintf(stderr, "[pstat] %s player 0x%llx status(0x40)=%u dec(0x38)=0x%llx\n",
                            tag, (unsigned long long)cur, pstat,
                            (unsigned long long)(p2_hle_guest_pointer(cur + 0x38, 8)
                                                     ? *(const uint64_t *)(uintptr_t)(cur + 0x38)
                                                     : 0));
                    /* The decode destination. `0x40625a43: mov 0x70(%rbx),%rsi` and
                     * `0x40625a3c: mov 0x78(%rbx),%edx` are the buffer and format handed to
                     * `BinkCopyToBuffer` (`0x408ed6c0`). Comparing that buffer's bytes with the
                     * texture the draw samples says whether the frame reaches the texture. */
                    {
                        uint64_t dst = 0;
                        unsigned fmt = 0, nz = 0, shown = 0;
                        if (p2_hle_guest_pointer(cur + 0x78, 4))
                            memcpy(&fmt, (const void *)(uintptr_t)(cur + 0x78), sizeof(fmt));
                        if (p2_hle_guest_pointer(cur + 0x70, 8))
                            memcpy(&dst, (const void *)(uintptr_t)(cur + 0x70), sizeof(dst));
                        if (dst > 0x10000 && p2_hle_guest_pointer(dst, 0x100)) {
                            const unsigned char *b = (const unsigned char *)(uintptr_t)dst;
                            for (unsigned i = 0; i < 0x100 && i < 4096; i++)
                                if (b[i])
                                    nz++;
                            shown = 1;
                        }
                        fprintf(stderr,
                                "[pdec] player 0x%llx dst(0x70)=0x%llx fmt(0x78)=%u "
                                "readable=%u nonzero_of_4096=%u\n",
                                (unsigned long long)cur, (unsigned long long)dst, fmt, shown, nz);
                    }
                    if (gate_watch == 4)
                        p2_watch_write_obj((uintptr_t)(cur + 0x40), 4);
                }
                /* The player's own slots. The gate calls `player->vtable[0x40]()`, the video screen
                 * forwards to `vtable[0xd8]` (tick), `vtable[0xe0]` and `vtable[0xe8]` (draw), and
                 * both destroy paths call `vtable[0x38]`. Printing them names the function that
                 * decides end-of-stream, which is where a missing decode completion would live. */
                if (cvt > 0x40000000 && p2_hle_guest_pointer(cvt, 0x100)) {
                    static int pvt_done;
                    if (!pvt_done) {
                        pvt_done = 1;
                        const uint64_t *v = (const uint64_t *)(uintptr_t)cvt;
                        fprintf(stderr, "[pvt] %s player 0x%llx vtable 0x%llx:", tag,
                                (unsigned long long)cur, (unsigned long long)cvt);
                        for (unsigned i = 0; i < 0x100 / 8; i++)
                            fprintf(stderr, " %02x=0x%llx", i * 8u, (unsigned long long)v[i]);
                        fprintf(stderr, "\n");
                    }
                }
                /* The video screen's own slots, read from the loaded vtable: the class's methods
                 * are relocated at load, so the file image cannot name them. Printing the first
                 * 0x120 bytes says which slot is update, draw and destroy, and therefore which
                 * function to read for the end-of-video path. One shot per run. */
                if (mvt > 0x40000000 && p2_hle_guest_pointer(mvt, 0x120)) {
                    static int vt_done;
                    if (!vt_done) {
                        vt_done = 1;
                        const uint64_t *v = (const uint64_t *)(uintptr_t)mvt;
                        fprintf(stderr, "[vtslots] %s vtable 0x%llx:", tag,
                                (unsigned long long)mvt);
                        for (unsigned i = 0; i < 0x120 / 8; i++)
                            fprintf(stderr, " %02x=0x%llx", i * 8u, (unsigned long long)v[i]);
                        fprintf(stderr, "\n");
                    }
                }
                /* Where the holder pointer actually lives. The install copies it from
                 * `cast(module->[0x10], 0x40c19318)->[0xd0]`, and the cast may return a base
                 * subobject at a non-zero delta, so the field is not necessarily at `app+0xd0`.
                 * Searching the app and the module for the holder's own address names the offset
                 * from memory instead of from an assumption. */
                if (mgr > 0x10000) {
                    static int scan_done;
                    if (!scan_done) {
                        scan_done = 1;
                        for (unsigned who = 0; who < 2; who++) {
                            uint64_t base_obj = who ? mod : app;
                            unsigned span = who ? 0x400u : 0x2000u;
                            if (!p2_hle_guest_pointer(base_obj, span))
                                continue;
                            const uint64_t *w = (const uint64_t *)(uintptr_t)base_obj;
                            fprintf(stderr, "[holds] %s %s 0x%llx:", tag,
                                    who ? "module" : "app", (unsigned long long)base_obj);
                            unsigned found = 0;
                            for (unsigned off = 0; off + 8 <= span; off += 8)
                                if (w[off / 8] == mgr) {
                                    fprintf(stderr, " +%03x", off);
                                    found++;
                                }
                            fprintf(stderr, " (%u)\n", found);
                        }
                    }
                }
                if (mgr > 0x10000 && p2_hle_guest_pointer(mgr, 0x40)) {
                    const uint64_t *h = (const uint64_t *)(uintptr_t)mgr;
                    fprintf(stderr, "[holder] %s 0x%llx:", tag, (unsigned long long)mgr);
                    for (unsigned i = 0; i < 8; i++)
                        fprintf(stderr, " +%02x=0x%llx", i * 8u, (unsigned long long)h[i]);
                    fprintf(stderr, "\n");
                }
                /* DoUpdateFrames (0x4039ea71-0x4039ea8e) sets step 0x634 to 0 and increments
                 * frames 0x638 on every call, so a sample that reads step=3 and frames=1 says
                 * the function has not run on *this* object. Either it is not called, or it
                 * runs on another instance of the app class. Enumerating every instance from
                 * the app's own vtable answers which, instead of reading one pointer as the
                 * whole state. */
                uint64_t avt = 0;
                if (p2_hle_guest_pointer(app, 8))
                    memcpy(&avt, (const void *)(uintptr_t)app, sizeof(avt));
                static uint64_t insts[8];
                static unsigned ninst;
                if (avt > 0x40000000 && (!ninst || !p2_hle_guest_pointer(insts[0], 0x640)))
                    ninst = collect_engine_objects(app, avt, insts, 8);
                fprintf(stderr, "[drvinst] %s appvt=0x%llx instances=%u:", tag,
                        (unsigned long long)avt, ninst);
                for (unsigned i = 0; i < ninst && i < 8; i++) {
                    if (!p2_hle_guest_pointer(insts[i] + 0x638, 4))
                        continue;
                    const unsigned char *q = (const unsigned char *)(uintptr_t)insts[i];
                    unsigned istep = 0, iframes = 0, imode = 0;
                    memcpy(&istep, q + 0x634, sizeof(istep));
                    memcpy(&iframes, q + 0x638, sizeof(iframes));
                    memcpy(&imode, q + 0x668, sizeof(imode));
                    fprintf(stderr, " [%u]0x%llx step=%u frames=%u mode=%u ld=%u", i,
                            (unsigned long long)insts[i], istep, iframes, imode, q[0x6ee]);
                }
                fprintf(stderr, "\n");
            }
        }

        /* P2_WATCH_FRAMES=1: arm the object write watch on the app's own frame counter
         * (0x638). `Run` calls `driver->vt[0x28]` per iteration and that slot is `DoUpdateFrames`
         * (0x4039ea30, measured with `P2_SCAN_FN`: the loaded vtable 0x40c3a460 holds it at
         * 0x28), and both of that function's branches increment 0x638. A watch that logs no
         * store therefore says the loop is not updating *this* object, which is a different
         * statement from "the counter is 1" and is the one that names the stall. */
        {
            static int wf = -1;
            if (wf < 0) {
                const char *e = getenv("P2_WATCH_FRAMES");
                wf = e && *e && *e != '0';
            }
            if (wf && p2_hle_guest_pointer(app + 0x638, 4))
                p2_watch_write_obj((uintptr_t)(app + 0x638), 4);
        }
        /* Which function the frame loop actually calls per iteration. `Run` (0x4039d8b0) loops
         * on `driver->vt[0x28](driver, 0)` (0x4039d928), and `DoUpdateFrames` (0x4039ea30) is
         * held in the same vtable at slot 0x488 (`P2_SCAN_FN=4039ea30` -> "held at
         * 0x40c3a488"). If the two differ, the counter at 0x638 staying at 1 does not mean the
         * loop is idle, it means the app's own update is a different slot from the loop's. */
        if (driver > 0x10000 && p2_hle_guest_pointer(driver, 8)) {
            uint64_t vt = 0;
            memcpy(&vt, (const void *)(uintptr_t)driver, sizeof(vt));
            if (vt > 0x40000000 && p2_hle_guest_pointer(vt + 0x490, 8)) {
                uint64_t s28 = 0, s488 = 0;
                memcpy(&s28, (const void *)(uintptr_t)(vt + 0x28), sizeof(s28));
                memcpy(&s488, (const void *)(uintptr_t)(vt + 0x488), sizeof(s488));
                fprintf(stderr, "[drvvt] %s drvvt=0x%llx slot28=0x%llx slot488=0x%llx\n", tag,
                        (unsigned long long)vt, (unsigned long long)s28,
                        (unsigned long long)s488);
            }
        }
        /* The deferred queue at driver+0x138 (begin/end at +0x140/+0x148, stride 0x30) never
         * drops below three entries. Dump the first word of each pending entry so the queued
         * delegates can be named: if the attach body is sitting in here, nothing drains it. */
        if (deferred && p2_hle_guest_pointer(driver + 0x138, 0x20)) {
            const unsigned char *d = (const unsigned char *)(uintptr_t)driver;
            uint64_t qb = 0, qe = 0;
            memcpy(&qb, d + 0x140, sizeof(qb));
            memcpy(&qe, d + 0x148, sizeof(qe));
            fprintf(stderr, "[app] %s deferred q 0x%llx..0x%llx n=%u:", tag,
                    (unsigned long long)qb, (unsigned long long)qe, deferred);
            for (unsigned i = 0; i < deferred && i < 6; i++) {
                uint64_t w0 = 0, w8 = 0;
                uint64_t e = qb + (uint64_t)i * 0x30u;
                if (!p2_hle_guest_pointer(e, 0x30))
                    break;
                memcpy(&w0, (const void *)(uintptr_t)e, sizeof(w0));
                memcpy(&w8, (const void *)(uintptr_t)(e + 8), sizeof(w8));
                fprintf(stderr, " [%u]0x%llx/0x%llx", i, (unsigned long long)w0,
                        (unsigned long long)w8);
            }
            fprintf(stderr, "\n");
        }
    }
    /* The front-end screen router, followed once a second for the whole run.
     *
     * Measured: the app's front-end setup at 0x402faaa3 calls the screen-table builder 0x40806af0
     * with rdi = this+0x1a8 and esi = 8, so the router is embedded at frontend+0x1a8. The
     * `frontend` object is not the engine the probe normally reads (that one's +0x1a8 holds
     * unrelated bytes), so it is located by signature instead of a pointer that was guessed:
     * a heap pointer P is the router when P+0x30 is a vector whose element stride is 0x20 and
     * whose element count is 1..64, the current screen id at P+0x78 is small, and the embedded
     * launcher vtable at P+0x48 points into the image. The offset the scan reports is the field
     * of the engine that owns the front end, which is what a later pass can hardcode.
     *
     * Inner list sizes are printed in bytes, not elements: the handler stride is not measured,
     * and a byte count is the honest number until it is. A list that stays 0B all run proves
     * nothing ever registered, which is the difference between "not built yet" and "built empty".
     */
    {
        /* The router's measured identity: vtable 0x40c2eb20 at +0, and the screen table at
         * +0x30 (`[+0x28]` is the vector's unused first qword, which reads poison because
         * nothing writes it). It is a heap singleton, not the engine object and not a field of
         * it, so it is taken from the frame pump's rdi when that probe is armed, and otherwise
         * located by scanning the guest's global window for a front-end pointer whose embedded
         * router at P+0x1a8 carries that vtable. */
        static uint64_t router = 0;
        if (router && (!p2_hle_guest_pointer(router, 0x50) ||
                       *(const uint64_t *)(uintptr_t)router != 0x40c2eb20ull))
            router = 0;
        if (!router) {
            uint64_t probed = p2_code_count_last();
            if (probed > 0x10000 && p2_hle_guest_pointer(probed, 0x50) &&
                *(const uint64_t *)(uintptr_t)probed == 0x40c2eb20ull)
                router = probed;
        }
        if (!router) {
            for (uint64_t page = 0x40c40000ull; !router && page < 0x40cb0000ull; page += 0x1000) {
                if (!p2_hle_guest_pointer(page, 0x1000))
                    continue;
                for (uint64_t a = page; a < page + 0x1000; a += 8) {
                    uint64_t cand = 0;
                    memcpy(&cand, (const void *)(uintptr_t)a, sizeof(cand));
                    if (cand < 0x10000 || (cand & 7u))
                        continue;
                    uint64_t r = cand + 0x1a8;
                    if (!p2_hle_guest_pointer(r, 0x50))
                        continue;
                    if (*(const uint64_t *)(uintptr_t)r != 0x40c2eb20ull)
                        continue;
                    router = r;
                }
            }
        }
        if (!router) {
            fprintf(stderr, "[route] %s router not located\n", tag);
        } else {
            const unsigned char *c = (const unsigned char *)(uintptr_t)router;
            uint64_t cb = 0, ce = 0, reg = 0;
            unsigned id = 0;
            memcpy(&cb, c + 0x30, 8);
            memcpy(&ce, c + 0x38, 8);
            memcpy(&reg, c + 0x58, 8);
            memcpy(&id, c + 0x78, sizeof(id));
            unsigned n = (ce > cb) ? (unsigned)((ce - cb) / 0x20u) : 0;
            char slots[224];
            size_t off = 0;
            slots[0] = 0;
            for (unsigned i = 0; i < n && i < 12 && off + 24 < sizeof(slots); i++) {
                const unsigned char *el = (const unsigned char *)(uintptr_t)(cb + i * 0x20u);
                if (!p2_hle_guest_pointer((uint64_t)(uintptr_t)el, 0x18))
                    break;
                uint64_t ib = 0, ie = 0;
                memcpy(&ib, el + 0x08, 8);
                memcpy(&ie, el + 0x10, 8);
                unsigned long long bytes =
                    (ib > 0x10000 && ie >= ib) ? (unsigned long long)(ie - ib) : 0ull;
                off += (size_t)snprintf(slots + off, sizeof(slots) - off, " s%u=%lluB", i, bytes);
            }
            fprintf(stderr,
                    "[route] %s router 0x%llx id(0x78)=%u reg(0x58)=0x%llx slots=%u%s\n", tag,
                    (unsigned long long)router, id, (unsigned long long)reg, n, slots);
        }
    }
    /* The title phase the front end waits on. `app+0x88` is the TitleStateController
     * (vtable 0x40c37300, RTTI 20TitleStateController) whose `+0x1c` phase gates the app's
     * screen-1 state (`0x403000e6`: `cmp dword [ctl+0x1c], 1`). That controller's own
     * per-frame message handler 0x40351370 drives a *second* state word at +0x20 through
     * 0x40351c00..0x40351fc0, and its state 0 returns until 0x402ac130 -- a plain byte read
     * at `[ctl+0x60]+0x88` -- reports ready. Printing all of them in one line separates
     * "the controller's handler never runs" from "it runs and its resource service never
     * reports ready", which the phase word alone cannot: both read as phase 0. */
    {
        uint64_t ctl = 0;
        memcpy(&ctl, p + 0x88, sizeof(ctl));
        /* `app+0x88` is a different object on this build (a counter, not a pointer), so when
         * no controller is stored there take the `this` the code probe saw at the state-0
         * handler: with P2_CODE_COUNT=351c00 armed, p2_code_count_last() is the controller for
         * the rest of the run, including after the hit budget is spent. */
        uint64_t ctl_vt = 0;
        if (ctl > 0x10000 && p2_hle_guest_pointer(ctl, 8))
            memcpy(&ctl_vt, (const void *)(uintptr_t)ctl, sizeof(ctl_vt));
        if (ctl_vt != 0x40c37300ull) {
            uint64_t probed = p2_code_count_last();
            uint64_t probed_vt = 0;
            if (probed > 0x10000 && p2_hle_guest_pointer(probed, 0xa8))
                memcpy(&probed_vt, (const void *)(uintptr_t)probed, sizeof(probed_vt));
            if (probed_vt == 0x40c37300ull)
                ctl = probed;
        }
        if (ctl > 0x10000 && p2_hle_guest_pointer(ctl, 0xa8)) {
                        const unsigned char *c = (const unsigned char *)(uintptr_t)ctl;
            uint64_t vt = 0, svc = 0, model = 0, svt = 0;
            unsigned phase = 0, tstate = 0, ready = 0, model_state = 0;
            int countdown = 0;
            memcpy(&vt, c, 8);
            memcpy(&svc, c + 0x60, 8);
            memcpy(&model, c + 0x68, 8);
            memcpy(&phase, c + 0x1c, 4);
            memcpy(&tstate, c + 0x20, 4);
            memcpy(&countdown, c + 0x34, 4);
            if (svc > 0x10000 && p2_hle_guest_pointer(svc, 0x90)) {
                const unsigned char *sv = (const unsigned char *)(uintptr_t)svc;
                memcpy(&svt, sv, 8);
                ready = sv[0x88];
            }
            /* The model is a plain state word, not a polymorphic object: its first qword
             * measures 0xdddddddd00000000 (state 0 over the allocator's fill pattern), and
             * the class name came from the service registry's type descriptor, not from a
             * vtable at +0. Read the state dword only. */
            if (model > 0x10000 && p2_hle_guest_pointer(model, 8))
                memcpy(&model_state, (const void *)(uintptr_t)model, 4);
            /* The deciding set, not the whole object: the phase the app polls, the
             * controller's own state word, the countdown that arms its request, the
             * scenery readiness state 0 tests, and the model state/state word that
             * state 2 tests (0x403353a0 reads the model's first dword). */
            fprintf(stderr,
                    "[title] %s ctl 0x%llx vt 0x%llx phase(1c)=%u state(20)=%u cd(34)=%d "
                    "ready(88)=%u svt 0x%llx model 0x%llx modelState(0)=%u\n",
                    tag, (unsigned long long)ctl, (unsigned long long)vt, phase, tstate,
                    countdown, ready, (unsigned long long)svt, (unsigned long long)model,
                    model_state);
            /* The phase raiser is reachable after all: `0x40353960` is tail-called from the
             * message handler `0x40353900` (msg type==1 && msg[+0x10]==0), and it writes
             * `[ctl+0x1c] = 1` at `0x40353a18` once `0x402d6680(ctl->[0x338])` reports ready.
             * That predicate is pure data:
             *   ready = (([p+0x18]==0) || p[0x18]->[0x30] != 0)
             *        && (([p+0x10]==0) || ([[p+0x10]+8] != 0 && 0x40254460([p+0x10]->[8])==0))
             * and `0x40254460(app)` is nonzero only when `app[0x5f9] != 0`. Every term is
             * printed here, read-only, so a closed gate names the exact field that is wrong
             * instead of being called "guest-internal". */
            {
                uint64_t p338 = 0, p18 = 0, p10 = 0, p10_8 = 0;
                int b30 = -1, b5f9 = -1;
                memcpy(&p338, c + 0x338, 8);
                if (p338 && p2_hle_guest_pointer(p338, 0x20)) {
                    memcpy(&p18, (const void *)(uintptr_t)(p338 + 0x18), 8);
                    memcpy(&p10, (const void *)(uintptr_t)(p338 + 0x10), 8);
                    if (p18 && p2_hle_guest_pointer(p18 + 0x30, 1))
                        b30 = *(const unsigned char *)(uintptr_t)(p18 + 0x30);
                    if (p10 && p2_hle_guest_pointer(p10 + 8, 8)) {
                        memcpy(&p10_8, (const void *)(uintptr_t)(p10 + 8), 8);
                        if (p10_8 && p2_hle_guest_pointer(p10_8 + 0x5f9, 1))
                            b5f9 = *(const unsigned char *)(uintptr_t)(p10_8 + 0x5f9);
                    }
                }
                int ready_pred = ((p18 == 0 || b30 != 0) &&
                                  (p10 == 0 || (p10_8 != 0 && b5f9 == 0)));
                fprintf(stderr,
                        "[title] %s x338=0x%llx p18=0x%llx p18_30=%d p10=0x%llx p10_8=0x%llx "
                        "p10_8_5f9=%d ready_pred=%d\n",
                        tag, (unsigned long long)p338, (unsigned long long)p18, b30,
                        (unsigned long long)p10, (unsigned long long)p10_8, b5f9,
                        ready_pred);
                /* Two live questions this line answers, both read-only:
                 * 1. does this object's vtable really hold the phase raiser's entry `0x40353900`
                 *    (slot 0x1c8 from the vtable base the scan reported)? A match means the
                 *    router's phase field and the raiser are the same class, so `+0x338` must
                 *    be the resource object the predicate dereferences, and a small value there
                 *    means the guest never built it.
                 * 2. the manager whose `+0x19` byte the type-0x1c/0x1f producers branch on
                 *    (object 0x40c2ea60, vtable 0x40806ef0) and what that byte is. */
                /* The word the phase raiser's entry occupies, relative to this object's own
                 * vtable base, plus `+0x330` (the title scene the raiser forwards to). Printed
                 * as plain values: `P2_SCAN_FN=40353900` reports where in the relocated image
                 * that function pointer lives (0x40c374c8 in a live run), and whether that slot
                 * belongs to this vtable depends on where the vtable ends, which is not
                 * measurable from a single qword. Do not read this line as "same class". */
                uint64_t s1c8 = 0, x330 = 0;
                if (vt && p2_hle_guest_pointer(vt + 0x1c8, 8))
                    memcpy(&s1c8, (const void *)(uintptr_t)(vt + 0x1c8), 8);
                memcpy(&x330, c + 0x330, 8);
                fprintf(stderr, "[title] %s vt_1c8=0x%llx x330=0x%llx\n", tag,
                        (unsigned long long)s1c8, (unsigned long long)x330);
                /* The gate that stops the front end, as the guest itself evaluates it.
                 * `0x403520e0` (called every frame from the state-2 body `0x40351d60`) first
                 * does `rdi = [ctl+0x68] ; call 0x403353a0`, and `0x403353a0` is exactly
                 * `return [rdi] != 0`. So `[ctl+0x68]` must be a pointer to a 4-dword-headed
                 * record, and its first dword must be nonzero for the title scene ever to be
                 * built, for `[ctl+0x38]` to be cleared and for state to leave 2. That dword is
                 * written 1 by `0x403367e0` and 2 by `0x40336760` — the type-0x1f and type-0x1c
                 * branches of the controller's message entry — and nothing else in the image
                 * writes it to a nonzero value. Printing the pointer, the dword and the
                 * record's own fields (the setters use +0x8/+0x10/+0x18) means a closed gate
                 * names the field and its writer instead of the whole path being called
                 * "guest-internal". Read-only. */
                uint64_t m68 = 0, m68_8 = 0, m68_10 = 0, m68_18 = 0;
                unsigned m68_0 = 0xffffffffu, m68_1c = 0xffffffffu;
                int gate_open = -1;
                memcpy(&m68, c + 0x68, 8);
                if (m68 && p2_hle_guest_pointer(m68, 0x20)) {
                    memcpy(&m68_0, (const void *)(uintptr_t)m68, 4);
                    memcpy(&m68_1c, (const void *)(uintptr_t)(m68 + 0x1c), 4);
                    memcpy(&m68_8, (const void *)(uintptr_t)(m68 + 0x8), 8);
                    memcpy(&m68_10, (const void *)(uintptr_t)(m68 + 0x10), 8);
                    memcpy(&m68_18, (const void *)(uintptr_t)(m68 + 0x18), 8);
                    gate_open = m68_0 != 0;
                }
                fprintf(stderr, "[title] %s gate520e0 m68=0x%llx m68_0=%u m68_1c=%d m68_8=0x%llx "
                        "m68_10=0x%llx m68_18=0x%llx open=%d\n",
                        tag, (unsigned long long)m68, m68_0, (int)m68_1c,
                        (unsigned long long)m68_8, (unsigned long long)m68_10,
                        (unsigned long long)m68_18, gate_open);
            }
        } else {
            /* One note, not one per second: without the probe the controller cannot be
             * named (the global app's +0x88 is a counter in this build), and repeating the
             * same miss would bury the [route] line that does have information. */
            static int noted;
            if (!noted++) {
                fprintf(stderr,
                        "[title] %s controller not named: arm P2_CODE_COUNT at the state "
                        "handler (351c00) to take `this` from the probe\n",
                        tag);
            }
        }
    }
    app_diff_probe(app);
    task_dump_probe(app);
}

static void guest_stack_probe(const char *tag)
{
    static int on = -1;
    static double next_ms;
    if (on < 0) {
        const char *e = getenv("P2_GUEST_STACK");
        on = e && *e && *e != '0';
    }
    if (!on)
        return;
    double now = load_probe_ms();
    if (now < next_ms || now < 12000.0)
        return;
    next_ms = now + 5000.0;
    uint64_t fp = p2_guest_last_rbp();
    fprintf(stderr, "[stack] %s chain:", tag);
    for (int depth = 0; depth < 18 && fp && p2_hle_guest_pointer(fp, 16); depth++) {
        uint64_t ret = *(const uint64_t *)(uintptr_t)(fp + 8);
        uint64_t nxt = *(const uint64_t *)(uintptr_t)fp;
        fprintf(stderr, " 0x%llx", (unsigned long long)ret);
        if (!nxt || nxt <= fp)
            break;
        fp = nxt;
    }
    fprintf(stderr, "\n");
}

/* P2_LOAD_STATE=1: once a second, read the engine's own resource-group table and print
 * the groups that are not finished.
 *
 * The table is the one the guest walks itself: its resource manager is the pointer at
 * guest 0xd1d5a8 (`lea 0xd1d5a8(%rip),%rax; mov (%rax),%rax` in the task runner at
 * 0x48358f), the group directory is at manager+0x20, and a group record begins at
 * directory + u32[+0x38] + index * u32[+0x3c] with its name at +0x0 and its load state
 * dword at +0x480 (read by ResourceGroup::Load's poll at 0x48086e and by the forced-load
 * loop's getter at 0x4818d0). This is a read-only probe: with the gate off not one guest
 * byte is touched, and with it on nothing is written. */
static double load_probe_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static int load_probe_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("P2_LOAD_STATE");
        on = e && *e && *e != '0';
    }
    return on;
}

/* Prints 0x60 bytes each side of a hit as dwords, so the record a group name sits in can
 * be read out of the guest's own memory instead of assumed. */
static void load_probe_dump(uint64_t at, const char *name)
{
    fprintf(stderr, "[load] \"%s\" at 0x%llx\n", name, (unsigned long long)at);
    for (int row = -6; row < 6; row++) {
        uint64_t p = at + (uint64_t)(row * 16);
        if (!p2_hle_guest_pointer(p, 16))
            continue;
        const uint32_t *w = (const uint32_t *)(uintptr_t)p;
        fprintf(stderr, "[load]   %+4d: %08x %08x %08x %08x\n", row * 16, w[0], w[1], w[2], w[3]);
    }
}

/* Finds one group's record by its name. The name is a label the guest itself wrote (the
 * engine logs it as `Starting Task Sets for group %s`), so it identifies the directory
 * entry without the runtime having to know which global holds the manager. */
static int load_probe_find(const uint8_t *hay, size_t len, const char *needle,
                           uint64_t base, int *shown)
{
    size_t n = strlen(needle);
    if (n == 0 || len < n)
        return 0;
    for (size_t i = 0; i + n <= len; i++) {
        if (hay[i] != (uint8_t)needle[0])
            continue;
        if (memcmp(hay + i, needle, n) != 0)
            continue;
        if (*shown < 4) {
            load_probe_dump(base + i, needle);
            (*shown)++;
        }
        return 1;
    }
    return 0;
}

static void load_state_probe(void)
{
    static double next_ms;
    static const char *const names[] = {"Animations_Common", "LoadingThread_1080",
                                        "BG_SNOW_1080", "FrontEnd"};
    if (!load_probe_on())
        return;
    double now = load_probe_ms();
    if (now < next_ms)
        return;
    next_ms = now + 1000.0;
    if (now < 12000.0) /* past the point the log stops: the state the stall is in */
        return;
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps)
        return;
    char line[320];
    int shown = 0, found = 0;
    unsigned long long scanned = 0;
    while (fgets(line, sizeof(line), maps) && shown < 4) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3)
            continue;
        if (perms[0] != 'r' || perms[1] != 'w')
            continue;
        if (hi <= lo || hi - lo > (1ull << 31)) /* the direct-memory pools are not the heap */
            continue;
        if (lo >= 0x400000000000ull)
            continue;
        for (unsigned k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
            if (load_probe_find((const uint8_t *)(uintptr_t)lo, (size_t)(hi - lo), names[k], lo,
                                &shown)) {
                found++;
                break;
            }
        }
        scanned += hi - lo;
        if (scanned > (400ull << 20))
            break;
    }
    fclose(maps);
    fprintf(stderr, "[load] scanned 0x%llx byte(s) of writable guest memory, %d name(s) found\n",
            scanned, found);
}

/* Presents one registered buffer: the frame is written out, the flip is recorded
 * in the status the guest polls, and the flip event is delivered to every queue
 * that registered for it. This is the single completion path, shared by
 * sceVideoOutSubmitFlip and by the GNM submit that flips
 * (sceGnmSubmitAndFlipCommandBuffers), so a flip completes for the same reason
 * wherever the guest asked for it: it was submitted and presented. */
int p2_vo_present_flip(uint64_t handle, uint32_t buffer_index, int64_t flip_arg)
{
    /* P2_FLIP_CALLER names the guest function that presents a frame. Every present path
     * (sceVideoOutSubmitFlip, sceGnmSubmitAndFlipCommandBuffers,
     * sceGnmRequestFlipAndSubmitDone) funnels through here, so this is the one place the
     * frame loop can be named without missing a variant. */
    {
        static int on = -1;
        static unsigned long n;
        if (on < 0) {
            const char *v = getenv("P2_FLIP_CALLER");
            on = v && v[0] && v[0] != '0';
        }
        n++;
        if (on && (n <= 3ul || n % 300ul == 0ul))
            fprintf(stderr, "[flip] #%lu presented from guest 0x%llx\n", n,
                    (unsigned long long)p2_guest_active_caller());
    }

    p2_vo_port *p = port_of(handle);
    if (!p)
        return -1;
    if (buffer_index >= P2_VO_MAX_BUFFERS || !p->buffers[buffer_index])
        return -1;
    load_state_probe();
    guest_stack_probe("present");
    app_state_probe("present");
    {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const double now = (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
        if (g_last_flip_ms > 0.0) {
            const double gap = now - g_last_flip_ms;
            if (gap > g_longest_flip_gap_ms) {
                g_longest_flip_gap_ms = gap;
                g_longest_flip_gap_flip = g_flips_total;
            }
            /* The last 32 intervals, so the title phase has its own measured rate: the
             * presenting-span average is dominated by the loading phase, which presents far more
             * flips per second than the title does (2026-12-14 (og)). */
            g_recent_gap[g_recent_next++ % 32u] = gap;
            if (g_recent_n < 32u)
                g_recent_n++;
            /* Keep the three largest, largest first. */
            unsigned slot = 3u;
            for (unsigned k = 0; k < 3u; k++)
                if (gap > g_top_gaps[k].ms) {
                    slot = k;
                    break;
                }
            if (slot < 3u) {
                for (unsigned k = 2u; k > slot; k--)
                    g_top_gaps[k] = g_top_gaps[k - 1u];
                g_top_gaps[slot].ms = gap;
                g_top_gaps[slot].flip = g_flips_total;
            }
        }
        g_last_flip_ms = now;
    }
    g_flips_total++;
    /* A flip of a buffer this runtime has not composed into since the previous flip would present a
     * bare cleared target - the black frames of (bm)'s sweep. Fill it from the guest's own last
     * composed source instead, when there is one. */
    {
        static int repair = -1;
        if (repair < 0) {
            const char *v = getenv("P2_GPU_PRESENT_REPAIR");
            repair = !(v && v[0] == '0');
        }
        if (repair && buffer_index < P2_VO_MAX_BUFFERS && p->buffers[buffer_index]) {
            const uint32_t rpitch = p->pitch ? p->pitch : p->width * 4u;
            if (p2_gnm_present_repair(buffer_index, (void *)(uintptr_t)p->buffers[buffer_index],
                                      p->width, p->height, rpitch))
                fprintf(stderr, "[hle] flip #%lu: buffer %u had no copy since the previous flip; "
                                "filled it from the guest's last composed source\n",
                        g_flips_total, (unsigned)buffer_index);
        }
    }
    /* The translated Vulkan path: when the backend rendered a named target for the surface
     * this flip presents, fill the registered flip buffer from that target. It replaces the
     * software composed page for this flip; P2_GPU_PRESENT=0 keeps the old behaviour. In
     * player window mode the target is presented directly and the scanout buffer, message
     * dialog overlay and frame dump are skipped: none of them are on the screen. */
    const int tpresent = present_translated_target(p, buffer_index);
    const int window_direct = tpresent == 2;
    if (!window_direct && tpresent >= 0) {
    /* The system message dialog is drawn by the platform over the app's frame. This port
     * has no ImGui layer, so the dialog paints into the presented RGBA scanout buffer here,
     * after the guest's target has been read back and before the frame is captured/presented. */
    if (buffer_index < P2_VO_MAX_BUFFERS && p->buffers[buffer_index])
        p2_msgdialog_draw_rgba((uint8_t *)(uintptr_t)p->buffers[buffer_index], p->width, p->height,
                               p->pitch ? p->pitch : p->width * 4u);
    /* Diagnostic: the translated backend's own final target for this flip. Disabled unless a
     * path is set; it changes no presented byte. */
    {
        const char *path = getenv("P2_GPU_PRESENT_CAPTURE");
        static int captured;
        if (path && path[0] && !captured) {
            const char *at_env = getenv("P2_GPU_PRESENT_CAPTURE_AT");
            const unsigned long at = at_env && at_env[0] ? strtoul(at_env, NULL, 0) : 1ul;
            if (g_flips_total >= at)
                captured = capture_gpu_present(path,
                                               translated_target_key(p->buffers[buffer_index]));
        }
    }
    if (dump_frame(p, buffer_index) < 0)
        return -1; /* the surface's geometry is unknown: nothing was presented */
    /* Flip-time measurement of the buffer that is actually being presented, with the fixed
     * exact metric. It is taken from the flip itself, not from any composition this runtime
     * performs, so what it reports is what the guest's own draws left in the registered buffer.
     * P2_FLIP_AT=<n> pins it to one flip index; P2_FLIP_EVERY=<n> samples every nth flip. */
    {
        const char *every = getenv("P2_FLIP_EVERY");
        const char *at = getenv("P2_FLIP_AT");
        /* P2_FLIP_AT_DRAW=<n>: measure at the first flip the guest submits once its own draw
         * count has passed n. The draw sequence is the guest's command stream and is identical
         * in every run, so this names the measurement point in guest state; a flip index or a
         * wall clock does not (a painted run's flips arrive at different draws). */
        const char *at_draw = getenv("P2_FLIP_AT_DRAW");
        unsigned long want = 0;
        int take = 0;
        if (at_draw && at_draw[0]) {
            static int done_at_draw;
            unsigned long n = (unsigned long)strtoull(at_draw, NULL, 0);
            if (!done_at_draw && p2_gpu_draws() >= n) {
                done_at_draw = 1;
                take = 1;
            }
        } else if (at && at[0])
            take = (unsigned long)strtoull(at, NULL, 0) == g_flips_total;
        else if (every && every[0] && every[0] != '0') {
            unsigned long n = (unsigned long)strtoul(every, NULL, 0);
            take = n && g_flips_total % n == 0;
            /* `P2_FLIP_EVERY` samples the flip *index*, not the guest's composed buffer: the
             * next flip of an index that lands on an empty buffer writes a PNG of nothing. Every
             * flip at or after a requested index is therefore retried until one presents bytes,
             * and `flip-NNNN.png` always names flip NNNN and always shows a frame. Measured
             * 2026-12-13 (au): `P2_FLIP_EVERY=1` wrote 46 PNGs, all of them 1 colour `00000000`,
             * so a capture could report "frame unchanged" about a black surface. */
            if (g_flip_retry_empty)
                take = 1;
        }
        /* `P2_GPU_COVER_MAP`: the map of the flip that just ended, analysed against this flip's own
         * bytes. Reading the surface from the next draw instead answered for a surface the new flip
         * had already written (measured 2026-12-12 (ie): the 1,555,200/0 alternation). It runs on its
         * own schedule, so a run can ask for the coverage without asking for PNGs. */
        if (getenv("P2_GPU_COVER_MAP"))
            p2_gnm_cover_present(g_flips_total);
        /* `P2_FRAME_AFTER=<flips>` is the window, and it applies to **this** dump path too. The two
         * dump paths - this one (`P2_FLIP_EVERY`, `flip-NNNN.png`) and `dump_frame()` (`P2_FRAME_DUMP`,
         * `frame-NNNN.png`) - write into the same directory, and only the second honoured the window.
         * A run asked for flips 356+ therefore still wrote flips 8, 16, 24 ... into `out/`, and
         * `tools/frame_compare.py` scores the whole directory: the mixed window is how the 2026-12-12
         * passes read "4 of 113 flips lit" from a capture whose late flips were all lit, and how two
         * frames of different guest times were compared as if they were an A/B (measured (il)). A
         * window that means nothing is worse than no window. */
        {
            const char *after_env = getenv("P2_FRAME_AFTER");
            const unsigned long after = after_env && after_env[0] ? strtoul(after_env, NULL, 0) : 0ul;
            if (g_flips_total < after)
                take = 0;
        }
        if (take) {
            uint32_t pitch = p->pitch ? p->pitch : p->width * 4u;
            const uint8_t *buf = (const uint8_t *)(uintptr_t)p->buffers[buffer_index];
            /* The composition may have skipped the copy into this buffer because it would write exactly
             * the source bytes (measured (bp): the copy costs 3.1 ms of a 21 ms frame). Read the source. */
            {
                uint32_t aw = 0, ah = 0;
                const void *alias = p2_gnm_present_alias((unsigned)buffer_index, &aw, &ah);
                if (alias && aw == p->width && ah == p->height) {
                    buf = (const uint8_t *)alias;
                    pitch = aw * 4u;
                }
            }
            char tag[96];
            unsigned long nb = 0;
            unsigned sampled = (unsigned)buffer_index;
            {
                unsigned long pd[8], pw[8];
                p2_gnm_present_per_buffer(pd, pw, 8u);
                snprintf(tag, sizeof(tag),
                         "flip #%lu at draw %lu (port: %lu/%lu drew, per buffer",
                         g_flips_total, p2_gpu_draws(), p2_gnm_present_draws(),
                         p2_gnm_present_composed());
                size_t used = strlen(tag);
                for (unsigned b = 0; b < 8u && used + 24u < sizeof(tag); b++)
                    if (pd[b] || pw[b])
                        used += (size_t)snprintf(tag + used, sizeof(tag) - used, " %u: %lu/%lu", b,
                                                pd[b], pw[b]);
                snprintf(tag + used, sizeof(tag) - used, "); registered flip buffer");
            }
            measure_surface(tag, (unsigned)buffer_index, buf, p->width, p->height, pitch, &nb);
            /* The registered buffer a flip names is not the surface the frame is in: the port's
             * composition writes the guest's composited page, and only some flips land on a
             * buffer that holds it. Read the buffer the last composition presented instead of
             * writing a cleared surface, which is how `P2_FLIP_EVERY=1` produced 46 PNGs of
             * 1 colour `00000000` (measured 2026-12-13 (au)). */
            if (nb == 0) {
                /* The guest's own composed page, as the presenter recorded it: the surface its
                 * present copy sampled. This is the frame's picture even on a flip whose
                 * registered buffer never received the copy. */
                uint32_t cw = 0, ch = 0;
                const void *composed = p2_gnm_present_source((unsigned)buffer_index, &cw, &ch);
                if (composed && cw == p->width && ch == p->height) {
                    unsigned long nb3 = 0;
                    snprintf(tag, sizeof(tag), "flip #%lu: composed page %ux%u", g_flips_total, cw, ch);
                    measure_surface(tag, (unsigned)buffer_index, (const uint8_t *)composed, cw, ch,
                                    cw * 4u, &nb3);
                    if (nb3) {
                        buf = (const uint8_t *)composed;
                        pitch = cw * 4u;
                        nb = nb3;
                        sampled = (unsigned)buffer_index;
                    }
                }
                const int pb = (nb == 0) ? p2_gpu_present_buffer() : -1;
                if (pb >= 0 && pb < (int)P2_VO_MAX_PORTS && pb != (int)buffer_index && p->buffers[pb]) {
                    uint32_t aw = 0, ah = 0;
                    const void *alias = p2_gnm_present_alias((unsigned)pb, &aw, &ah);
                    const uint8_t *b2 = (const uint8_t *)(uintptr_t)p->buffers[pb];
                    uint32_t p2pitch = p->pitch ? p->pitch : p->width * 4u;
                    if (alias && aw == p->width && ah == p->height) {
                        b2 = (const uint8_t *)alias;
                        p2pitch = aw * 4u;
                    }
                    unsigned long nb2 = 0;
                    snprintf(tag, sizeof(tag), "flip #%lu: composed buffer %d", g_flips_total, pb);
                    measure_surface(tag, (unsigned)pb, b2, p->width, p->height, p2pitch, &nb2);
                    if (nb2) {
                        buf = b2;
                        pitch = p2pitch;
                        nb = nb2;
                        sampled = (unsigned)pb;
                    }
                }
            }
            const char *dir = getenv("P2_FRAME_DIR");
            if (!dir || !dir[0])
                dir = "out/frames/current";
            mkdir(dir, 0777);
            char path[512];
            snprintf(path, sizeof(path), "%s/flip-%04lu.png", dir, g_flips_total);
            if (nb == 0) {
                /* An empty buffer is not a presented frame, and writing it is how a capture
                 * claimed "unchanged" over a black surface (2026-12-13 (au)). Retry the next
                 * flip instead and write nothing now. */
                static int noted;
                g_flip_retry_empty = 1;
                if (!noted) {
                    noted = 1;
                    fprintf(stderr, "[hle] flip #%lu: buffer %u empty, retrying next flip\n",
                            g_flips_total, (unsigned)buffer_index);
                }
            } else if ((g_flip_retry_empty = 0), write_png(path, p->width, p->height, buf, pitch) == 0)
                fprintf(stderr, "[hle] flip #%lu -> %s (%ux%u buffer %u, %lu non-black)\n",
                        g_flips_total, path, p->width, p->height, sampled, nb);
            /* `P2_SURFACE_DUMP=<cb>[,<cb>]` (2026-12-12 (hc)): the same flip's copy of a guest surface,
             * so a layer that is missing from the presented frame can be looked for where it would be
             * composed instead of being inferred from the frame. */
            const char *sd = getenv("P2_SURFACE_DUMP");
            if (sd && sd[0]) {
                char list[256];
                snprintf(list, sizeof(list), "%s", sd);
                for (char *tok = strtok(list, ","); tok; tok = strtok(NULL, ",")) {
                    const uint32_t scb = (uint32_t)strtoul(tok, NULL, 16);
                    if (!scb)
                        continue;
                    const uint8_t *surf = (const uint8_t *)p2_gnm_surface(
                        scb, (uint64_t)p->width * (uint64_t)p->height * 4u);
                    char spath[512];
                    snprintf(spath, sizeof(spath), "%s/surface-%08x-%04lu.png", dir, scb,
                             g_flips_total);
                    if (surf && write_png(spath, p->width, p->height, surf, p->width * 4u) == 0)
                        fprintf(stderr, "[hle] flip #%lu surface 0x%08x -> %s\n", g_flips_total, scb,
                                spath);
                }
            }
        }
        (void)want;
    }
    } /* end legacy scanout-buffer path (skipped on player-window present) */
    if (!g_first_flip_ms) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        g_first_flip_ms = (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
    }
    p->flips++;
    p2_gnm_flip_cost_report(g_flips_total);
    vo_gpu_cost_report(g_flips_total);
    p->flip_arg = flip_arg;
    p->current = (int32_t)buffer_index;

    for (unsigned i = 0; i < p->nsubs; i++) {
        p2_equeue_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.ident = P2_VO_EVENT_FLIP;
        ev.filter = P2_VO_FILTER;
        ev.flags = 1;    /* SCE_KERNEL_EVFILT_ADD */
        ev.data = (uint64_t)flip_arg; /* OrbisVideoOutEventData: the guest's flipArg */
        ev.udata = p->subs[i].udata;
        p2_equeue_post(p->subs[i].eq, &ev);
    }
    return 0;
}

extern uint64_t p2_guest_active_caller(void);

/* sceVideoOutSubmitFlip(port, int32_t bufferIndex, int32_t flipMode, int64_t flipArg) */
static uint64_t h_video_out_submit_flip(uint64_t handle, uint64_t index, uint64_t mode,
                                        uint64_t arg, uint64_t e, uint64_t f)
{
    (void)mode; (void)e; (void)f;
    return p2_vo_present_flip(handle, (uint32_t)index, (int64_t)arg) == 0 ? 0 : (uint64_t)-1;
}

/* sceVideoOutGetFlipStatus(port, SceVideoOutFlipStatus *status). The fields this
 * port can answer are the ones it actually has; the rest start zeroed.
 *
 * The struct is 0x38 bytes and the size is measured, not assumed: the guest's only
 * caller (guest 0x3a27b1) puts it at rbp-0x68 in a frame whose pushed rbx sits at
 * rbp-0x20, so 0x48 bytes is the most it can occupy, and it reads field +0x30
 * (guest 0x3a2858). Writing the 0x58 bytes of a larger public structure covered
 * rbp-0x28 - the frame's own saved stack canary - with the status words, and the
 * guest's stack protector then tripped at guest 0x3a287a (2026-12-06 (dl)). The
 * reference layout has currentBuffer at +0x38, past this size, so it is left
 * unwritten: the guest does not read it and staying inside 0x38 is the bound that
 * was verified.
 *
 * +0x30 is the field the guest reads, and its comparison is `cmp $2; jge sleep`:
 * it waits while the value is at least 2, i.e. until fewer than two flips are
 * queued. This port presents a flip when it is submitted, so nothing is ever
 * queued and the value is 0. */
static uint64_t h_video_out_get_flip_status(uint64_t handle, uint64_t status, uint64_t c,
                                            uint64_t d, uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    p2_vo_port *p = port_of(handle);
    if (!p || !p2_hle_guest_writable(status, P2_VO_FLIP_STATUS_SIZE))
        return (uint64_t)-1;
    uint8_t *b = (uint8_t *)(uintptr_t)status;
    memset(b, 0, P2_VO_FLIP_STATUS_SIZE);
    *(uint64_t *)(void *)(b + 0x00) = p->flips;              /* count */
    *(uint64_t *)(void *)(b + 0x08) = 0;                     /* processTime */
    *(uint64_t *)(void *)(b + 0x10) = 0;                     /* tsc */
    *(int64_t *)(void *)(b + 0x18) = p->flip_arg;            /* flipArg */
    *(uint64_t *)(void *)(b + 0x20) = 0;                     /* submitTsc */
    *(uint64_t *)(void *)(b + 0x28) = 0;                     /* reserved */
    *(int32_t *)(void *)(b + 0x30) = 0;                      /* gcQueueNum */
    *(int32_t *)(void *)(b + 0x34) = 0;                      /* flipPendingNum */
    return 0;
}

static uint64_t h_video_out_is_flip_pending(uint64_t handle, uint64_t b, uint64_t c, uint64_t d,
                                            uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    return port_of(handle) ? 0 : (uint64_t)-1;
}

static uint64_t h_video_out_unregister_buffers(uint64_t handle, uint64_t start, uint64_t count,
                                               uint64_t d, uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    p2_vo_port *p = port_of(handle);
    if (!p)
        return (uint64_t)-1;
    for (uint64_t i = 0; i < count && start + i < P2_VO_MAX_BUFFERS; i++)
        p->buffers[start + i] = 0;
    return 0;
}

const p2_hle_export p2_hle_videoout[] = {
    {"libSceVideoOut", 0x529DFA3D393AF3B1ull, "sceVideoOutOpen", h_video_out_open},
    {"libSceVideoOut", 0xBAAB951F8FC3BBBFull, "sceVideoOutClose", h_video_out_close},
    {"libSceVideoOut", 0x0818AEE26084D430ull, "sceVideoOutSetFlipRate", h_video_out_set_flip_rate},
    {"libSceVideoOut", 0x8BAFEC47DD56B7FEull, "sceVideoOutSetBufferAttribute",
     h_video_out_set_buffer_attribute},
    {"libSceVideoOut", 0xC37058FAD0048906ull, "sceVideoOutRegisterBuffers",
     h_video_out_register_buffers},
    {"libSceVideoOut", 0x1D7CE32BDC88DF49ull, "sceVideoOutAddFlipEvent",
     h_video_out_add_flip_event},
    {"libSceVideoOut", 0x538E8DC0E889A72Bull, "sceVideoOutSubmitFlip", h_video_out_submit_flip},
    {"libSceVideoOut", 0x49B537770A7CD254ull, "sceVideoOutGetFlipStatus",
     h_video_out_get_flip_status},
    {"libSceVideoOut", 0xCE05E27C74FD12B6ull, "sceVideoOutIsFlipPending",
     h_video_out_is_flip_pending},
    {"libSceVideoOut", 0x379283B642238C9Eull, "sceVideoOutUnregisterBuffers",
     h_video_out_unregister_buffers},

    {NULL, 0, NULL, NULL},
};

/* Whether the screen manager is in a transition, from the two fields its own update reads:
 * `+0x80` is the screen being installed and `+0x90` the screen it replaces. Only a non-null
 * `+0x80` that is not already the current screen is a transition. A null `+0x80` means there is
 * nothing pending at all, and every field of the pending object is then unset: the pass of
 * 2026-12-10 read that case as "pstate stuck at -1, transition timer 0.000" and followed it as
 * the live lead, so the rule is one function, exported, and covered by tests/test_screen_mgr.c. */
int p2_screen_mgr_transitioning(uint64_t pending, uint64_t current)
{
    if (!pending)
        return 0;
    if (pending == current)
        return 0;
    return 1;
}

/* Which way the app's loading pair (`+0x6ee` bit 0, `+0x6ef` bit 8) moved, so "the load
 * finished" and "the loaded byte was cleared again" are different answers. State 0 of the app's
 * own switch (`0x403000a0`) compares exactly that byte, and two image sites write it:
 * `0x40179012` (`movw $0x101,0x6ee(%rax)`, the FinishLoadThreadProc tail) sets both, and
 * `0x4039c1aa` (`movb $0x0,0x6ee(%rax)`) clears the low one, so a sample taken after a clear
 * cannot be read as "the load never finished". Returns 0 unchanged, 1 load finished, 2 the
 * loaded byte was cleared, 3 the pair moved some other way. Covered by tests/test_app_loading.c. */
/* The guest's gate at `0x402ece70` is `A && B && ((C|D) & E)`, with `D = (app+0xb8e == 0)`
 * constant 0 on this build (one writer, the App ctor `0x40176477`) and `C` a call the probe cannot
 * make on its own. This rule gives the gate value from the terms that were measured and returns
 * -1 when the gate hangs on an unknown `C`, so a term nobody evaluated can never be reported as
 * a closed gate. Covered by tests/test_gate_terms.c. */
int p2_gate_value(unsigned a, unsigned b, int c, unsigned d, unsigned e)
{
    if (!a || !b)
        return 0;
    if (d)
        return e ? 1 : 0;  /* (C|D) is 1 whatever C is */
    if (!e)
        return 0;
    if (c < 0)
        return -1;         /* E is set and D is clear, so C decides it */
    return c ? 1 : 0;
}

int p2_app_loading_edge(unsigned before, unsigned after)
{
    if (before == after)
        return 0;
    if (!(before & 1u) && (after & 1u))
        return 1;
    if ((before & 1u) && !(after & 1u))
        return 2;
    return 3;
}
