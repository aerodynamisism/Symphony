/* libSceGnmDriver: the graphics driver's front end, and the completion it hands
 * back to the queue.
 *
 * Measured on this guest: sceGnmAddEqEvent (guest 0x3a0f3d) binds completion ident
 * 0x40 to the queue sceKernelCreateEqueue just returned, and sceGnmSubmitDone
 * (guest 0x481910) closes each submission the engine makes. The two are one
 * mechanism: a real GPU writes the label/event the guest named and the kernel
 * reports that ident on the queue, which is what the display wait at guest
 * 0x3a2801 blocks for.
 *
 * This runtime has no GPU, so a submission has nothing to execute. What it does
 * have is the guest's own statement that the submission is closed: on
 * sceGnmSubmitDone the submission is retired (there is nothing left in it) and the
 * ident the guest registered is delivered to the queue, through the same
 * p2_equeue_post path VideoOut uses. A queue therefore only ever reports a
 * completion the guest itself produced by closing a submission; no counter, timer
 * or retry invents one.
 *
 * The submitted bytes are also handed to the Vulkan backend (`gpu/`) when
 * P2_GPU_BACKEND=1: `gnm_gpu_submit()` resolves each buffer the guest named and
 * calls p2_gpu_submit_resolved() with this file's GPU-address resolver, so the
 * guest's own PM4 bytes (SET_SH_REG V#/T#, SET_RESOURCES T#, DRAW_INDEX_AUTO) are the
 * bytes decoded. Without the variable the submission is retired exactly as before.
 */
#include "runtime/modules.h"

#ifdef P2_HAVE_GPU
#include "p2gpu.h"
#endif

#include <fcntl.h>
#include <unistd.h>
#include "boot/boot.h"
#include <sched.h>
#include <dirent.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif
#include <time.h>
#include <sys/stat.h>

/* Exported for the compose test: the stage's two colour rules (pass na). */
int p2_unit_has_aperture(uint32_t unit);

/* The guest's clip rectangle (see `p2_clip_fold()`): the enum, the rectangle and the reader are
 * declared here because the quad path uses them and their definitions live with the composition. */
enum { P2_CLIP_NONE = 0, P2_CLIP_APPLY = 1, P2_CLIP_EMPTY = 2 };
struct p2_rect {
    int x0, y0, x1, y1;
};
static int p2_draw_clip(struct p2_rect *out);
uint64_t p2_unit_byte_address(uint32_t unit);
/* The guest's 256-byte-unit GPU bases carry the peer aperture in bit 32 of the shifted value, and its
 * pools are addressed by the low 32 bits (measured (nc): 0x01e71380 -> 0x1e7138000 -> 0xe7138000, the
 * host page 0x6001e7138000 that holds the atlas; 0x01fc7680 -> 0xfc768000, the flip buffer's host).
 * Exported so a test pins the arithmetic. */
int p2_unit_has_aperture(uint32_t unit)
{
    return (((uint64_t)unit << 8) & 0x100000000ull) != 0ull;
}

uint64_t p2_unit_byte_address(uint32_t unit)
{
    return (uint64_t)(uint32_t)((uint64_t)unit << 8);
}

int p2_compose_route(uint32_t tex_base, uint32_t color_base, int covers, int have_uv, float u0,
                     float v0, float u1, float v1);
int p2_same_surface(uint32_t tex_base, uint32_t color_base);
int p2_tint_times_sample(float out[4], const float sample[4], const float tint[4]);

#define P2_GNM_EQ_MAX 8

/* The (queue, ident) pairs sceGnmAddEqEvent registered, in registration order. */
static struct {
    uint64_t eq;
    uint64_t id;
    uint64_t udata;
} g_eq[P2_GNM_EQ_MAX];
static unsigned g_eq_count;
static pthread_mutex_t g_eq_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned long g_submit_done_calls;

static int gnm_log(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("P2_GNM_LOG");
        if (!v)
            v = getenv("P2_TRIE_DBG");
        enabled = v && v[0] && v[0] != '0';
    }
    return enabled;
}

/* sceGnmAddEqEvent(OrbisKernelEqueue eq, uint64_t id, void *udata) -> 0 or error.
 * The subscription is recorded twice on purpose: on the queue (so the wait can
 * match the ident) and here (so SubmitDone knows what to deliver and with which
 * udata the guest asked for it). */
static uint64_t h_gnm_add_eq_event(uint64_t eq, uint64_t id, uint64_t udata, uint64_t d, uint64_t e,
                                   uint64_t f)
{
    (void)d; (void)e; (void)f;
    if (!p2_equeue_subscribe(eq, id)) {
        if (gnm_log())
            fprintf(stderr, "[gnm] sceGnmAddEqEvent: queue 0x%llx is not one this runtime created\n",
                    (unsigned long long)eq);
        return (uint64_t)-1;
    }
    pthread_mutex_lock(&g_eq_lock);
    if (g_eq_count < P2_GNM_EQ_MAX) {
        g_eq[g_eq_count].eq = eq;
        g_eq[g_eq_count].id = id;
        g_eq[g_eq_count].udata = udata;
        g_eq_count++;
    }
    pthread_mutex_unlock(&g_eq_lock);
    if (gnm_log())
        fprintf(stderr, "[gnm] sceGnmAddEqEvent(queue 0x%llx, id 0x%llx) registered\n",
                (unsigned long long)eq, (unsigned long long)id);
    return 0;
}

/* sceGnmSubmitDone(): the guest closing the submission it made. Nothing in it can
 * execute here (no command buffer is decoded), so the submission is retired and
 * the ident the guest registered is delivered: this is the completion a GPU would
 * have produced, announced at the point the guest itself declares the work done. */
static uint64_t h_gnm_submit_done(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                  uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    unsigned long n = ++g_submit_done_calls;
    unsigned delivered = 0;
    pthread_mutex_lock(&g_eq_lock);
    unsigned count = g_eq_count;
    uint64_t eqs[P2_GNM_EQ_MAX], ids[P2_GNM_EQ_MAX], ud[P2_GNM_EQ_MAX];
    for (unsigned i = 0; i < count; i++) {
        eqs[i] = g_eq[i].eq;
        ids[i] = g_eq[i].id;
        ud[i] = g_eq[i].udata;
    }
    pthread_mutex_unlock(&g_eq_lock);

    for (unsigned i = 0; i < count; i++) {
        p2_equeue_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.ident = ids[i];
        ev.filter = -14; /* SCE_KERNEL_EVFILT_GRAPHICS */
        ev.flags = 1;    /* SCE_KERNEL_EVFILT_ADD */
        ev.data = n;     /* the guest can tell one completion from the next */
        ev.udata = ud[i];
        if (p2_equeue_post(eqs[i], &ev))
            delivered++;
    }
    if (gnm_log() && (n <= 4 || n % 4096 == 0))
        fprintf(stderr, "[gnm] sceGnmSubmitDone #%lu: %u queue(s) notified of ident(s) %u\n", n,
                delivered, count);
    return 0;
}

/* Decodes the PM4 packet stream of one submitted command buffer: packet type,
 * count and opcode for every packet (opcode names from the GCN PM4 IT table the
 * vendored GCN headers carry), a histogram per opcode, and the first packets' raw
 * words. This is the measurement any "the commands are not executed" report needs,
 * and the input a decoder would work from. */
static const char *gnm_it_name(unsigned op)
{
    switch (op) {
    case 0x10: return "IT_NOP";
    case 0x11: return "IT_SET_BASE";
    case 0x12: return "IT_CLEAR_STATE";
    case 0x13: return "IT_INDEX_BUFFER_SIZE";
    case 0x15: return "IT_DISPATCH_DIRECT";
    case 0x16: return "IT_DISPATCH_INDIRECT";
    case 0x1D: return "IT_ATOMIC_GDS";
    case 0x1E: return "IT_ATOMIC";
    case 0x1F: return "IT_OCCLUSION_QUERY";
    case 0x20: return "IT_SET_PREDICATION";
    case 0x21: return "IT_REG_RMW";
    case 0x22: return "IT_COND_EXEC";
    case 0x24: return "IT_DRAW_INDIRECT";
    case 0x25: return "IT_DRAW_INDEX_INDIRECT";
    case 0x26: return "IT_INDEX_BASE";
    case 0x27: return "IT_DRAW_INDEX_2";
    case 0x28: return "IT_CONTEXT_CONTROL";
    case 0x2A: return "IT_INDEX_TYPE";
    case 0x2D: return "IT_DRAW_INDEX_AUTO";
    case 0x2F: return "IT_NUM_INSTANCES";
    case 0x30: return "IT_DRAW_INDEX_MULTI_AUTO";
    case 0x33: return "IT_INDIRECT_BUFFER_CNST";
    case 0x35: return "IT_DRAW_INDEX_OFFSET_2";
    case 0x36: return "IT_DRAW_PREAMBLE";
    case 0x37: return "IT_WRITE_DATA";
    case 0x3C: return "IT_WAIT_REG_MEM";
    case 0x3F: return "IT_INDIRECT_BUFFER";
    case 0x40: return "IT_COPY_DATA";
    case 0x41: return "IT_CP_DMA";
    case 0x43: return "IT_SURFACE_SYNC";
    case 0x46: return "IT_EVENT_WRITE";
    case 0x47: return "IT_EVENT_WRITE_EOP";
    case 0x48: return "IT_EVENT_WRITE_EOS";
    case 0x49: return "IT_RELEASE_MEM";
    case 0x4A: return "IT_PREAMBLE_CNTL";
    case 0x50: return "IT_DMA_DATA";
    case 0x58: return "IT_ACQUIRE_MEM";
    case 0x5F: return "IT_LOAD_SH_REG";
    case 0x68: return "IT_SET_CONFIG_REG";
    case 0x69: return "IT_SET_CONTEXT_REG";
    case 0x76: return "IT_SET_SH_REG";
    case 0x77: return "IT_SET_SH_REG_OFFSET";
    case 0x78: return "IT_SET_QUEUE_REG";
    case 0x79: return "IT_SET_UCONFIG_REG";
    case 0x81: return "IT_WRITE_CONST_RAM";
    case 0x9B: return "IT_SET_SH_REG_INDEX";
    case 0xA0: return "IT_SET_RESOURCES";
    default: return "unknown-opcode";
    }
}

/* Whether a type-3 opcode is one the GCN IT table names. A dword in a reused buffer
 * region that is not a packet boundary must not be decoded as a packet with whatever
 * length its bits happen to spell, so the walk asks this before accepting one. */
static int gnm_it_known(unsigned op)
{
    return strcmp(gnm_it_name(op), "unknown-opcode") != 0;
}

/* Totals over the whole run: every command buffer the guest submitted, resolved out
 * of guest memory and decoded, so the harness can report how much real GPU work the
 * guest described and whether it contained draws. */
static unsigned long g_dcb_decoded, g_dcb_packets, g_dcb_draws, g_dcb_unresolved;
static unsigned long g_ccb_decoded;
/* Every type-3 opcode the run's submissions carried, so the report can say what the
 * guest's command buffers are made of instead of only that they had no draws. */
static unsigned long g_opcodes[256];
/* The ident sceGnmSubmitDone delivers (SCE_GNM_SUBMIT_DONE). */
#define P2_GNM_SUBMIT_DONE_ID 0x40ull
static void gnm_decode_stream(const uint8_t *bytes, uint32_t len, const char *label, int log);
static const uint8_t *xf_resolve(uint64_t addr, uint64_t len);
/* The attribute table of the current draw and its guest address: the stages that do
 * not take the table as an argument fetch their attributes from the same place. */
static const uint8_t *g_xf_attr_tab;
static int drawstate_enabled(void);
/* 1 once a present composition has written a registered scanout buffer: the paint gate and
 * the frame dump both key off it. */
static int g_present_composed;
/* `P2_GPU_DRAW_COST`: how long the last `quad_exec_one()` call spent inside it, so a draw the
 * executor refused can be told apart from a draw that never reached it. */
static double g_exec_one_ms;
static double g_pre_exec_ms;
/* Every composition bumps this and records the buffer it wrote, so the flip that presents that
 * buffer can be dumped from what the composition produced rather than from whatever the guest's
 * later draws left behind. */
static unsigned long g_present_seq;
static int g_present_buffer = -1;
/* The surfaces the guest's present program samples, learned from its own copies: the draw that
 * fills a surface runs earlier in the frame than the copy that reads it, so painting it depends on
 * having seen that address in an earlier frame. The engine rotates a handful of targets, so a small
 * set covers them all. */
enum { g_present_src_max = 8 };
static uint64_t g_present_src_set[g_present_src_max];
static unsigned g_present_src_next;

static int xf_present_source(uint64_t addr)
{
    for (unsigned i = 0; i < g_present_src_max; i++)
        if (g_present_src_set[i] && g_present_src_set[i] == addr)
            return 1;
    return 0;
}

/* The surfaces a presented frame reads, as the presenter recorded them (`g_present_src_buf`, written
 * by `compose_try()` when the present copy of a buffer composes). A draw that fills one of them is
 * part of the frame this flip shows, so the byte budget must not drop it - the rule the budget's own
 * comment states. `xf_present_source()` cannot answer this on its own: it is learned from draws that
 * *sample* a surface, so the draws that *fill* the surface the presenter copies from were never in
 * that set and were charged to the budget instead (measured 2026-12-10 (cx): `presented -1
 * present_source 0 budget 0` on the atlas draws that build the composite). */


static void xf_present_learn(uint64_t addr)
{
    if (!addr || xf_present_source(addr))
        return;
    g_present_src_set[g_present_src_next] = addr;
    g_present_src_next = (g_present_src_next + 1u) % g_present_src_max;
}
static unsigned g_present_writes;

int p2_gpu_present_composed(void)
{
    return g_present_composed;
}

unsigned long p2_gpu_present_seq(void)
{
    return g_present_seq;
}

int p2_gpu_present_buffer(void)
{
    return g_present_buffer;
}

static int psdump_to_screen(void);
static void psdump_mark_to_screen(void);
static uint64_t g_xf_attr_tab_addr;
static int xf_fetch(const uint8_t *tab, unsigned index, unsigned vertex, float out[4]);
static void target_ppm_dump(const char *list, unsigned w, unsigned h);

static unsigned xf_param_slot(unsigned param);
static int xf_vs_param_slot(unsigned offset);
static int xform_scanout_of(uint64_t target);
static int shade_mode(void);
static int raster_mode(void);
static int compose_mode(void);
static int compose_offscreen(void);
static int compose_try(unsigned long draw_no, unsigned nverts);
static int compose_try_inner(unsigned long draw_no, unsigned nverts);
static void blend_group_flush(void);

/* ---- P2_GPU_FENCE: the memory writes the GPU performs when a stream retires ----- *
 *
 * The guest synchronises with the GPU through memory, not through a return value:
 * IT_EVENT_WRITE_EOP/EOS name a destination address and a 64-bit value the hardware
 * stores when the stream retires, and IT_WRITE_DATA stores words directly. Measured
 * (dt): after its first flip the guest's only runnable thread sits in recompiled guest
 * code (rip in the code cache, guest frame 0x36454f) with every worker parked, and the
 * frame's single submission carries exactly one EVENT_WRITE_EOP whose destination is a
 * host address and whose value is zero - a fence being completed for a waiter. This
 * runtime retires a submission as it arrives, so storing the value at that point is
 * the ordering the guest asked for, and nothing else changes. It is gated by
 * P2_GPU_FENCE so the default path stays byte-for-byte what it was.
 */
static int fence_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("P2_GPU_FENCE");
        /* 2 reports the destination and the value without storing anything, which is how
         * the address a stream names is checked against the pools before a store can
         * touch memory the guest did not mean. */
        enabled = (v && v[0]) ? (int)strtol(v, NULL, 0) : 0;
    }
    return enabled;
}

static unsigned long g_fence_writes, g_fence_unresolved, g_write_data_writes;
/* Packets decoded this run, in command-stream order: the coordinate a write watch report uses to
 * place a store between the guest's own draws. */
static unsigned long long g_packet_seq;

/* The guest hands these addresses over as its own pointers (the value splits into a
 * plausible host address with the high half in the packet's upper dword), so a writable
 * guest pointer is used as it stands; a GPU address is resolved through the same two
 * resolvers the rest of this file uses. */
static void gpu_store(const char *what, uint64_t addr, const void *data, unsigned bytes)
{
    if (!addr)
        return;
    uint64_t host = 0;
    const char *how = "guest pointer";
    if (p2_hle_guest_writable(addr, bytes))
        host = addr;
    else {
        const uint8_t *p = xf_resolve(addr, bytes);
        if (!p)
            p = xf_resolve(addr & 0xffffffffu, bytes);
        if (p) {
            host = (uint64_t)(uintptr_t)p;
            how = "pool address";
        }
    }
    if (fence_enabled() == 2) {
        fprintf(stderr, "[fence] %s: would store %u byte(s) at 0x%llx (%s%s) from %s\n",
                what, bytes, (unsigned long long)addr, how,
                host ? "" : ", unresolved", data ? "" : " (value 0)");
        return;
    }
    if (!host) {
        g_fence_unresolved++;
        if (gnm_log())
            fprintf(stderr, "[fence] %s: destination 0x%llx (%u byte(s)) does not resolve\n",
                    what, (unsigned long long)addr, bytes);
        return;
    }
    memcpy((void *)(uintptr_t)host, data, bytes);
    if (gnm_log()) {
        char hex[40];
        unsigned at = 0;
        for (unsigned i = 0; i < bytes && at + 3 < sizeof(hex); i++) {
            unsigned v = ((const uint8_t *)data)[i];
            hex[at++] = "0123456789abcdef"[v >> 4];
            hex[at++] = "0123456789abcdef"[v & 0xFu];
        }
        hex[at] = 0;
        fprintf(stderr, "[fence] %s: store %s at 0x%llx (guest 0x%llx)\n", what, hex,
                (unsigned long long)host, (unsigned long long)addr);
    }
}

/* IT_EVENT_WRITE_EOP / IT_EVENT_WRITE_EOS: payload is control, address low, address
 * high (16 bits, the rest flags), data low, [data high]. */
static void gnm_event_write(const char *what, const uint32_t *p, uint32_t n)
{
    if (!fence_enabled() || n < 4u)
        return;
    uint64_t addr = ((uint64_t)(p[2] & 0xFFFFu) << 32) | p[1];
    uint64_t value = p[3];
    unsigned bytes = 4;
    if (n >= 5u) {
        value |= (uint64_t)p[4] << 32;
        bytes = 8;
    }
    gpu_store(what, addr, &value, bytes);
    g_fence_writes++;
}

/* IT_WRITE_DATA: control, destination low, destination high (16 bits), then the words
 * to store. */
/* IT_COPY_DATA (opcode 0x40): the guest's own memory-to-memory copy packet, the mechanism an
 * engine uses to move uploaded bytes into a surface. This build does not execute the copy; it
 * records the packet's raw payload and counts them, so the write trace can say from the stream
 * whether any copy names the surface a sampler reads. The payload words are reported verbatim
 * rather than decoded into fields this pass has not verified. */
static const uint8_t *xf_resolve_gcn(uint32_t addr, uint64_t bytes);
static const uint8_t *xf_resolve(uint64_t addr, uint64_t len);
static uint64_t xf_map_tag(void);
static int xf_texel(unsigned dfmt, unsigned tile, const uint8_t *surf, unsigned w, unsigned h,
                    int x, int y, float out[4]);
/* The decode contract, reachable from a test: a BC3 texel of a black block must read black and a
 * texel of a white block must read white, so the stage cannot silently lose the sampled colour. */
int p2_texel_sample(unsigned dfmt, unsigned tile, const uint8_t *surf, unsigned w, unsigned h,
                    int x, int y, float out[4]);
static size_t xf_surface_offset(unsigned tile, unsigned pitch_px, unsigned x, unsigned y);
static unsigned long g_copy_packets;
static unsigned long g_copy_named_watch;
/* Packet classes other than IT_WRITE_DATA/IT_COPY_DATA that can move bytes: IT_CP_DMA (0x41) and
 * IT_DMA_DATA (0x50). Counted and their destination words reported, so the write trace can say
 * from the stream whether the guest uses them at all rather than assuming it does not. */
static unsigned long g_cp_dma_packets, g_dma_data_packets, g_cp_dma_in_fp, g_dma_data_in_fp;
static unsigned long g_write_data_in_fp;
static unsigned cpdma_shown, dmadata_shown;

/* ---- the watched footprint: one resolution, shared by every check ------------- *
 *
 * The footprint is resolved once through the same two resolvers the sampler uses (the direct-memory
 * registry and the guest heap, in that order) plus the 256-byte-unit forms of a descriptor base, and
 * the stage that answered is kept: whether a word names pool bytes or a heap block is the difference
 * between two different writer hypotheses, so it is reported rather than assumed. */
typedef struct {
    uint32_t word;
    uint64_t bytes;
    const uint8_t *base;
    const char *how;
    int tried;
} xf_watch_fp;
static xf_watch_fp g_watch_fp;

static uint32_t xf_watch_word(void)
{
    /* Cached: the state tracker asks this once per register packet, and a getenv there cost the
     * default run its draw throughput (measured in (kc): 238,314 draws per 35 s before the watch
     * word joined that gate, 163,491 after). */
    static uint32_t word = 0xFFFFFFFFu;
    if (word == 0xFFFFFFFFu) {
        const char *w = getenv("P2_GPU_WATCH");
        word = (w && w[0]) ? (uint32_t)strtoul(w, NULL, 16) : 0u;
    }
    return word;
}

/* P2_GPU_TRACE_MAX_DRAW=<draw>: no instrument line is printed for a draw past this index. The
 * draw sequence is the guest's own and identical in every run, so two runs then produce byte-for-
 * byte the same instrument output instead of differing by however many draws a wall-clock timeout
 * allowed at the end. */
static unsigned long xf_trace_max_draw(void)
{
    static long v = -2;
    if (v == -2) {
        const char *e = getenv("P2_GPU_TRACE_MAX_DRAW");
        v = (e && e[0]) ? strtol(e, NULL, 0) : 0;
    }
    return v > 0 ? (unsigned long)v : 0ul;
}

static uint64_t xf_watch_bytes(void)
{
    const char *b = getenv("P2_GPU_WATCH_BYTES");
    return (b && b[0]) ? strtoull(b, NULL, 0) : 1920ull * 1080ull * 4ull;
}

/* The stage that answers a descriptor base, named. The order is the sampler's own, not a new one. */
static const uint8_t *xf_resolve_gcn_ex(uint32_t base, uint64_t len, const char **how)
{
    /* The aperture bit. A 256-byte-unit GPU base shifts to a value whose bit 32 is set; that bit is
     * the guest's peer aperture and its pools are addressed by the low 32 bits. Measured (nc): T#
     * base 0x01e71380 shifts to 0x1e7138000; masking to 0xe7138000 lands inside pool 3, whose host
     * base is 0x6001e5138000, while the unmasked value maps nowhere and the raw word maps into the
     * empty page 0x600001e71380. The flip buffer has the same shape: 0x01fc7680 -> host
     * 0x6001fc768000. So when bit 32 is set, the masked form is the address and the raw word is not
     * a byte address. */
    {
        if (p2_unit_has_aperture(base)) {
            const uint32_t low = (uint32_t)p2_unit_byte_address(base);
            const uint8_t *p = xf_resolve(low, len);
            if (!p) {
                const uint64_t tag = xf_map_tag();
                if (tag)
                    p = xf_resolve((uint64_t)low | tag, len);
            }
            if (p) {
                if (how)
                    *how = "the 256-byte-unit base with the aperture bit cleared";
                return p;
            }
        }
    }
    const uint8_t *p = p2_direct_resolve(base, len);
    if (p) {
        if (how)
            *how = "direct memory, the word as a byte address inside a guest-mapped extent";
        return p;
    }
    p = p2_heap_resolve_gpu(base, len);
    if (p) {
        if (how)
            *how = "a guest heap block, the word as a byte address";
        return p;
    }
    uint64_t tag = xf_map_tag();
    if (tag) {
        p = xf_resolve(((uint64_t)base << 8) | tag, len);
        if (p) {
            if (how)
                *how = "the 256-byte-unit base with the mapping tag restored";
            return p;
        }
    }
    p = xf_resolve((uint64_t)base << 8, len);
    if (p && how)
        *how = "the bare 256-byte-unit base";
    return p;
}

/* One answer per word, whatever length the caller asks for (measured (mx): a 64 KiB caller and a
 * 1 MiB caller on the same T# base landed in different extents, so the sampler read zeros while the
 * dump read 91,406 non-filler dwords). The extent is chosen from the address alone; the requested
 * length only clamps how much of that one answer the caller may use. */
static const uint8_t *xf_resolve_gcn_sized(uint32_t base, uint64_t *bytes, const char **how)
{
    const uint8_t *p = xf_resolve_gcn_ex(base, 1u, how);
    if (!p)
        return NULL;
    uint64_t want = bytes ? *bytes : 1ull;
    if (want == 0ull)
        want = 1ull;
    while (want > 1ull && xf_resolve_gcn_ex(base, want, NULL) != p)
        want >>= 1;
    if (bytes)
        *bytes = want;
    return p;
}

const void *p2_resolve_word(uint32_t word, uint64_t len);
const void *p2_resolve_word(uint32_t word, uint64_t len)
{
    uint64_t n = len;
    return (const void *)xf_resolve_gcn_sized(word, &n, NULL);
}

static const uint8_t *xf_watch_footprint_base(uint32_t word, uint64_t bytes, const char **how)
{
    if (!g_watch_fp.tried || g_watch_fp.word != word || g_watch_fp.bytes != bytes) {
        g_watch_fp.word = word;
        g_watch_fp.bytes = bytes;
        g_watch_fp.base = xf_resolve_gcn_ex(word, bytes, &g_watch_fp.how);
        g_watch_fp.tried = 1;
    }
    if (how)
        *how = g_watch_fp.how;
    return g_watch_fp.base;
}

/* Arms the range write watch on the footprint the first time a sampler binds the watched word. The
 * sample comes before the bytes are uploaded (measured: the word is sampled at draw 8 with an empty
 * footprint), so the first store into it is caught in the guest's command stream rather than only
 * seen as content after the fact. */
static void xf_watch_arm(uint32_t base_word, unsigned long draw_no)
{
    uint32_t watch = xf_watch_word();
    if (!watch || base_word != watch)
        return;
    uint64_t bytes = xf_watch_bytes();
    const char *how = NULL;
    const uint8_t *b = xf_watch_footprint_base(watch, bytes, &how);
    if (!b)
        return;
    static uintptr_t armed_at[2];
    static int armed;
    for (int i = 0; i < armed; i++)
        if (armed_at[i] == (uintptr_t)b)
            return;
    if (armed >= 2)
        return;
    if (!p2_watch_write_range((uintptr_t)b, bytes, "sampled footprint"))
        return;
    armed_at[armed++] = (uintptr_t)b;
    fprintf(stderr,
            "[watch] draw #%lu: armed the range write watch on the sampled footprint 0x%08x -> "
            "host 0x%llx (%s), %llu byte(s)\n",
            draw_no, watch, (unsigned long long)(uintptr_t)b, how, (unsigned long long)bytes);
}

/* Every mapping this process has that can produce the watched word, with the numbers that decide
 * it: the direct-memory registry (each allocation and the pool reservation, with the extent the
 * guest actually mapped out of the reservation), every pool (fixed placement or kernel fallback,
 * reserve size, mapped extent), and every guest-heap block of 4 KiB or more (base, end, size, the
 * word it yields, the guest site that allocated it, live or released). Nothing is chosen here: the
 * caller is given every candidate so an ambiguity is stated. */
static void xf_watch_providers(unsigned long draw_no, uint32_t word, uint64_t bytes)
{
    uint64_t hosts[8];
    int kinds[8], ids[8];
    int nc = p2_direct_candidates(word, bytes, hosts, kinds, ids, 8);
    for (int i = 0; i < nc; i++) {
        char d[320];
        uint32_t g = 0;
        uint64_t h = 0, l = 0;
        int kind = -1;
        if (!p2_direct_region_snapshot((unsigned)ids[i], &g, &h, &l, &kind))
            continue;
        p2_direct_describe(word, bytes, d, sizeof(d));
        fprintf(stderr, "[watch] draw #%lu: provider registry %d (%s, guest word %08x): %s\n",
                draw_no, ids[i], kind == 0 ? "mapped allocation" : "pool reservation", g, d);
    }
    if (!nc)
        fprintf(stderr, "[watch] draw #%lu: provider registry: no registered region contains the "
                        "word\n",
                draw_no);
    for (unsigned i = 0; i < 8u; i++) {
        uint64_t host = 0, reserve = 0, mapped = 0;
        int fixed = 0;
        if (!p2_direct_pool_info(i, &host, &reserve, &mapped, &fixed))
            continue;
        uint32_t g = (uint32_t)host;
        uint64_t off = ((uint64_t)word - (uint64_t)g) & 0xFFFFFFFFull;
        fprintf(stderr,
                "[watch] draw #%lu: provider pool %u (%s, guest word %08x): host 0x%llx end 0x%llx "
                "reserve 0x%llx, guest-mapped extent 0x%llx, offset 0x%llx -> %s\n",
                draw_no, i, fixed ? "fixed placement" : "kernel fallback placement", g,
                (unsigned long long)host, (unsigned long long)(host + reserve),
                (unsigned long long)reserve, (unsigned long long)mapped, (unsigned long long)off,
                off >= mapped ? "beyond the guest-mapped extent (unallocated reservation)"
                              : "inside the guest-mapped extent");
    }
    {
        uint64_t hh[8], ss[8], sites[8];
        uint32_t ww[8];
        int fr[8];
        int nh = p2_heap_candidates_gpu(word, bytes, hh, ss, ww, sites, fr, 8);
        for (int i = 0; i < nh; i++) {
            uint64_t off = ((uint64_t)word - (uint64_t)ww[i]) & 0xFFFFFFFFull;
            fprintf(stderr,
                    "[watch] draw #%lu: provider heap block (%s, guest word %08x, allocated from "
                    "guest 0x%llx): host 0x%llx end 0x%llx size 0x%llx, offset 0x%llx -> resolves "
                    "0x%llx%s\n",
                    draw_no, fr[i] ? "released" : "live", ww[i], (unsigned long long)sites[i],
                    (unsigned long long)hh[i], (unsigned long long)(hh[i] + ss[i]),
                    (unsigned long long)ss[i], (unsigned long long)off,
                    (unsigned long long)(hh[i] + off), fr[i] ? " (bytes are no longer the guest's)" : "");
        }
        fprintf(stderr, "[watch] draw #%lu: provider heap: %d candidate block(s) of 4 KiB or more\n",
                draw_no, nh);
    }
}

/* Every mapping this process actually has installed, as /proc/self/maps reports it, tested against
 * the watched word: for each mapping, the pointer the guest's own truncation would form from that
 * word (the word as a byte address, the word shifted by 8, and that shifted form with the mapping
 * tag restored) is computed and answered with base, end, length, permissions, the pointer, and how
 * many of the footprint's words there are non-zero. This is the reading that needs no assumption
 * about which pool or block the guest meant: it is the process's own mapping list, including any
 * base other than the fixed pool placement.
 *
 * Bounded: at most XF_MAP_CAND scans of the full footprint per call, and a mapping is only scanned
 * when the whole footprint fits inside it. */
#define XF_MAP_CAND 6
static void xf_watch_mappings(unsigned long draw_no, uint32_t word, uint64_t bytes)
{
    /* One line per (mapping base, word form), however many VMAs the kernel reports for that base:
     * this build's own write watch splits a pool's mapping with mprotect, and the pieces share the
     * base the guest was handed. */
    uint64_t seen_lo[16];
    int seen_form[16], seen = 0;
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) {
        fprintf(stderr, "[watch] draw #%lu: /proc/self/maps is unavailable\n", draw_no);
        return;
    }
    uint64_t tag = xf_map_tag();
    uint64_t forms[3];
    forms[0] = (uint64_t)word;
    forms[1] = (uint64_t)word << 8;
    forms[2] = tag ? (((uint64_t)word << 8) | tag) : 0;
    static const char *fname[3] = {"the word as a byte address", "the word shifted by 8",
                                   "the shifted word with the mapping tag restored"};
    char line[512];
    int scans = 0, shown = 0, aslr_cand = 0, aslr_content = 0;
    /* The mappings whose base differs in every run (the host heap and thread stacks) are not part
     * of the answer and would make two runs' reports differ, so they are counted rather than
     * printed unless one of them actually holds the footprint's content. The fixed-placement pools
     * and anything that holds content are printed: those are the same in every run. */
    uint64_t pool_host[8];
    int pool_hosts = 0;
    for (unsigned i = 0; i < 8u; i++) {
        uint64_t h = 0, r = 0, m = 0;
        int fx = 0;
        if (p2_direct_pool_info(i, &h, &r, &m, &fx))
            pool_host[pool_hosts++] = h;
    }
    while (fgets(line, sizeof(line), f)) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3)
            continue;
        int fixed_base = 0;
        for (int k = 0; k < pool_hosts; k++)
            if ((uint64_t)lo == pool_host[k])
                fixed_base = 1;
        /* A mapping without read permission cannot be scanned, and must not be: reading a
         * PROT_NONE span is the fault this instrument took (measured: the scan of a 0x3fdd000-byte
         * `---p` mapping at 0x7f90dc023000 ended the run with SIGSEGV at 0x7f90ddbf8000). It is
         * still a candidate mapping for the word - it is reported and not read. */
        int readable = perms[0] == 'r';
        char *path = strchr(line, '/');
        if (path) {
            size_t n = strlen(path);
            while (n && (path[n - 1] == '\n' || path[n - 1] == ' '))
                path[--n] = 0;
        } else
            path = (char *)"[anonymous]";
        for (int k = 0; k < 3 && shown < 24; k++) {
            if (!forms[k])
                continue;
            int dup = 0;
            for (int s = 0; s < seen; s++)
                if (seen_lo[s] == (uint64_t)lo && seen_form[s] == k)
                    dup = 1;
            if (dup)
                continue;
            if (seen < 16) {
                seen_lo[seen] = (uint64_t)lo;
                seen_form[seen] = k;
                seen++;
            }
            uint64_t low = (uint64_t)lo & 0xFFFFFFFFull;
            uint64_t off = (forms[k] - low) & 0xFFFFFFFFull;
            if (off >= (uint64_t)(hi - lo))
                continue;
            uint64_t at = (uint64_t)lo + off;
            uint64_t room = (uint64_t)hi - at;
            int fits = room >= bytes;
            if (!fixed_base) {
                aslr_cand++;
                if (fits && readable && scans < XF_MAP_CAND) {
                    const uint8_t *bb = (const uint8_t *)(uintptr_t)at;
                    uint64_t n2 = bytes / 4u;
                    int any = 0;
                    for (uint64_t i = 0; i < n2 && !any; i++) {
                        uint32_t v;
                        memcpy(&v, bb + i * 4u, 4u);
                        any = v != 0;
                    }
                    scans++;
                    if (any)
                        aslr_content++;
                }
                /* Never printed: a match in a mapping whose base is chosen by the kernel in every
                 * run cannot be reproduced or corrected, and one run does hold unrelated bytes at
                 * such a pointer (measured: 3,860 non-zero words at 0x7f8fddbf8000). The count is
                 * carried in the summary so the test is visible without making the report differ. */
                continue;
            }
            if (fixed_base) {
                /* The VMA this build sees is split by its own write watch (mprotect on the
                 * footprint's pages), so the kernel's end for the sub-VMA moves as pages are
                 * released. The pool's guest-mapped extent from the registry is the stable number,
                 * and it is also what decides whether the footprint fits. */
                uint64_t ph = 0, pr = 0, pm = 0;
                int pf = 0;
                for (unsigned i = 0; i < 8u; i++)
                    if (p2_direct_pool_info(i, &ph, &pr, &pm, &pf) && ph == (uint64_t)lo)
                        break;
                fits = (uint64_t)lo + pm >= at + bytes;
                fprintf(stderr,
                        "[watch] draw #%lu: mapping %s: base 0x%llx perms %s (fixed placement, "
                        "registry extent end 0x%llx), word from 0x%08x via %s -> 0x%llx (offset "
                        "0x%llx), %s\n",
                        draw_no, path, lo, perms, (unsigned long long)(ph + pm), word, fname[k],
                        (unsigned long long)at, (unsigned long long)off,
                        fits ? "the footprint fits" : "the footprint does not fit in this mapping");
            } else {
                fprintf(stderr,
                        "[watch] draw #%lu: mapping %s: base 0x%llx end 0x%llx len 0x%llx perms %s, "
                        "word from 0x%08x via %s -> 0x%llx (offset 0x%llx), %s\n",
                        draw_no, path, lo, hi, hi - lo, perms, word, fname[k],
                        (unsigned long long)at, (unsigned long long)off,
                        fits ? "the footprint fits"
                             : "the footprint does not fit in this mapping");
            }
            shown++;
            if (fits && readable && scans < XF_MAP_CAND) {
                scans++;
                const uint8_t *b = (const uint8_t *)(uintptr_t)at;
                uint64_t n = bytes / 4u;
                unsigned long long nz = 0;
                uint64_t first = 0;
                int have = 0;
                for (uint64_t i = 0; i < n; i++) {
                    uint32_t v;
                    memcpy(&v, b + i * 4u, 4u);
                    if (v) {
                        nz++;
                        if (!have) {
                            first = i * 4u;
                            have = 1;
                        }
                    }
                }
                /* The count is not printed here: a scan that lands while the guest's upload thread
                 * is copying observes a partial buffer. The first non-zero word is stable and is
                 * what identifies the bytes; the settled count comes from the checkpoint report. */
                fprintf(stderr,
                        "[watch] draw #%lu: mapping %s at 0x%llx: %s\n", draw_no, path,
                        (unsigned long long)at, have ? "holds content" : "reads zero");
                (void)nz;
                if (have) {
                    uint32_t v;
                    memcpy(&v, b + first, 4u);
                    fprintf(stderr,
                            "[watch] draw #%lu: mapping %s at 0x%llx: first non-zero word at offset "
                            "0x%llx: %08x\n",
                            draw_no, path, (unsigned long long)at, (unsigned long long)first, v);
                }
            }
        }
    }
    fclose(f);
    fprintf(stderr,
            "[watch] draw #%lu: mapping scan: %d fixed-placement candidate pointer(s) printed; "
            "ASLR-placed candidates were tested and are not listed (their bases differ in every "
            "run, so a match there cannot be reproduced)\n",
            draw_no, shown);
    (void)aslr_cand;
    (void)aslr_content;
}

/* Whether IT_WRITE_DATA's destination lands in the watched footprint. The packet carries the
 * guest's own 32-bit form of a host pointer (a truncation), so the comparison is made in that form:
 * the footprint's low 32 bits plus the packet's offset. */
static void write_data_watch_note(uint64_t addr, uint32_t nwords)
{
    uint32_t watch = xf_watch_word();
    if (!watch)
        return;
    uint64_t bytes = xf_watch_bytes();
    const uint8_t *fp = xf_watch_footprint_base(watch, bytes, NULL);
    if (!fp)
        return;
    uint64_t lo = (uint64_t)(uint32_t)(uintptr_t)fp;
    uint32_t dst = (uint32_t)addr;
    if ((uint64_t)dst < lo || (uint64_t)dst + (uint64_t)nwords * 4u > lo + bytes)
        return;
    g_write_data_in_fp++;
    fprintf(stderr,
            "[write-data] HIT inside the watched footprint: packet destination 0x%08x (offset "
            "0x%llx), %u word(s)\n",
            dst, (unsigned long long)((uint64_t)dst - lo), nwords);
}

/* IT_CP_DMA (0x41) and IT_DMA_DATA (0x50): other ways the engine can move bytes. Their field
 * layouts are not decoded here (nothing in this stream needs them yet); the raw payload is
 * reported and every payload word is compared with the watched footprint's address range, so the
 * question "does this class write the sampled surface" is answered from the stream. */
static void gnm_move_packet(const char *name, const uint32_t *p, uint32_t n,
                            unsigned long *count, unsigned long *in_fp, unsigned *shown)
{
    (*count)++;
    uint32_t watch = xf_watch_word();
    int named = 0;
    if (watch) {
        uint64_t bytes = xf_watch_bytes();
        const uint8_t *fp = xf_watch_footprint_base(watch, bytes, NULL);
        if (fp) {
            uint64_t lo = (uint64_t)(uint32_t)(uintptr_t)fp;
            for (uint32_t i = 0; i < n; i++)
                if ((uint64_t)p[i] >= lo && (uint64_t)p[i] < lo + bytes) {
                    named = 1;
                    break;
                }
        }
    }
    if (named)
        (*in_fp)++;
    if (*shown < 6u || named) {
        if (*shown < 6u)
            (*shown)++;
        fprintf(stderr, "[%s] %s packet (%u word(s)), %s the watched footprint:", name, name, n,
                named ? "names" : "does not name");
        for (uint32_t i = 0; i < n && i < 8u; i++)
            fprintf(stderr, " %08x", p[i]);
        fprintf(stderr, "\n");
    }
}

static void gnm_copy_data(const uint32_t *p, uint32_t n)
{
    g_copy_packets++;
    const char *wenv = getenv("P2_GPU_WATCH");
    uint32_t watch = (wenv && wenv[0]) ? (uint32_t)strtoul(wenv, NULL, 16) : 0u;
    int named = 0;
    for (uint32_t i = 0; i < n; i++)
        if (watch && p[i] == watch)
            named = 1;
    if (named)
        g_copy_named_watch++;
    static unsigned shown;
    if (shown < 8u || named) {
        if (shown < 8u)
            shown++;
        fprintf(stderr, "[copy] IT_COPY_DATA packet (%u word(s)), %s the watched base:",
                n, named ? "names" : "does not name");
        for (uint32_t i = 0; i < n && i < 8u; i++)
            fprintf(stderr, " %08x", p[i]);
        fprintf(stderr, "\n");
    }
}

/* P2_GPU_WATCH=<hex word>: a T# base word whose footprint (width*height*4 by default) is scanned
 * for content while the run proceeds, so the question "did any writer put bytes here" is answered
 * from memory rather than from an assumption about which path wrote them. */
static void xf_watch_footprint(unsigned long draw_no)
{
    static int init;
    static uint32_t watch;
    static uint64_t bytes;
    static unsigned long next_at = 25000;
    if (!init) {
        init = 1;
        watch = xf_watch_word();
        bytes = xf_watch_bytes();
        const char *e = getenv("P2_GPU_WATCH_EVERY");
        if (e && e[0])
            next_at = (unsigned long)strtoul(e, NULL, 0);
    }
    if (!watch)
        return;
    if (xf_trace_max_draw() && draw_no > xf_trace_max_draw())
        return;
    if (draw_no < next_at)
        return;
    {
        const char *e = getenv("P2_GPU_WATCH_EVERY");
        next_at = draw_no + ((e && e[0]) ? (unsigned long)strtoul(e, NULL, 0) : 25000ul);
    }
    /* Every mapping this process has that can produce the word, with the numbers that decide it,
     * before any scan: the scan reads whichever pointer the sampler's own resolver returns, and the
     * report has to say which one that is and whether another candidate holds different bytes. */
    xf_watch_providers(draw_no, watch, bytes);
    const char *how = NULL;
    uint8_t *base = (uint8_t *)(uintptr_t)xf_watch_footprint_base(watch, bytes, &how);
    if (!base) {
        fprintf(stderr, "[watch] draw #%lu: footprint 0x%08x does not resolve through any stage\n",
                draw_no, watch);
        return;
    }
    {
        /* Which allocation the pointer actually used belongs to: a question about the process's
         * own host mappings, asked in host space, not about the 32-bit word. */
        char held[384];
        p2_direct_describe_host((uintptr_t)base, bytes, held, sizeof(held));
        fprintf(stderr, "[watch] draw #%lu: scan pointer host 0x%llx, chosen by %s; held by %s\n",
                draw_no, (unsigned long long)(uintptr_t)base, how, held);
    }
    uint64_t words = bytes / 4u;
    unsigned long long nonzero = 0;
    uint64_t first = 0;
    int have_first = 0;
    for (uint64_t i = 0; i < words; i++) {
        uint32_t v;
        memcpy(&v, base + i * 4u, 4u);
        if (v) {
            nonzero++;
            if (!have_first) {
                first = i;
                have_first = 1;
            }
        }
    }
    {
        /* The process's own mapping list - every mapping that can produce the word, whether or not
         * this runtime registered it - at the first checkpoint and again at the first checkpoint
         * that has content, so an empty reading and a filled one are both attributed. */
        static int scanned_first, scanned_content;
        if (!scanned_first) {
            scanned_first = 1;
            xf_watch_mappings(draw_no, watch, bytes);
        } else if (have_first && !scanned_content) {
            scanned_content = 1;
            xf_watch_mappings(draw_no, watch, bytes);
        }
    }
    /* A checkpoint that lands while a guest thread is still writing the footprint observes a
     * partial copy, so its numbers are different in every run. It is not sampled: the report says
     * the content is changing and defers every measured field until a checkpoint where the count is
     * the same as the previous one. The deferral decision is the same in every run, so the report
     * is too. */
    {
        static unsigned long long prev_nonzero;
        static int have_prev;
        int changing = have_prev && nonzero != prev_nonzero;
        prev_nonzero = nonzero;
        have_prev = 1;
        if (changing) {
            fprintf(stderr,
                    "[watch] draw #%lu: the footprint's content changed since the previous "
                    "checkpoint (a guest thread is uploading into it); measured fields deferred\n",
                    draw_no);
            return;
        }
    }
    char who[384];
    p2_direct_describe(watch, bytes, who, sizeof(who));
    {
    }
    /* The first sixteen words of the footprint, verbatim: enough to tell a uniform fill from
     * content without an O(n^2) scan over two million words. */
    char head[256];
    int hn = snprintf(head, sizeof(head), "first words:");
    for (unsigned i = 0; i < 16u && hn > 0 && (size_t)hn < sizeof(head); i++) {
        uint32_t v;
        memcpy(&v, base + i * 4u, 4u);
        hn += snprintf(head + hn, sizeof(head) - (size_t)hn, " %08x", v);
    }
    fprintf(stderr,
            "[watch] draw #%lu: footprint 0x%08x via %s, %llu byte(s): %llu non-zero word(s)"
            " (%s) [word lookup: %s, %u region(s)] %s\n",
            draw_no, watch, how, (unsigned long long)bytes, nonzero,
            have_first ? "content" : "the whole footprint reads zero", who,
            p2_direct_region_count(), head);
    /* The mechanism counts for this checkpoint, so every candidate writer is answered by a logged
     * number in the same run rather than by an assumption: engine packets that could move bytes and
     * the range write watch over the footprint (its own lines name each store in stream space). */
    fprintf(stderr,
            "[watch] draw #%lu: mechanism counts: IT_WRITE_DATA in footprint %lu, IT_COPY_DATA %lu "
            "(watch-named %lu), IT_CP_DMA %lu (in footprint %lu), IT_DMA_DATA %lu (in footprint "
            "%lu), guest draw %lu\n",
            draw_no, g_write_data_in_fp, g_copy_packets, g_copy_named_watch, g_cp_dma_packets,
            g_cp_dma_in_fp, g_dma_data_packets, g_dma_data_in_fp, draw_no);
    if (have_first) {
        uint32_t v;
        memcpy(&v, base + first * 4u, 4u);
        fprintf(stderr, "[watch] draw #%lu: first non-zero word at offset %llu: %08x\n", draw_no,
                (unsigned long long)(first * 4u), v);
    }
    /* The writer bracket, and the link between it and the shared decode: the range write watch's
     * stores and offset range, the first store in stream space (guest draw, packet), the guest
     * instruction that took it and the HLE export it was inside, and the texel the one shared
     * xf_texel decode returns at the offset that store wrote. */
    {
        unsigned long long stores = 0, min_off = 0, max_off = 0, f_off = 0, d0 = 0, p0 = 0, g0 = 0,
                           c0 = 0;
        char imp[32] = {0};
        if (p2_watch_write_stats(0, &stores, &min_off, &max_off, &f_off, &d0, &p0, &g0, &c0, imp,
                                 sizeof(imp))) {
            (void)d0;
            (void)p0;
            (void)g0;
            if (stores)
                fprintf(stderr,
                        "[watch] draw #%lu: write watch: %llu store(s) in the footprint, offsets "
                        "0x%llx..0x%llx, first store at offset 0x%llx, during %s from guest "
                        "0x%llx\n",
                        draw_no, stores, min_off, max_off, f_off, imp[0] ? imp : "unknown", c0);
            else
                fprintf(stderr, "[watch] draw #%lu: write watch: no store into the footprint yet\n",
                        draw_no);
            /* The writer in checkpoint space: the last checkpoint where the footprint read zero
             * and the first where it carried content. This coordinate is deterministic (both are
             * guest draw indices and the checkpoints are at fixed draws); the draw counter at the
             * moment of a store on an upload thread is not, so it is not part of the identity. */
            static unsigned long empty_at = (unsigned long)-1, filled_at;
            if (!have_first && empty_at == (unsigned long)-1)
                empty_at = draw_no;
            else if (have_first && !filled_at)
                filled_at = draw_no;
            if (filled_at && empty_at != (unsigned long)-1)
                fprintf(stderr,
                        "[watch] draw #%lu: writer bracket in checkpoint space: the footprint reads "
                        "zero at draw #%lu and holds content at draw #%lu\n",
                        draw_no, empty_at, filled_at);
            static int linked;
            if (stores && !linked) {
                linked = 1;
                /* The offset to link to the decode is the first non-zero word at or after the
                 * writer's lowest store: the writer covers every page of the footprint, so a word
                 * in that range is a word it wrote, and the decode is then asked about the texel
                 * that lives at exactly that offset. */
                uint32_t want_off = 0;
                int found_word = 0;
                for (uint64_t o = min_off; o + 4u <= bytes; o += 4u) {
                    uint32_t v;
                    memcpy(&v, base + o, 4u);
                    if (v) {
                        want_off = (uint32_t)o;
                        found_word = 1;
                        break;
                    }
                }
                if (!found_word)
                    fprintf(stderr,
                            "[watch] draw #%lu: no non-zero word in the writer's range "
                            "(0x%llx..0x%llx)\n",
                            draw_no, min_off, max_off);
                int fx = -1, fy = -1;
                for (unsigned y = 0; found_word && y < 1080u && fy < 0; y++)
                    for (unsigned x = 0; x < 1920u; x++)
                        if ((uint32_t)xf_surface_offset(10u, 1920u, x, y) == want_off) {
                            fx = (int)x;
                            fy = (int)y;
                            break;
                        }
                if (fx >= 0) {
                    float f[4] = {0, 0, 0, 0};
                    int ok = xf_texel(10u, 10u, base, 1920u, 1080u, fx, fy, f);
                    uint32_t raw = 0;
                    memcpy(&raw, base + want_off, 4u);
                    fprintf(stderr,
                            "[watch] draw #%lu: the lowest word the writer covered that is non-zero "
                            "is at offset 0x%llx, texel (%d,%d): raw %08x -> %.6g %.6g %.6g %.6g%s\n",
                            draw_no, (unsigned long long)want_off, fx, fy, raw, (double)f[0],
                            (double)f[1], (double)f[2], (double)f[3],
                            ok ? "" : " (decode refused)");
                } else if (found_word) {
                    fprintf(stderr,
                            "[watch] draw #%lu: offset 0x%llx is not the start of any texel under "
                            "tiling_index 10 at 1920x1080 (block padding)\n",
                            draw_no, (unsigned long long)want_off);
                }
            }
        } else {
            fprintf(stderr, "[watch] draw #%lu: write watch: not armed\n", draw_no);
        }
    }
    /* The texel walk at the same checkpoint, through the single shared decode and the
     * measured descriptor's own fields (data_format 10, tiling_index 10, 1920x1080): the raw
     * word and the floats it decodes to at fixed coordinates. */
    static const unsigned wx[5] = {1u, 3u, 10u, 480u, 960u};
    static const unsigned wy[5] = {0u, 0u, 10u, 270u, 540u};
    for (unsigned k = 0; k < 5u; k++) {
        float f[4] = {0, 0, 0, 0};
        int ok = xf_texel(10u, 10u, base, 1920u, 1080u, (int)wx[k], (int)wy[k], f);
        uint32_t raw = 0;
        memcpy(&raw, base + xf_surface_offset(10u, 1920u, wx[k], wy[k]), 4u);
        fprintf(stderr,
                "[watch] draw #%lu: texel (%u,%u) raw %08x -> %.6g %.6g %.6g %.6g%s\n", draw_no,
                wx[k], wy[k], raw, (double)f[0], (double)f[1], (double)f[2], (double)f[3],
                ok ? "" : " (decode refused)");
    }
}

static void gnm_write_data(const uint32_t *p, uint32_t n)
{
    write_data_watch_note((uint64_t)p[1] | ((uint64_t)(p[2] & 0xFFFFu) << 32), (n > 3u) ? (n - 3u) : 1u);
    if (!fence_enabled() || n < 3u)
        return;
    uint64_t addr = ((uint64_t)(p[2] & 0xFFFFu) << 32) | p[1];
    for (uint32_t i = 3; i < n; i++) {
        gpu_store("IT_WRITE_DATA", addr + (uint64_t)(i - 3) * 4u, &p[i], 4);
        g_write_data_writes++;
    }
}
static void gpu_dump_shader(const char *stage, uint64_t prog);
static void gpu_dump_cb(const uint8_t *bytes, uint32_t len, const char *label);
static const char *gpu_dump_dir(const char *fallback);
static void xform_track(unsigned op, const uint32_t *payload, uint32_t payload_words);
static void xform_draw(unsigned op, uint32_t index_count, uint32_t instance_count);
/* The opcode and count of the draw being retired, so the draw trace names the packet shape instead
 * of assuming every draw is an unindexed AUTO draw (2026-12-11 (dh)). */
static unsigned g_xf_it;
static uint32_t g_xf_icount;
const char *p2_gnm_opcode_name(unsigned op);

/* ---- P2_GPU_XFORM: the first draw's vertices and the guest VS over them ----- *
 *
 * `P2_GPU_XFORM=1` makes the decoder keep the SH register image and, at the first
 * `IT_DRAW_INDEX_AUTO`, fetch that draw's vertices through the resource descriptors
 * the guest itself wrote, run the guest's own vertex program over them (the four
 * `S_BUFFER_LOAD_DWORDX4`, the four `V_MUL_F32` and twelve `V_MAC_F32` that make the
 * transform, and its three `EXP` exports) and print input and clip-space output per
 * vertex. It is off by default and never writes to guest memory.
 */
/* The register image the draws are read from. It must cover every register the state packets
 * write that this file reads back, not just the ones the first passes needed: SPI_PS_INPUT_CNTL_p
 * is at 0x191+p and runs to 0x1b0, so a 0x120-word image silently dropped all of them and every
 * interpolant resolved to OFFSET 0 (the position attribute) whatever the guest had written. */
#define P2_XF_SHREGS 0x200u
#define P2_XF_MAX_VERTICES 16u

static struct {
    int enabled, done;
    uint32_t sh[P2_XF_SHREGS];
    /* Context registers run to 0x2FFF on Gen5: PA_CL_VPORT_XSCALE is 0x210F (peggle2recomp
     * runtime/xenos.h:26). A 0x400 entry table dropped every register the viewport lives in
     * (measured (mt)), which is why the viewport read below - and every transform - was wrong. */
    uint32_t ctx[0x4000]; /* 0x318 CB_COLOR0_BASE and 0x210F PA_CL_VPORT_XSCALE */
    uint32_t uc[0x400];
    unsigned long draws;
    /* Which context registers the guest ever wrote (measured (bt)). A register the guest wrote to
     * zero is not the same thing as one it never wrote: the hardware default of the scissor and
     * the viewport is a full-surface rectangle for the first and nothing usable for the second,
     * so the port has to know which ones are the guest's own values before it substitutes any. */
    uint8_t ctx_written[0x4000];
} g_xf;

static int xf_ctx_written(unsigned reg)
{
    return reg < 0x4000u && g_xf.ctx_written[reg];
}

static int xf_ctx_range_written(unsigned first, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        if (xf_ctx_written(first + i))
            return 1;
    return 0;
}

/* SPI_PS_INPUT_CNTL_n (context 0x191+n) maps a pixel-program interpolation parameter to the
 * vertex attribute slot the fetch stage binds for it: bits[4:0] are OFFSET. V_INTERP's attr
 * field names the PARAMETER, not the slot, and reading it as a slot made the present program
 * interpolate attribute 0 - the position block - as if it were UV, which is exactly the fixed
 * (0.5, 0.5) / 1079 measured at the presented draw. The guest programs CNTL_1 with OFFset 1 for
 * the sample's coordinate, so the mapping is read from the guest's registers and only falls back
 * to the old parameter-minus-one reading when the register is untouched. */
static unsigned xf_param_slot(unsigned param)
{
    /* The parameter's attribute is the one the vertex program's own export fetched: parameter
     * offset 0 is export target 32 and offset 1 is target 33, and each export's source register
     * was filled by a named descriptor of the fetch shader (xf_vs_param_slot reads both). This
     * supersedes the SPI_PS_INPUT_CNTL reading below and the (ke) fallback to attribute 0: the
     * presenting draw's CNTL_0 OFFSET is 0, which is the position block, and interpolating it
     * gave the (0.5 0.5) / pixel-coordinate parameter that made the composition a multiply by
     * position. The export's source is the colour block, so the two readings differ in what the
     * pixel program is handed. */
    int vs_slot = param < 16u ? xf_vs_param_slot(param) : -1;
    if (vs_slot >= 0)
        return (unsigned)vs_slot;
    if (param < 32u) {
        uint32_t ctl = g_xf.ctx[0x191u + param];
        if (ctl != 0u)
            return ctl & 0x1Fu;
    }
    return param ? param - 1u : 0u;
}

static int xform_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("P2_GPU_XFORM");
        enabled = v && v[0] && v[0] != '0';
    }
    return enabled;
}

/* ---- P2_GPU_PASSES: the frame as an ordered list of render passes ----------
 *
 * The question this instrument answers is "what is the frame made of", not "what colour
 * is it": for every draw of a submitted frame it records the state that identifies a
 * pass - the colour target (CB_COLOR0_BASE), the vertex-buffer descriptor (the V# at
 * SH 0x54), the texture the pixel stage samples (the T# at SH 0x10), the vertex count
 * and the instance count - and prints the groups in the order they were submitted,
 * once per presented frame. A group seen again in a later frame keeps its position, so
 * two frames can be compared line for line.
 *
 * The per-draw ortho is read from the same descriptor the draw's constants resolve
 * from, once per group, so a group line carries the transform the guest itself
 * programmed for it. Nothing here changes rendering: it counts and prints.
 *
 * Off unless P2_GPU_PASSES is set. P2_GPU_PASSES_FRAMES bounds how many frames are
 * printed (default 8) because a frame is ~120 draws and a run is ~17,000 frames.
 */
#define P2_PASS_GROUPS 24
static struct {
    int enabled, printed;
    unsigned long drawn;   /* draws seen in the frame being accumulated */
    unsigned ngroups;
    struct {
        uint32_t cb, vbase, tbase, verts, insts;
        float sx, sy, tx, ty; /* the draw's own transform, read at the draw */
        unsigned long draws;
    } grp[P2_PASS_GROUPS];
    unsigned long lost;    /* draws that did not fit the table */
} g_pass;

static int passes_enabled(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("P2_GPU_PASSES");
        v = e && *e && *e != '0';
    }
    return v;
}

static long passes_frames(void)
{
    static long n = -2;
    if (n == -2) {
        const char *e = getenv("P2_GPU_PASSES_FRAMES");
        n = (e && e[0]) ? strtol(e, NULL, 0) : 8;
    }
    return n;
}

/* One draw of the frame: fold it into the group it belongs to, keeping submit order. */
static void passes_draw(uint32_t index_count, uint32_t instance_count)
{
    if (!passes_enabled())
        return;
    uint32_t cb = g_xf.ctx[0x318];
    uint32_t vbase = g_xf.sh[0x54];
    uint32_t tbase = g_xf.sh[0x10];
    /* The transform this draw runs under, read now: the engine rewrites the buffer the
     * V# names, so a later read would describe a later draw. Column 0 and column 1 hold
     * the x and y scale, column 3 the translation, in the matrix the vertex program's
     * four S_BUFFER_LOAD_DWORDX4 read. */
    float sx = 0.0f, sy = 0.0f, tx = 0.0f, ty = 0.0f;
    const uint8_t *m = vbase ? xf_resolve(vbase, 64u) : NULL;
    if (m) {
        memcpy(&sx, m, 4u);
        memcpy(&sy, m + 20u, 4u);
        memcpy(&tx, m + 48u, 4u);
        memcpy(&ty, m + 52u, 4u);
    }
    g_pass.drawn++;
    for (unsigned k = 0; k < g_pass.ngroups; k++) {
        if (g_pass.grp[k].cb == cb && g_pass.grp[k].vbase == vbase &&
            g_pass.grp[k].tbase == tbase && g_pass.grp[k].verts == index_count &&
            g_pass.grp[k].insts == instance_count && g_pass.grp[k].sx == sx &&
            g_pass.grp[k].sy == sy && g_pass.grp[k].tx == tx && g_pass.grp[k].ty == ty) {
            g_pass.grp[k].draws++;
            return;
        }
    }
    if (g_pass.ngroups < P2_PASS_GROUPS) {
        g_pass.grp[g_pass.ngroups].cb = cb;
        g_pass.grp[g_pass.ngroups].vbase = vbase;
        g_pass.grp[g_pass.ngroups].tbase = tbase;
        g_pass.grp[g_pass.ngroups].verts = index_count;
        g_pass.grp[g_pass.ngroups].insts = instance_count;
        g_pass.grp[g_pass.ngroups].sx = sx;
        g_pass.grp[g_pass.ngroups].sy = sy;
        g_pass.grp[g_pass.ngroups].tx = tx;
        g_pass.grp[g_pass.ngroups].ty = ty;
        g_pass.grp[g_pass.ngroups].draws = 1;
        g_pass.ngroups++;
    } else {
        g_pass.lost++;
    }
}

/* Print the frame's groups in submit order and start the next frame. Called on the
 * submission that presents, so one printed block is one presented frame. The ortho is
 * resolved from the group's own V# base: mat[0] and mat[5] are the x and y scales. */
static void passes_flush(void)
{
    if (!passes_enabled() || !g_pass.drawn)
        return;
    static unsigned long frame_no;
    frame_no++;
    int print = (long)g_pass.printed < passes_frames();
    if (print) {
        g_pass.printed++;
        fprintf(stderr, "[passes] frame %lu: %lu draw(s) in %u group(s), flip %lu\n", frame_no,
                g_pass.drawn, g_pass.ngroups, p2_vo_flips());
        for (unsigned k = 0; k < g_pass.ngroups; k++) {
            int to_screen = xform_scanout_of((uint64_t)g_pass.grp[k].cb) >= 0;
            fprintf(stderr,
                    "[passes]   #%u x%-4lu -> CB 0x%08x%s  V# 0x%08x  T# 0x%08x  verts %-2u "
                    "inst %-2u  scale %g,%g  translate %g,%g\n",
                    k + 1, g_pass.grp[k].draws, g_pass.grp[k].cb,
                    to_screen ? " (present surface)" : "", g_pass.grp[k].vbase,
                    g_pass.grp[k].tbase, g_pass.grp[k].verts, g_pass.grp[k].insts,
                    (double)g_pass.grp[k].sx, (double)g_pass.grp[k].sy,
                    (double)g_pass.grp[k].tx, (double)g_pass.grp[k].ty);
        }
        if (g_pass.lost)
            fprintf(stderr, "[passes]   (%lu draw(s) did not fit the %u-group table)\n",
                    g_pass.lost, P2_PASS_GROUPS);
    }
    g_pass.drawn = 0;
    g_pass.ngroups = 0;
    g_pass.lost = 0;
}

/* Every register write the stream carries is kept, so the state at the draw is the
 * state the guest actually programmed in this buffer. The pass table needs the same
 * image even when the transform instrument is off. */
/* SPI_SHADER_USER_DATA_PS_0 is SH 0x0c and USER_DATA_VS_0 is 0x4c; these count the guest's
 * own SET_SH_REG packets over the whole run, so "is the window written" is answered from the
 * command stream rather than from the read that consumes it. */
static unsigned long g_sh_ps_pkts, g_sh_ps_nonzero, g_sh_vs_pkts, g_sh_vs_nonzero;


static int sh_dump_wanted(void)
{
    const char *v = getenv("P2_SH_DUMP");
    return v && v[0] == '1';
}

static void xform_sh_report(void)
{
    fprintf(stderr,
            "[sh] user-data writes over the run: PS window (0x0c-0x2b) %lu packet(s), %lu with a "
            "non-zero word; VS window (0x4c-0x6b) %lu packet(s), %lu with a non-zero word\n",
            g_sh_ps_pkts, g_sh_ps_nonzero, g_sh_vs_pkts, g_sh_vs_nonzero);
}

static void xform_track(unsigned op, const uint32_t *payload, uint32_t payload_words)
{
    if ((!xform_enabled() && !passes_enabled() && !xf_watch_word() && !shade_mode() &&
         !raster_mode() && !compose_mode()) ||
        payload_words < 1u)
        return;
    uint32_t reg = payload[0];
    if (op == 0x76u) { /* SET_SH_REG: the VS user data and the program bind */
        /* The guest's own packets, counted over the whole run: is the pixel user-data window
         * (SPI_SHADER_USER_DATA_PS_0 = 0x0c) ever written, and with what? These counters are
         * the answer to "did we latch it" that does not depend on any read path. */
        static unsigned long shown;

        /* The harness can end on a timeout path that skips atexit, so the counters are also
         * printed inline at a few draw numbers: the statement has to survive the run. */
        static unsigned long last_at;
        if (sh_dump_wanted() && (g_xf.draws / 50000u) != last_at) {
            last_at = g_xf.draws / 50000u;
            xform_sh_report();
        }
        int in_ps = reg >= 0x0cu && reg < 0x2cu;
        int in_vs = reg >= 0x4cu && reg < 0x6cu;
        int nz = 0;
        for (uint32_t i = 1; i < payload_words; i++)
            if (payload[i])
                nz = 1;
        if (in_ps) {
            g_sh_ps_pkts++;
            if (nz)
                g_sh_ps_nonzero++;
        }
        if (in_vs) {
            g_sh_vs_pkts++;
            if (nz)
                g_sh_vs_nonzero++;
        }
        const char *want = getenv("P2_SH_DUMP");
        /* `P2_SH_ONLY=<hex register>`: every write of one register, uncapped and in stream order,
         * so the moment a bind changes can be read against the draws around it. */
        {
            static long only = -2;
            if (only == -2) {
                const char *v = getenv("P2_SH_ONLY");
                only = (v && v[0]) ? strtol(v, NULL, 16) : 0;
            }
            if (only > 0 && (long)reg == only) {
                fprintf(stderr, "[sh] SET_SH_REG 0x%02x +%u:", reg, payload_words - 1u);
                for (uint32_t i = 1; i < payload_words; i++)
                    fprintf(stderr, " %08x", payload[i]);
                fprintf(stderr, "  (draw %lu)", g_xf.draws);
                /* The bound buffer's own first 16 bytes, read at the moment of the bind: what the
                 * binding points at now, against what the draw finds there when it executes. */
                if ((long)reg == 0x54l && payload_words >= 2u) {
                    const uint32_t lo = payload[1], hi = payload_words >= 3u ? payload[2] : 0u;
                    const uint64_t base = (uint64_t)lo | ((uint64_t)(hi & 0xFFu) << 32);
                    const uint8_t *raw = xf_resolve(base, 64u);
                    if (raw) {
                        uint32_t w0[4];
                        memcpy(w0, raw, sizeof(w0));
                        fprintf(stderr, " [%08x %08x %08x %08x]", w0[0], w0[1], w0[2], w0[3]);
                    } else {
                        fprintf(stderr, " [unresolved base %08llx]", (unsigned long long)base);
                    }
                }
                fprintf(stderr, "\n");
            }
        }
        if (want && want[0] == '1' && nz && shown++ < 60u) {
            fprintf(stderr, "[sh] SET_SH_REG 0x%02x +%u:", reg, payload_words - 1u);
            for (uint32_t i = 1; i < payload_words; i++)
                fprintf(stderr, " %08x", payload[i]);
            fprintf(stderr, "  (draw %lu)\n", g_xf.draws);
        }
        for (uint32_t i = 1; i < payload_words; i++) {
            uint32_t r = reg + i - 1u;
            if (r < P2_XF_SHREGS)
                g_xf.sh[r] = payload[i];
        }
    } else if (op == 0x69u) { /* SET_CONTEXT_REG */
        for (uint32_t i = 1; i < payload_words; i++) {
            uint32_t r = reg + i - 1u;
            if (r >= 0x4000u)
                continue;
            /* The pixel and vertex stages' viewport lives at 0x210F..0x2112, above the old limit;
             * dropping those registers left the transform to the target-size fallback. */
            g_xf.ctx[r] = payload[i];
            g_xf.ctx_written[r] = 1u;
            {
                /* Which context registers the guest writes at all, each printed once: the register
                 * list is the map of the state the port can read, and a per-sprite rectangle can only
                 * come from one of them. */
                static uint8_t seen[0x4000];
                if (getenv("P2_GPU_CTXREGS") && r < 0x4000u && !seen[r]) {
                    seen[r] = 1;
                    fprintf(stderr, "[ctx] draw %lu: reg 0x%03x = 0x%08x (first write)\n",
                            g_xf.draws, r, payload[i]);
                }
            }
            {
                static unsigned shown;
                const char *want = getenv("P2_GPU_CTXREGS");
                if (want && want[0] == '1' && r >= 0x310u && r < 0x330u && shown++ < 120u)
                    fprintf(stderr, "[ctx] draw %lu: reg 0x%03x = 0x%08x\n", g_xf.draws, r,
                            payload[i]);
            }
        }
    } else if (op == 0x79u) { /* SET_UCONFIG_REG: VGT_PRIMITIVE_TYPE lives at 0x242 */
        for (uint32_t i = 1; i < payload_words; i++) {
            uint32_t r = reg + i - 1u;
            if (r < 0x400u) {
                g_xf.uc[r] = payload[i];
                /* Every VGT uconfig register the guest writes, printed once: a per-draw vertex base
                 * (VGT_DMA_BASE / VGT_DMA_INDEX_OFFSET) is the only state that could give two draws
                 * with identical descriptors different vertices. Measured: 0x242 is the only one,
                 * so this engine never moves the vertex base through uconfig. */
                static uint8_t seen_uc[0x400];
                if (getenv("P2_GPU_CTXREGS") && r < 0x400u && !seen_uc[r]) {
                    seen_uc[r] = 1;
                    fprintf(stderr, "[uctx] draw %lu: uconfig 0x%03x = 0x%08x (first write)\n",
                            g_xf.draws, r, payload[i]);
                }
            }
        }
    }
}

/* A GCN buffer resource descriptor. DW0/DW1 carry the base address, DW2 the record
 * count and DW3 the data format (docs/GRAPHICS.md records the layout). */
typedef struct {
    uint64_t base;
    uint32_t num_records;
    uint32_t format;
} xf_sharp;

static xf_sharp xf_read_sharp(const uint32_t *d)
{
    xf_sharp s;
    /* The guest's GPU addresses are 32-bit truncations of the pool address (the
     * libkernel resolver already applies that rule), so DW0 alone names the
     * buffer and DW1's high half is not used to widen it here. */
    s.base = d[0];
    s.num_records = d[2];
    s.format = d[3];
    return s;
}

static const uint8_t *xf_resolve(uint64_t addr, uint64_t len)
{
    const uint8_t *p = p2_direct_resolve(addr, len);
    if (!p)
        p = p2_heap_resolve_gpu(addr, len);
    return p;
}

/* The high byte the process's GPU mappings share (0x7f on this machine), read from a
 * mapped direct pool. A 256-byte-unit base drops it; see xf_resolve_gcn. */
static uint64_t xf_map_tag(void)
{
    uint64_t base = 0, len = 0;
    for (unsigned i = 0; i < 16u; i++)
        if (p2_direct_pool_host(i, &base, &len) && base)
            return base & 0xff0000000000ull;
    return 0;
}

/* cb_color0_base and a texture base are 256-byte units: measured, the guest writes
 * 0xcc71bf80 for the surface at host 0x7fcc71bf8000. Shifting the unit back recovers
 * 0xcc71bf8000, which is not mapped, because the byte the shift cannot carry (0x7f)
 * is the mapping tag. This tries the word as given, then the shifted word with the
 * tag put back, then the bare shifted word. The order is the guest's own: a value
 * that already resolves as a byte address is not a unit. */
static const uint8_t *xf_resolve_gcn(uint32_t base, uint64_t len)
{
    /* One resolver for every caller: the extent comes from the address alone, so the sampler, the
     * texture inventory, the dumps and the watch all see the same bytes for the same word. Before
     * this, the sampler had its own order (xf_resolve first) and the inventory another
     * (xf_resolve_gcn_ex), and on the atlas T# base they landed in different extents (measured (mx):
     * 64 KiB read zeros, 1 MiB read 91,406 non-filler dwords). */
    uint64_t n = len;
    return xf_resolve_gcn_sized(base, &n, NULL);
}

static void xf_print_dwords(const uint8_t *p, unsigned n, const char *what)
{
    fprintf(stderr, "[xform] %s:", what);
    for (unsigned i = 0; i < n; i++) {
        uint32_t v;
        memcpy(&v, p + i * 4u, 4u);
        fprintf(stderr, " %08x", v);
    }
    fprintf(stderr, "\n");
}

static void xf_print_floats(const uint8_t *p, unsigned n, const char *what)
{
    fprintf(stderr, "[xform] %s:", what);
    for (unsigned i = 0; i < n; i++) {
        float f;
        memcpy(&f, p + i * 4u, 4u);
        fprintf(stderr, " %.6g", (double)f);
    }
    fprintf(stderr, "\n");
}

/* The four inputs the offline tool needs, as files: the bound vertex program, the
 * constant buffer its four loads read, the vertex records the draw fetches, and the
 * draw's numbers. tools/gpu_xform.py decodes and runs the program over those bytes
 * independently of this file, so the transform is checked by a second implementation
 * rather than by the one that printed it. */
static void xf_write(const char *name, const void *data, size_t len)
{
    const char *dir = gpu_dump_dir("work/xform");
    mkdir(dir, 0777);
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    fwrite(data, 1, len, f);
    fclose(f);
}

static void xf_dump_artifacts(const uint8_t *verts, unsigned vcount, unsigned stride,
                              const uint8_t *constants, uint64_t prog, uint32_t indices,
                              uint32_t instances)
{
    xf_write("vertices.bin", verts, (size_t)vcount * stride);
    xf_write("constants.bin", constants, 64u);
    if (prog) {
        /* Resolve as much of the program as the pool covers, the same way the shader
         * dump does: an address near the end of a pool yields a short copy, not a read
         * past it. */
        uint64_t want = 0x400u;
        const uint8_t *code = xf_resolve(prog, want);
        while (!code && want > 0x100u) {
            want >>= 1;
            code = xf_resolve(prog, want);
        }
        if (code) {
            /* Trim at S_ENDPGM (0xbf810000) so the tool never reads a neighbour program. */
            size_t words = (size_t)(want / 4u);
            for (size_t i = 0; i < words; i++) {
                uint32_t dw;
                memcpy(&dw, code + i * 4u, 4u);
                if (dw == 0xbf810000u) {
                    words = i + 1u;
                    break;
                }
            }
            xf_write("vs.bin", code, words * 4u);
        }
    }
    char text[256];
    int n = snprintf(text, sizeof(text),
                     "indices=%u\ninstances=%u\nstride=%u\nvertices=%u\nprimitive=%u\n",
                     indices, instances, stride, vcount, g_xf.uc[0x242]);
    (void)n;
    xf_write("draw.txt", text, strlen(text));
}

/* ---- P2_GPU_RASTER: primitives, viewport, the pixel stage and written colour ---- *
 *
 * `P2_GPU_RASTER=1` carries a fetched draw all the way to memory: it assembles the
 * strip its indices describe, applies the viewport the guest itself programmes
 * (`PA_CL_VPORT_XSCALE` 0x10f .. `PA_CL_VPORT_ZOFFSET` 0x114), shades every covered
 * pixel centre with the draw's colour and writes RGBA into the render target the
 * draw's context registers name (`CB_COLOR0_BASE` 0x318). It stays out of the default
 * path, and it writes nothing unless both P2_GPU_XFORM and P2_GPU_RASTER are set.
 *
 * The colour is a reading of the guest's own data, never an invented shade: the draw's
 * vertex records carry a 16-byte attribute at +16 (the buffer format word
 * 0x2006f3ac describes it), and that block's four bytes are the colour channels the
 * program exports and the pixel stage packs. When those channels are black the draw
 * paints black and this stage reports it instead of substituting a colour.
 */
/* 0 = off, 1 = the guest's own colour, 2 = the same pipeline with a diagnostic
 * magenta, which exists only because at this point in the guest's execution the
 * pixel stage has no resources at all and its own colour is black: 2 lets the
 * geometry and placement be seen and measured without claiming the guest drew it. */
static int raster_mode(void)
{
    static int mode = -1;
    if (mode < 0) {
        const char *v = getenv("P2_GPU_RASTER");
        mode = (v && v[0]) ? (int)strtol(v, NULL, 0) : 0;
        if (mode < 0 || mode > 2)
            mode = mode ? 1 : 0;
    }
    return mode;
}

/* The three descriptor windows the guest writes into the VS user data, in the order
 * they were found on the buffer. */
static const unsigned g_xf_windows[3] = {0x4c, 0x50, 0x54};

/* The last draw this stage carried to written colour, for the run report. */
static struct {
    unsigned long draw;
    unsigned triangles;
    unsigned long covered;
    int min_x, min_y, max_x, max_y;
    uint32_t colour;
    int wrote;
} g_raster;

static float xf_ctx_float(unsigned reg)
{
    float f;
    memcpy(&f, &g_xf.ctx[reg], 4u);
    return f;
}

/* Assembles one draw's strip, transforms it by the guest's viewport, shades each
 * covered pixel centre and stores the colour into the draw's render target. */
static void xf_raster_draw(unsigned long draw_no, unsigned vstride, uint32_t vcount,
                           const uint8_t *vbase, const float clip[][4], uint32_t indices,
                           uint32_t instances)
{
    uint32_t w = 0, h = 0, pitch = 0;
    if (p2_vo_surface(&w, &h, &pitch) != 0 || !w || !h) {
        fprintf(stderr, "[raster] draw #%lu: no registered scanout surface to measure against\n",
                draw_no);
        return;
    }
    uint8_t colour[4];
    memcpy(colour, vbase + 16, 4u);
    uint32_t colour_dword;
    memcpy(&colour_dword, colour, 4u);
    /* The solid pixel stage interpolates the vertex colour; it does not paint the whole
     * draw with vertex 0's value. This engine's batches carry more than one quad (the
     * measured 6-vertex batch is a black clear at z=0 followed by white vertices at
     * z=0.5), so reading only +16 of the first record paints the clear's black over the
     * content that follows. Each record's colour is read here and interpolated with the
     * same barycentrics the coverage uses. */
    float vcol[P2_XF_MAX_VERTICES][4];
    unsigned vnb = 0;
    for (uint32_t v = 0; v < vcount; v++) {
        float fc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        if (!xf_fetch(g_xf_attr_tab, 2u, v, fc))
            continue;
        for (unsigned k = 0; k < 4u; k++)
            vcol[v][k] = fc[k];
        if (fc[0] > 0.0f || fc[1] > 0.0f || fc[2] > 0.0f)
            vnb++;
    }
    int diagnostic = raster_mode() == 2;
    uint32_t ps_ud = 0;
    for (unsigned r = 0x0cu; r < 0x18u; r++)
        ps_ud |= g_xf.sh[r];
    if (diagnostic) {
        colour[0] = 0xFF; /* R */
        colour[1] = 0x00; /* G */
        colour[2] = 0xFF; /* B */
        colour[3] = 0xFF; /* A */
        colour_dword = 0xFF00FFFFu;
    }
    /* PA_CL_VPORT_XSCALE..ZOFFSET, as the guest wrote them; a zero field falls back to
     * the scanout size, which is the viewport the guest's own matrix already implies. */
    float xs = xf_ctx_float(0x10Fu), xo = xf_ctx_float(0x110u);
    float ys = xf_ctx_float(0x111u), yo = xf_ctx_float(0x112u);
    if (xs == 0.0f) xs = (float)w * 0.5f;
    if (ys == 0.0f) ys = -(float)h * 0.5f;
    if (xo == 0.0f) xo = (float)w * 0.5f;
    if (yo == 0.0f) yo = (float)h * 0.5f;
    float sx[P2_XF_MAX_VERTICES], sy[P2_XF_MAX_VERTICES];
    for (uint32_t v = 0; v < vcount; v++) {
        sx[v] = clip[v][0] * xs + xo;
        sy[v] = clip[v][1] * ys + yo;
    }
    /* CB_COLOR0_BASE is an address in 256-byte units; that is how the guest names the
     * surface it draws into, and the same memory sceVideoOutSubmitFlip presents. */
    /* The edge of what the guest calls CB_COLOR0_BASE: this engine's value already is a
     * full 32-bit GPU address (it resolves as given), so it is used as it stands and the
     * GCN 256-byte-unit reading is only tried when that does not resolve. */
    uint64_t target = (uint64_t)g_xf.ctx[0x318];
    const char *unit = "as a full 32-bit address";
    uint8_t *surf = NULL;
    /* A draw whose target names a registered buffer writes the surface a flip presents:
     * the guest's own routing, read from its own register, so the pixels go where the
     * guest put them rather than into a surface chosen here. */
    int presented = xform_scanout_of(target);
    if (presented >= 0) {
        uint64_t reg = 0;
        if (p2_vo_buffer_address(presented, &reg) == 0 && reg) {
            surf = (uint8_t *)(uintptr_t)reg;
            target = reg;
            unit = "the buffer a flip presents";
        }
    }
    /* CB_COLOR0_BASE is a 256-byte unit in GCN, so the shifted reading is tried first and
     * the unshifted one only if that does not land in a mapped pool (this engine's other
     * descriptors are already full 32-bit addresses, so both have to be tried). The whole
     * surface is asked for first, then only its first page: a pool that covers the base but
     * whose recorded extent is smaller than the surface still names the memory the guest
     * draws into, and the guest's pitch says how far it writes. */
    if (presented < 0 && target) {
        /* The guest's own routing: the 256-byte unit with the mapping tag restored, and
         * the whole surface asked for first so a pool that covers only its first page is
         * still accepted. */
        surf = (uint8_t *)(uintptr_t)xf_resolve_gcn((uint32_t)target, (uint64_t)pitch * h);
        if (!surf)
            surf = (uint8_t *)(uintptr_t)xf_resolve_gcn((uint32_t)target, 0x1000u);
        if (surf)
            unit = "the 256-byte-unit base with the mapping tag restored";
    }
    fprintf(stderr,
            "[raster] draw #%lu: %u index(es) x %u instance(s), %u triangle(s) (primitive "
            "%u%s), %u-byte vertices, viewport xscale %g xoffset %g yscale %g yoffset %g, "
            "target 0x%llx %ux%u pitch %u: %s\n",
            draw_no, indices, instances, vcount >= 3 ? vcount - 2 : 0, g_xf.uc[0x242],
            g_xf.uc[0x242] == 6 ? " = strip" : "", vstride, (double)xs, (double)xo,
            (double)ys, (double)yo, (unsigned long long)target, w, h, pitch,
            presented >= 0 ? "is the presented surface"
                           : (surf ? "resolves" : "does not resolve"));
    fprintf(stderr,
            "[raster] draw #%lu: pixel stage: PS user data SH 0c..17 %s; PS inputs are the VS's "
            "EXPORT 32 (v12..v15, never written by the program) and 33 (v8,v9,v4,v5, with v4/v5 "
            "set to -1 after their last use), so %s\n",
            draw_no, ps_ud ? "is not all zero" : "is all zero (no texture, sampler or constant bound)",
            ps_ud ? "the colour comes from those resources"
                  : "the packed colour is 00000000: the draw paints transparent black");
    fprintf(stderr, "[raster] draw #%lu: colour attribute %08x -> bytes (%u, %u, %u, %u)%s%s\n",
            draw_no, colour_dword, colour[0], colour[1], colour[2], colour[3],
            (colour[0] | colour[1] | colour[2]) ? "" : "  black",
            diagnostic ? "  DIAGNOSTIC (not the guest's colour; P2_GPU_RASTER=2)" : "");
    if (!surf)
        return;
    unsigned long covered = 0;
    int minx = (int)w, miny = (int)h, maxx = -1, maxy = -1;
    for (uint32_t t = 0; t + 2u < vcount; t++) {
        uint32_t i0 = t, i1 = t + 1, i2 = t + 2;
        float ax = sx[i0], ay = sy[i0], bx = sx[i1], by = sy[i1], cx2 = sx[i2], cy2 = sy[i2];
        float area = (bx - ax) * (cy2 - ay) - (by - ay) * (cx2 - ax);
        if (area == 0.0f)
            continue;
        int x0 = (int)floorf(fminf(ax, fminf(bx, cx2)));
        int x1 = (int)ceilf(fmaxf(ax, fmaxf(bx, cx2)));
        int y0 = (int)floorf(fminf(ay, fminf(by, cy2)));
        int y1 = (int)ceilf(fmaxf(ay, fmaxf(by, cy2)));
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > (int)w) x1 = (int)w;
        if (y1 > (int)h) y1 = (int)h;
        for (int y = y0; y < y1; y++) {
            for (int x = x0; x < x1; x++) {
                float px = (float)x + 0.5f, py = (float)y + 0.5f;
                /* Edge functions, both windings accepted: the strip's winding is the
                 * guest's, and this stage does no culling. */
                float e0 = ((cx2 - bx) * (py - by) - (cy2 - by) * (px - bx)) / area;
                float e1 = ((ax - cx2) * (py - cy2) - (ay - cy2) * (px - cx2)) / area;
                float e2 = ((bx - ax) * (py - ay) - (by - ay) * (px - ax)) / area;
                if ((e0 < 0.0f || e1 < 0.0f || e2 < 0.0f) &&
                    (e0 > 0.0f || e1 > 0.0f || e2 > 0.0f))
                    continue;
                uint8_t *dst = surf + (size_t)y * pitch + (size_t)x * 4u;
                float cr[4];
                for (int k = 0; k < 4; k++) {
                    float f = e0 * vcol[i0][k] + e1 * vcol[i1][k] + e2 * vcol[i2][k];
                    if (f < 0.0f) f = 0.0f;
                    if (f > 1.0f) f = 1.0f;
                    cr[k] = f;
                }
                dst[0] = (uint8_t)(cr[0] * 255.0f + 0.5f);
                dst[1] = (uint8_t)(cr[1] * 255.0f + 0.5f);
                dst[2] = (uint8_t)(cr[2] * 255.0f + 0.5f);
                dst[3] = (uint8_t)(cr[3] * 255.0f + 0.5f);
                covered++;
                if (x < minx) minx = x;
                if (x > maxx) maxx = x;
                if (y < miny) miny = y;
                if (y > maxy) maxy = y;
            }
        }
    }
    g_raster.draw = draw_no;
    g_raster.triangles = vcount >= 3 ? vcount - 2 : 0;
    g_raster.covered = covered;
    g_raster.min_x = minx;
    g_raster.min_y = miny;
    g_raster.max_x = maxx;
    g_raster.max_y = maxy;
    g_raster.colour = colour_dword;
    g_raster.wrote = covered ? 1 : 0;
            /* The guest's target does not always sit in a pool this runtime mapped (measured: the
     * same draw resolves in some runs and not in others), so when it does not the write goes
     * to a staging surface of the same geometry. That keeps the measurement repeatable and
     * says which memory was written, instead of silently writing nowhere. */
    uint8_t *staging = NULL;
    if (!surf) {
        staging = (uint8_t *)calloc(1, (size_t)pitch * h);
        if (!staging) {
            fprintf(stderr, "[raster] draw #%lu: target 0x%llx %s and no staging surface\n",
                    draw_no, (unsigned long long)target, unit);
            return;
        }
        surf = staging;
    }
    fprintf(stderr,
            "[raster] draw #%lu: %lu sample(s) covered, bbox (%d,%d)-(%d,%d), %lu pixel(s) "
            "written to 0x%llx (%s%s)\n",
            draw_no, covered, minx, miny, maxx, maxy, covered, (unsigned long long)target, unit,
            staging ? ", does not resolve: staging surface of the same geometry" : "");
    /* Read the target back and check the written pixels carry the interpolated colour the
     * draw computed, and count how many are non-black: the same placement check as
     * before, now against per-vertex colour rather than one constant. */
    {
        unsigned long found = 0, nonblack = 0;
        int rx0 = (int)w, ry0 = (int)h, rx1 = -1, ry1 = -1;
        for (uint32_t t = 0; t + 2u < vcount; t++) {
            uint32_t i0 = t, i1 = t + 1, i2 = t + 2;
            float ax = sx[i0], ay = sy[i0], bx = sx[i1], by = sy[i1], cx2 = sx[i2], cy2 = sy[i2];
            float area = (bx - ax) * (cy2 - ay) - (by - ay) * (cx2 - ax);
            if (area == 0.0f)
                continue;
            int x0 = (int)floorf(fminf(ax, fminf(bx, cx2)));
            int x1 = (int)ceilf(fmaxf(ax, fmaxf(bx, cx2)));
            int y0 = (int)floorf(fminf(ay, fminf(by, cy2)));
            int y1 = (int)ceilf(fmaxf(ay, fmaxf(by, cy2)));
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > (int)w) x1 = (int)w;
            if (y1 > (int)h) y1 = (int)h;
            for (int y = y0; y < y1; y++) {
                for (int x = x0; x < x1; x++) {
                    float px = (float)x + 0.5f, py = (float)y + 0.5f;
                    float e0 = ((cx2 - bx) * (py - by) - (cy2 - by) * (px - bx)) / area;
                    float e1 = ((ax - cx2) * (py - cy2) - (ay - cy2) * (px - cx2)) / area;
                    float e2 = ((bx - ax) * (py - ay) - (by - ay) * (px - ax)) / area;
                    if ((e0 < 0.0f || e1 < 0.0f || e2 < 0.0f) &&
                        (e0 > 0.0f || e1 > 0.0f || e2 > 0.0f))
                        continue;
                    uint8_t want[4];
                    for (int k = 0; k < 4; k++) {
                        float f = e0 * vcol[i0][k] + e1 * vcol[i1][k] + e2 * vcol[i2][k];
                        if (f < 0.0f) f = 0.0f;
                        if (f > 1.0f) f = 1.0f;
                        want[k] = (uint8_t)(f * 255.0f + 0.5f);
                    }
                    const uint8_t *p = surf + (size_t)y * pitch + (size_t)x * 4u;
                    if (p[0] != want[0] || p[1] != want[1] || p[2] != want[2] ||
                        p[3] != want[3])
                        continue;
                    found++;
                    if (want[0] | want[1] | want[2])
                        nonblack++;
                    if (x < rx0) rx0 = x;
                    if (x > rx1) rx1 = x;
                    if (y < ry0) ry0 = y;
                    if (y > ry1) ry1 = y;
                }
            }
        }
        fprintf(stderr,
                "[raster] draw #%lu: %u/%u vertex/vertices non-black; target readback: %lu "
                "pixel(s) match the interpolated vertex colour (%lu non-black) at bbox "
                "(%d,%d)-(%d,%d): %s\n",
                draw_no, vnb, vcount, found, nonblack, rx0, ry0, rx1, ry1,
                (found == covered && rx0 == minx && ry0 == miny && rx1 == maxx && ry1 == maxy)
                    ? "matches the assembled coverage and its bounding box"
                    : "DOES NOT match the assembled coverage");
        free(staging);
    }
    if (draw_no == 1) {
        char text[256];
        int n = snprintf(text, sizeof(text), "colour=%08x\ncoverage=%lu\nbbox=%d,%d,%d,%d\n"
                                            "xscale=%g\nxoffset=%g\nyscale=%g\nyoffset=%g\n"
                                            "width=%u\nheight=%u\npitch=%u\ntarget=%llx\n",
                         colour_dword, covered, minx, miny, maxx, maxy, (double)xs, (double)xo,
                         (double)ys, (double)yo, w, h, pitch, (unsigned long long)target);
        (void)n;
        xf_write("raster.txt", text, strlen(text));
    }
}

/* Resolves the draw's two user-data pointers: s0:s1 and s2:s3. */
static void xf_pointers(uint64_t out[2])
{
    out[0] = ((uint64_t)g_xf.sh[0x4d] << 32) | g_xf.sh[0x4c];
    out[1] = ((uint64_t)g_xf.sh[0x4f] << 32) | g_xf.sh[0x4e];
}

/* Every distinct colour target the draws in a run name, compared with the buffers the
 * guest registered for presentation. This is the routing question asked of the data:
 * does any draw in the whole list write the surface a flip presents? A draw's
 * CB_COLOR0_BASE is compared as the value given and as its low 32 bits, because the
 * engine names scanout with its own pointer (the flip path is handed that pointer) while
 * the GPU descriptors use the truncated form. */
static uint64_t g_targets[16];
static unsigned long g_target_draws[16];
static unsigned g_target_count;
static unsigned long g_target_scanout;

/* Which presented buffer a colour target names, or -1. Measured (dt): the composition
 * draws in this engine store the scanout address in 256-byte units - draw #8's
 * CB_COLOR0_BASE 0x98947680 shifted left by 8 is 0x9894768000, whose low 32 bits are the
 * word 0x94768000 the guest registered for buffer 0, and draw #47's 0x98931600 is buffer
 * 1 the same way - so that reading is compared first, with the value as given and its
 * low 32 bits after it. */
static int xform_scanout_of(uint64_t target)
{
    uint64_t reg = 0;
    for (int b = 0; b < 8; b++) {
        if (p2_vo_buffer_address(b, &reg) != 0)
            break;
        if ((uint32_t)(target << 8) == (uint32_t)reg || target == reg ||
            (uint32_t)target == (uint32_t)reg)
            return b;
    }
    return -1;
}

static void xf_write(const char *name, const void *data, size_t len);

static void xform_note_target(unsigned long draw_no)
{
    uint64_t target = (uint64_t)g_xf.ctx[0x318];
    int matched = xform_scanout_of(target);
    for (unsigned i = 0; i < g_target_count; i++) {
        if (g_targets[i] == target) {
            g_target_draws[i]++;
            if (matched >= 0)
                g_target_scanout++;
            return;
        }
    }
    if (g_target_count >= 16u)
        return;
    g_targets[g_target_count] = target;
    g_target_draws[g_target_count] = 1;
    g_target_count++;
    if (matched >= 0)
        g_target_scanout++;
    uint64_t r0 = 0;
    uint64_t r1 = 0;
    p2_vo_buffer_address(0, &r0);
    p2_vo_buffer_address(1, &r1);
    /* The same evidence as a file, so tools/gpu_targets.py can re-derive the routing
     * offline from these words instead of reading the log. */
    {
        uint32_t sw = 0, sh = 0, spitch = 0;
        p2_vo_surface(&sw, &sh, &spitch);
        char text[1024];
        int n = snprintf(text, sizeof(text),
                         "draw=%lu\ntarget=%llx\nscanout=%d\nbuffer=%d\nbuffer0=%llx\n"
                         "buffer1=%llx\nwidth=%u\nheight=%u\npitch=%u\n",
                         draw_no, (unsigned long long)target, matched >= 0 ? 1 : 0, matched,
                         (unsigned long long)r0, (unsigned long long)r1, sw, sh, spitch);
        if (n > 0)
            xf_write("targets.txt", text, (size_t)n < sizeof(text) ? (size_t)n : sizeof(text));
    }
    if (matched >= 0) {
        uint64_t vs = ((uint64_t)g_xf.sh[0x48] << 8) | ((uint64_t)(g_xf.sh[0x49] & 0xFFu) << 40);
        uint64_t ps = ((uint64_t)g_xf.sh[0x08] << 8) | ((uint64_t)(g_xf.sh[0x09] & 0xFFu) << 40);
        xf_sharp t = xf_read_sharp(&g_xf.sh[0x0c]);
        const uint8_t *tp = t.base ? xf_resolve(t.base, 16u) : NULL;
        fprintf(stderr, "[bind] draw #%lu: VS 0x%llx PS 0x%llx | T# base 0x%llx rec %u fmt %08x %s\n",
                draw_no, (unsigned long long)vs, (unsigned long long)ps,
                (unsigned long long)t.base, t.num_records, t.format,
                tp ? "resolves" : "not guest memory");
        fprintf(stderr, "[bind] draw #%lu: PS SH 0c..17 =", draw_no);
        for (unsigned r = 0x0c; r < 0x18; r++)
            fprintf(stderr, " %08x", g_xf.sh[r]);
        fprintf(stderr, "\n");
        for (unsigned k = 0; k < 3u; k++) {
            xf_sharp s = xf_read_sharp(&g_xf.sh[g_xf_windows[k]]);
            fprintf(stderr, "[bind] draw #%lu: window SH %02x = {base 0x%llx, rec %u, fmt %08x}\n",
                    draw_no, g_xf_windows[k], (unsigned long long)s.base, s.num_records,
                    s.format);
        }
        /* The user-data region the vertex program's SMRD loads address, as descriptors: this
         * is the table the per-draw binding has to read instead of the fixed 16-record rule. */
        {
            uint64_t ud = ((uint64_t)g_xf.sh[0x4d] << 32) | g_xf.sh[0x4c];
            /* The pointer can sit at the end of its page, where a 128-byte window does not
             * resolve but the descriptors themselves do: ask for less before giving up. */
            const uint8_t *up = NULL;
            for (uint64_t want = 0x80u; ud && !up && want >= 0x10u; want >>= 1)
                up = xf_resolve(ud, want);
            fprintf(stderr, "[bind] draw #%lu: user data 0x%llx: %s\n", draw_no,
                    (unsigned long long)ud, up ? "resolves" : "not guest memory");
            for (unsigned k = 0; up && k < 4u; k++) {
                uint32_t d[4];
                memcpy(d, up + k * 16u, 16u);
                const uint8_t *p = d[0] ? xf_resolve(d[0], 0x40u) : NULL;
                fprintf(stderr,
                        "[bind] draw #%lu: udesc[%u] = {%08x %08x %08x %08x} base %s", draw_no, k,
                        d[0], d[1], d[2], d[3], p ? "resolves" : "not guest memory");
                if (p) {
                    fprintf(stderr, ":");
                    for (unsigned j = 0; j < 8u; j++) {
                        uint32_t v;
                        memcpy(&v, p + j * 4u, 4u);
                        fprintf(stderr, " %08x", v);
                    }
                }
                fprintf(stderr, "\n");
            }
        }
    }
    fprintf(stderr,
            "[target] draw #%lu: CB_COLOR0_BASE 0x%llx is %s (registered buffers 0x%llx, 0x%llx "
            "-> words 0x%08x, 0x%08x)\n",
            draw_no, (unsigned long long)target,
            matched >= 0 ? "the surface a flip presents" : "an offscreen allocation",
            (unsigned long long)r0, (unsigned long long)r1, (uint32_t)r0, (uint32_t)r1);
}

/* ---- P2_GPU_DRAWLOG: the state each draw in the first frames binds ------- *
 *
 * The per-draw binding question (docs/BOOTLOG.md (dv)) is answered by the register
 * image at the draw, not by the packet order in the buffer: the engine caches state,
 * so which program, colour target and descriptors are live at an `IT_DRAW_INDEX_AUTO`
 * is only visible in the accumulated image. This gate prints, for the first draws of a
 * run, the two programs, the colour target and its info word, both user-data blocks,
 * the viewport, and both readings of the pixel stage's resource descriptor - the word
 * as written and the same word shifted by 8 (the unit this engine uses for colour
 * targets). Each reading is resolved and summarised (non-zero dwords of the first 1 KiB
 * and a hash), because only one of them can point at the surface the guest filled. It
 * writes nothing and is off unless P2_GPU_DRAWLOG is set. */
static int drawlog_enabled(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("P2_GPU_DRAWLOG");
        v = e && *e && *e != '0';
    }
    return v;
}

static void drawlog_probe(const char *label, uint64_t addr, unsigned long draw_no)
{
    const uint8_t *p = addr ? xf_resolve(addr, 0x400u) : NULL;
    if (!p && addr)
        p = xf_resolve(addr, 0x40u);
    if (!p) {
        fprintf(stderr, "[draw] #%lu: %s 0x%llx does not resolve\n", draw_no, label,
                (unsigned long long)addr);
        return;
    }
    unsigned nz = 0;
    uint32_t h = 2166136261u;
    for (unsigned i = 0; i < 256u; i++) {
        uint32_t v;
        memcpy(&v, p + i * 4u, 4u);
        if (v)
            nz++;
        h = (h ^ v) * 16777619u;
    }
    fprintf(stderr, "[draw] #%lu: %s 0x%llx resolves: %u/256 non-zero dword(s), hash %08x,",
            draw_no, label, (unsigned long long)addr, nz, h);
    for (unsigned i = 0; i < 4u; i++) {
        uint32_t v;
        memcpy(&v, p + i * 4u, 4u);
        fprintf(stderr, " %08x", v);
    }
    fprintf(stderr, "\n");
}

static void drawlog_note(unsigned long draw_no, unsigned index_count, unsigned instance_count)
{
    if (!drawlog_enabled() || draw_no > 16u)
        return;
    uint64_t vs = ((uint64_t)g_xf.sh[0x48] << 8) | ((uint64_t)(g_xf.sh[0x49] & 0xFFu) << 40);
    uint64_t ps = ((uint64_t)g_xf.sh[0x08] << 8) | ((uint64_t)(g_xf.sh[0x09] & 0xFFu) << 40);
    fprintf(stderr,
            "[draw] #%lu: %u index(es) x %u instance(s), primitive %u; CB 0x%08x info 0x%08x "
            "attrib 0x%08x; VS 0x%llx PS 0x%llx\n",
            draw_no, index_count, instance_count, g_xf.uc[0x242], g_xf.ctx[0x318],
            g_xf.ctx[0x31c], g_xf.ctx[0x31d], (unsigned long long)vs, (unsigned long long)ps);
    fprintf(stderr, "[draw] #%lu: viewport %g %g %g %g\n", draw_no, (double)xf_ctx_float(0x10f),
            (double)xf_ctx_float(0x110), (double)xf_ctx_float(0x111),
            (double)xf_ctx_float(0x112));
    fprintf(stderr, "[draw] #%lu: PS s0..s15 =", draw_no);
    for (unsigned r = 0x0c; r < 0x1c; r++)
        fprintf(stderr, " %08x", g_xf.sh[r]);
    fprintf(stderr, "\n[draw] #%lu: VS s0..s15 =", draw_no);
    for (unsigned r = 0x4c; r < 0x5c; r++)
        fprintf(stderr, " %08x", g_xf.sh[r]);
    fprintf(stderr, "\n");
    /* The pixel stage's resource descriptor: the shader's IMAGE_SAMPLE names the SGPR
     * base, so all four plausible 4-dword slots (s0, s4, s8, s12) are printed with both
     * readings of their base word. */
    for (unsigned base = 0; base < 16u; base += 4u) {
        const uint32_t *d = &g_xf.sh[0x0c + base];
        if (!d[0] && !d[1] && !d[2] && !d[3])
            continue;
        fprintf(stderr, "[draw] #%lu: PS s%u..s%u = {%08x %08x %08x %08x}\n", draw_no, base,
                base + 3u, d[0], d[1], d[2], d[3]);
        char label[48];
        snprintf(label, sizeof(label), "  s%u base as written", base);
        drawlog_probe(label, d[0], draw_no);
        snprintf(label, sizeof(label), "  s%u base << 8", base);
        drawlog_probe(label, ((uint64_t)d[0] << 8) & 0xffffffffu, draw_no);
    }
    for (unsigned base = 0; base < 16u; base += 4u) {
        const uint32_t *d = &g_xf.sh[0x4c + base];
        if (!d[0] && !d[1] && !d[2] && !d[3])
            continue;
        fprintf(stderr, "[draw] #%lu: VS s%u..s%u = {%08x %08x %08x %08x}\n", draw_no, base,
                base + 3u, d[0], d[1], d[2], d[3]);
    }
    drawlog_probe("CB target << 8", ((uint64_t)g_xf.ctx[0x318] << 8) & 0xffffffffu, draw_no);
}

/* ---- P2_GPU_SHADE: the composition draw's own descriptors, sampled ---------- *
 *
 * The mapping this stage uses, and the evidence for each step, is recorded in
 * docs/GRAPHICS.md ("The user-data mapping, measured (dy)"). In short: the bound
 * vertex program is a trampoline (its first instruction is S_SWAPPC_B64 s[0:1],
 * s[0:1]) whose source is the *address* of the vertex program's body, so SH 0x4c:4d
 * is code, not a descriptor table; the body's SMRD instructions name the constant
 * buffer through their sbase field; and the bound pixel program reads its resource
 * and sampler descriptors from the SGPR windows its own IMAGE_SAMPLE names (srsrc
 * and ssamp, in four-register units). Nothing here is picked by a fixed offset:
 * the descriptor window, the sampled surface, the interpolated coordinates and the
 * arithmetic all come from the program bytes and the guest's own SH registers.
 */

static int shade_mode(void)
{
    static int mode = -1;
    if (mode < 0) {
        const char *v = getenv("P2_GPU_SHADE");
        mode = (v && v[0]) ? (int)strtol(v, NULL, 0) : 0;
        if (mode < 0)
            mode = 0;
    }
    return mode;
}

/* Instruction length in dwords, from the encoding bits. The masks are the ones the
 * vendored frontend uses: 9 bits for SOP1/SOPP/SOPC, 7 for VOP1/VOPC, 6 for the wide
 * forms, then SMRD/SOPK/SOP2 and VOP2 in the remaining space. */
static unsigned xf_inst_words(uint32_t t)
{
    if ((t & 0xFF800000u) == 0xBE800000u || (t & 0xFF800000u) == 0xBF800000u ||
        (t & 0xFF800000u) == 0xBF000000u)
        return 1;
    if ((t & 0xFE000000u) == 0x7E000000u || (t & 0xFE000000u) == 0x7C000000u)
        return 1;
    switch (t & 0xFC000000u) {
    case 0xD0000000u: /* VOP3 */
    case 0xF8000000u: /* EXP */
    case 0xF0000000u: /* MIMG */
    case 0xE0000000u: /* MUBUF */
    case 0xE8000000u: /* MTBUF */
        return 2;
    default:
        return 1;
    }
}

/* A program's address from the register pair its stage binds, resolved to guest memory.
 * SPI_SHADER_PGM_LO_PS is SH 0x08 and SPI_SHADER_PGM_LO_VS is SH 0x48; the high byte is
 * the pool tag in the next register, the same pair the bind dump reads. */
static const uint8_t *xform_program(unsigned lo_reg, uint64_t *addr)
{
    uint64_t prog = ((uint64_t)g_xf.sh[lo_reg] << 8) |
                    ((uint64_t)(g_xf.sh[lo_reg + 1u] & 0xFFu) << 40);
    if (addr)
        *addr = prog;
    for (uint64_t want = 0x400u; want >= 0x40u; want >>= 1) {
        const uint8_t *code = prog ? xf_resolve(prog, want) : NULL;
        if (code)
            return code;
    }
    return NULL;
}

/* The constant buffer the vertex program's own instructions name. The bound vertex
 * program is a trampoline: its first instruction is S_SWAPPC_B64 s[0:1], s[0:1], which
 * swaps the program counter with the address held in s0:s1 - the vertex program's body -
 * and leaves the return address there; the body returns with S_SETPC_B64 s[0:1]. So the
 * body's own S_BUFFER_LOAD_DWORDX4 instructions are what name the constants: their sbase
 * field selects the SGPR window (the VS user data starts at SH 0x4c) and their offset
 * field is a dword index into that buffer descriptor. Returns the window's SH register
 * and the first row's dword offset, or 0 when the program has no such load. */
static unsigned xf_vs_constants(uint64_t *body_addr, unsigned *sbase_out, unsigned *off_out,
                                char *what, size_t whatlen, uint64_t *addr_out)
{
    uint64_t vs = 0;
    const uint8_t *code = xform_program(0x48u, &vs);
    if (!code)
        return 0;
    uint64_t body = ((uint64_t)g_xf.sh[0x4du] << 32) | g_xf.sh[0x4cu];
    if (body_addr)
        *body_addr = body;
    const uint8_t *src = body ? xf_resolve(body, 0x100u) : NULL;
    unsigned found = 0, sbase = 0, off = 0;
    uint64_t addr = 0;
    const char *kind = NULL;
    for (unsigned pass = 0; pass < 2u && !found; pass++) {
        const uint8_t *p = pass == 0u ? src : code;
        if (!p)
            continue;
        for (unsigned i = 0; i < 96u; i++) {
            uint32_t t;
            memcpy(&t, p + i * 4u, 4u);
            if (t == 0xBF810000u)
                break;
            if ((t & 0xF8000000u) != 0xC0000000u)
                continue;
            unsigned op = (t >> 22) & 0x1Fu;
            if (op != 10u && op != 2u) /* S_BUFFER_LOAD_DWORDX4, S_LOAD_DWORDX4 */
                continue;
            sbase = (t >> 9) & 0x3Fu;
            off = t & 0xFFu;
            if (op == 10u) {
                /* A buffer descriptor at SH 0x4c + sbase * 2: the SMRD SBASE field is in units of
                 * two SGPRs, and a buffer descriptor is four SGPRs. `shadPS4`
                 * `src/shader_recompiler/frontend/translate/scalar_memory.cpp:83`
                 * (`const IR::ScalarReg sbase{inst.src[0].code * 2};`, and the same at line 60 for
                 * `S_LOAD_DWORD`) is the reference: GPL-2.0, read for behaviour, no code copied.
                 * Measured 2026-12-11 (fb): the VS body's four `S_BUFFER_LOAD_DWORDX4` carry
                 * `sbase = 4`, and the guest writes the constant descriptor at SH 0x54 = SGPR 8, so
                 * the unscaled form reported SH 0x50 (zero) and an address of 0x10. */
                unsigned w0 = 0x4cu + sbase * 2u;
                if (w0 + 3u < P2_XF_SHREGS) {
                    addr = g_xf.sh[w0] + (uint64_t)off * 4u;
                    kind = "S_BUFFER_LOAD_DWORDX4 through the buffer descriptor at";
                    found = addr ? 1u : 0u;
                }
            } else {
                /* A plain S_LOAD_DWORDX4: the address is the 64-bit value in the SGPR
                 * pair sbase*2:sbase*2+1, the same two-SGPR unit as above. */
                unsigned w0 = 0x4cu + sbase * 2u;
                if (w0 + 3u < P2_XF_SHREGS) {
                    addr = ((uint64_t)g_xf.sh[w0] | ((uint64_t)g_xf.sh[w0 + 1u] << 32)) +
                           (uint64_t)off * 4u;
                    kind = "S_LOAD_DWORDX4 from the pointer pair at";
                    found = addr ? 1u : 0u;
                }
            }
            if (found)
                break;
        }
    }
    if (sbase_out)
        *sbase_out = sbase;
    if (off_out)
        *off_out = off;
    if (addr_out)
        *addr_out = addr;
    if (what && whatlen)
        snprintf(what, whatlen, "%s SH 0x%02x (s%u)", kind ? kind : "no SMRD constant load",
                 0x4cu + sbase * 2u, sbase * 2u);
    return found;
}

/* What a pixel program's own instructions say about the resources it reads. */
/* f32 -> f16 with round-toward-zero and back, as V_CVT_PKRTZ_F16_F32 does (the "RTZ" in its
 * name): the export the program builds is two packed pairs, so the composition's channels pass
 * through this quantisation before they reach the target. */
static float xf_f16_rtz(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4u);
    uint32_t sign = (u >> 16) & 0x8000u;
    int32_t exp = (int32_t)((u >> 23) & 0xFFu) - 127;
    uint32_t mant = u & 0x7FFFFFu;
    if (exp == 128) /* inf or nan */
        return (mant ? 0.0f : (sign ? -1.0e30f : 1.0e30f));
    if (exp < -14)   /* underflow to zero: RTZ flushes toward zero */
        return sign ? -0.0f : 0.0f;
    if (exp > 15)
        return sign ? -1.0e30f : 1.0e30f; /* saturates the half's range */
    /* Quantise the mantissa to 10 bits by truncation: exactly what round-toward-zero does. */
    uint32_t half_mant = mant >> 13;
    float out = 1.0f + (float)half_mant / 1024.0f;
    float scale = 1.0f;
    for (int i = 0; i < (exp < 0 ? -exp : exp); i++)
        scale *= 2.0f;
    out = exp < 0 ? out / scale : out * scale;
    return sign ? -out : out;
}

/* A 32-bit word read as a float. */
static float xf_ctx_float_of(uint32_t bits)
{
    float f;
    memcpy(&f, &bits, 4u);
    return f;
}

/* Monotonic milliseconds: the paint window is bounded by wall clock, not by flip counts. */
static double xform_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* The same instant on this thread's own CPU clock. The difference between the two is what the host took
 * away from the thread (measured (bs)): the flip report of (br) showed a 12.9 ms submission with 4.1 ms
 * of it on the thread, so a wall-clock number alone cannot say whether a cost is work or a preemption. */
static double xform_now_cpu_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}


/* The GCN scalar/vector operand code space, bits[8:0] of a VOP1/VOP2 instruction
 * (third_party/refs/shadPS4/src/shader_recompiler/frontend/decode.cpp,
 * decodeInstructionVOP1/VOP2: `src0 = bit::extract(hexInstruction, 8, 0)` and
 * `src[0].code = field == VectorGPR ? src0 - VectorGPRMin : src0`):
 *
 *   0..255    SGPR n            (the scalar file)
 *   256..511  VGPR (code-256)   (the vector file)
 *   512..     inline constant   (code-512, its own table)
 *
 * Reading src0 as eight bits collapses the middle range onto the scalar file, so every VGPR
 * operand becomes the SGPR of the same index. In this title's two pixel programs that is
 * exactly the reported symptom: `pack(v2, v7)` was decoded as `pack(s2, v7)` and the fill's
 * `pack(v4, v4)` as `pack(s4, s4)`, so the exports consumed texture-descriptor words
 * (SH 0x0e/0x10) instead of the registers the program names. */
#define XF_OP_SGPR 0u
#define XF_OP_VGPR 1u
#define XF_OP_INLINE 2u   /* the 512+ inline-constant space of VOP3 */
#define XF_OP_CONST_I 4u  /* +0.0..+32.0 in halves (128..192) and -1.0..-16.0 (193..208) */
#define XF_OP_CONST_F 5u  /* 240..248: 0.5, -0.5, 1.0, -1.0, 2.0, -2.0, 4.0, -4.0, 1/(2*pi) */
#define XF_OP_INVALID 6u  /* a code the encoding does not define; reported, never guessed */

/* Source-operand encoding, exactly as the vendored frontend defines it
 * (third_party/refs/shadPS4/src/shader_recompiler/frontend/instruction.h, OperandFieldRange):
 * scalar registers are 0..103, positive integer constants 128..192 (0.0 to 32.0 in halves),
 * negative 193..208, the float constants 240..248, and the vector registers 256..511. Codes
 * outside those ranges are not operands at all.
 *
 * This matters: the file used to fold every code below 256 onto an SGPR with "code & 127",
 * so the vertex walk's operand 128 silently read s0 - the vertex program's body pointer
 * 0x07bffea0, printed as 3.85e-34 - instead of being reported as an encoding error. Reading
 * 0..255 as vector registers instead (this pass's first attempt, following the (ke) note) is
 * contradicted by the guest itself: under it the presenting program's four multiplies take
 * their factors from s4 = 0x01f9bf80 and s5 = 0x00a00000 - the T# words, 9.17e-38 and
 * 1.47e-38 as floats - and the program stops being a texel-times-vertex-colour blit. With the
 * encoding above those four multiplies read v2..v5 (the sampled texel) against v6, v7, v8 and
 * v0 (the interpolated colour), which is what the draw is. */
static unsigned xf_src_kind(unsigned code)
{
    if (code >= 512u)
        return XF_OP_INLINE;
    if (code <= 103u)
        return XF_OP_SGPR;
    if (code >= 128u && code <= 208u)
        return XF_OP_CONST_I;
    if (code >= 240u && code <= 248u)
        return XF_OP_CONST_F;
    if (code >= 256u && code <= 511u)
        return XF_OP_VGPR;
    return XF_OP_INVALID;
}

static int xf_inline_constant(unsigned idx, float *out)
{
    switch (idx) {
    case 0u: *out = 0.0f; return 1;
    case 1u: *out = 1.0f; return 1;
    case 2u: *out = -1.0f; return 1;
    case 3u: *out = 2.0f; return 1;
    case 4u: *out = -2.0f; return 1;
    case 5u: *out = 4.0f; return 1;
    case 6u: *out = -4.0f; return 1;
    case 7u: *out = 0.15915494f; return 1; /* 1/(2*pi) */
    default: break;
    }
    return 0;
}

static float xf_src0_value(unsigned code, const uint32_t sg[128], const float vg[256])
{
    float f = 0.0f;
    switch (xf_src_kind(code)) {
    case XF_OP_SGPR: {
        uint32_t bits = sg[code & 127u];
        memcpy(&f, &bits, 4u);
        break;
    }
    case XF_OP_CONST_I:
        /* 128..192 are 0.0..32.0 in steps of 0.5; 193..208 are -1.0..-16.0 in steps of 1.0. */
        f = code <= 192u ? (float)(code - 128) * 0.5f : -(float)(code - 192);
        break;
    case XF_OP_CONST_F: {
        static const float table[9] = {0.5f, -0.5f, 1.0f, -1.0f, 2.0f, -2.0f, 4.0f, -4.0f,
                                       0.15915494f};
        f = table[code - 240u];
        break;
    }
    case XF_OP_VGPR:
        f = vg[(code - 256u) & 255u];
        break;
    case XF_OP_INLINE:
        xf_inline_constant(code - 512u, &f);
        break;
    default: /* XF_OP_INVALID: a code the encoding does not define */
        break;
    }
    return f;
}

static uint32_t xf_src_bits(unsigned code, const uint32_t sg[128], const float vg[256])
{
    float f = xf_src0_value(code, sg, vg);
    uint32_t bits;
    memcpy(&bits, &f, 4u);
    return bits;
}

struct xf_psinfo {
    int sample;              /* an IMAGE_SAMPLE was decoded */
    unsigned srsrc, ssamp;   /* four-SGPR units, as the instruction encodes them */
    unsigned vaddr, vdata, dmask;
    unsigned interp_attr[8]; /* parameter each interpolant names, in program order */
    unsigned interp_raw[8];  /* the instruction word, as the guest encoded it */
    unsigned interp_chan[8];
    unsigned interp_vgpr[8];
    unsigned interp_count;
    unsigned uv_attr[2], uv_chan[2];
    unsigned mul_sgpr[4];    /* SGPR each colour multiply takes its scale from, ~0u if none */
    unsigned mul_src0[4];    /* the operand code itself, so a VGPR source is not mistaken for one */
    unsigned mul_vgpr[4];
    unsigned mul_vdst[4];
    unsigned muls;
    /* V_CVT_PKRTZ_F16_F32 (VOP2 opcode 47): dst = pack(f16(src0), f16(vsrc1)), recorded so the
     * export can be computed from the program instead of assumed. */
    unsigned pak_dst[2], pak_src0[2], pak_vsrc1[2], pak_src0_kind[2];
    unsigned paks;
    unsigned exp_src[4];     /* the four VGPRs EXP exports, as its second dword encodes them */
    unsigned exp_compr, exp_done, exp_vm, exp_en;
    unsigned exp_target;
    /* Every IMAGE_SAMPLE of the program, in program order. A program may sample several
     * textures (the content composite buys three single-channel ones and combines them), and
     * keeping only the last one made it sample a descriptor the program had not computed yet. */
    unsigned nmimg;
    struct {
        unsigned vaddr, vdata, srsrc, ssamp, dmask;
    } mimg[8];
    /* The scalar loads that fill the SGPRs the samples read their descriptors from. */
    unsigned nsmem;
    struct {
        unsigned op, sdst, sbase, off;
    } smem[16];
    /* The VOP2 arithmetic the program applies to the sampled registers, in order. */
    unsigned nalu;
    struct {
        unsigned op, vdst, src0, vsrc1, raw;
    } alu[64];
};

static void xf_ps_decode(const uint8_t *code, size_t bytes, struct xf_psinfo *ps)
{
    memset(ps, 0, sizeof(*ps));
    ps->mul_sgpr[0] = ps->mul_sgpr[1] = ps->mul_sgpr[2] = ps->mul_sgpr[3] = ~0u;
    unsigned at = 0;
    unsigned interps = 0;
    {
        /* A pixel program starts with its 8-byte header (BEEB03FF and the version word);
         * decoding must begin after it, or the end-of-program test below stops at once. */
        uint32_t magic, length;
        memcpy(&magic, code, 4u);
        if (magic == 0xBEEB03FFu) {
            at = 2u;
            /* The length word counts **8-byte units**, header included: the passthrough
             * program declares 7 and its 56 bytes end at +0x38 (8 header + 4 V_INTERP + 2
             * VOP2 + EXP), and the sampler declares 15 and ends at +0x78, exactly past its
             * S_ENDPGM at +0x74. Reading it as dwords cut every program in half: the (es)
             * bound stopped the sampler before the arithmetic that consumes the sampled
             * texel, which is why that pass saw "0 colour multiplies read the sampled
             * texel" for a blit. */
            memcpy(&length, code + 4u, 4u);
            if (length >= 2u && (size_t)length * 8u <= bytes)
                bytes = (size_t)length * 8u;
        }
    }
    /* `at` counts from the program's first byte (header included) while `bytes` counts the
     * declared code length, which excludes the 8-byte header - and an EXP is two dwords, so
     * the second one sits at the last declared dword. The old bound stopped one word before
     * a program's final EXP, which is why the solid blit's export decoded as en=0. */
    while (at * 4u + 4u <= bytes + 8u) {
        uint32_t lo;
        memcpy(&lo, code + at * 4u, 4u);
        /* A program ends at S_ENDPGM or at the next program's header magic; reading past
         * either decodes a neighbouring shader's instructions as this one's, which is how
         * a passthrough pixel program was once reported to sample a texture. */
        if (lo == 0xBEEB03FFu || (lo & 0xFFFF0000u) == 0xBF810000u)
            break;
        if ((lo & 0xFC000000u) == 0xF8000000u) { /* EXP: bits[31:26] = 0x3E */
            uint32_t hi;
            memcpy(&hi, code + at * 4u + 4u, 4u);
            /* shadPS4 frontend/decode.cpp decodeInstructionEXP: vsrc0..3 are bytes [39:32],
             * [47:40], [55:48] and [63:56] of the 64-bit instruction. */
            ps->exp_src[0] = hi & 0xFFu;
            ps->exp_src[1] = (hi >> 8) & 0xFFu;
            ps->exp_src[2] = (hi >> 16) & 0xFFu;
            ps->exp_src[3] = (hi >> 24) & 0xFFu;
            ps->exp_en = lo & 0xFu;
            ps->exp_target = (lo >> 4) & 0x3Fu;
            /* shadPS4 frontend/instruction.h InstControlEXP: en is bits[3:0], target[9:4],
             * compr is ONE bit at 10, done at 11 and vm at 12. Reading two bits for compr (as
             * this decoder first did) reported 3 for the present program, which is really
             * compr=1 with done=1 - the 16-bit packed export its two V_CVT_PKRTZ_F16_F32 packs
             * build, not a four-register export. */
            ps->exp_compr = (lo >> 10) & 0x1u;
            ps->exp_done = (lo >> 11) & 0x1u;
            ps->exp_vm = (lo >> 12) & 0x1u;
            at += 2u;
            continue;
        }
        if ((lo & 0xFC000000u) == 0xF0000000u) { /* MIMG */
            uint32_t hi;
            memcpy(&hi, code + at * 4u + 4u, 4u);
            unsigned op = (unsigned)((((uint64_t)hi << 32) | lo) >> 18) & 0x7Fu;
            if (op == 32u || op == 33u || op == 39u) { /* IMAGE_SAMPLE variants */
                if (ps->nmimg < 8u) {
                    ps->mimg[ps->nmimg].vaddr = hi & 0xFFu;
                    ps->mimg[ps->nmimg].vdata = (hi >> 8) & 0xFFu;
                    ps->mimg[ps->nmimg].srsrc = (hi >> 16) & 0x1Fu;
                    ps->mimg[ps->nmimg].ssamp = (hi >> 21) & 0x1Fu;
                    ps->mimg[ps->nmimg].dmask = (lo >> 8) & 0xFu;
                    ps->nmimg++;
                }
                ps->sample = 1;
                ps->vaddr = hi & 0xFFu;
                ps->vdata = (hi >> 8) & 0xFFu;
                ps->srsrc = (hi >> 16) & 0x1Fu;
                ps->ssamp = (hi >> 21) & 0x1Fu;
                ps->dmask = (lo >> 8) & 0xFu;
                for (unsigned c = 0; c < 2u && c < interps; c++) {
                    unsigned want = ps->vaddr + c;
                    for (unsigned k = 0; k < 4u; k++) {
                        if (ps->interp_vgpr[k] == want) {
                            ps->uv_attr[c] = ps->interp_attr[k];
                            ps->uv_chan[c] = ps->interp_chan[k];
                        }
                    }
                }
            }
            at += 2u;
            continue;
        }
        if ((lo & 0xFC000000u) == 0xC8000000u) { /* VINTRP: bits[31:26] = 0x32 */
            if (interps < 8u) {
                if (interps < 8u)
                    ps->interp_raw[interps] = lo;
                ps->interp_attr[interps] = (lo >> 10) & 0x3Fu;
                ps->interp_chan[interps] = (lo >> 8) & 0x3u;
                ps->interp_vgpr[interps] = (lo >> 18) & 0x3Fu;
                ps->interp_count = interps + 1u;
            }
            interps++;
            at += 1u;
            continue;
        }
        if ((lo & 0xFC000000u) == 0xC0000000u) { /* SMEM: S_LOAD_* / S_BUFFER_LOAD_* */
            if (ps->nsmem < 16u) {
                ps->smem[ps->nsmem].op = (lo >> 22) & 0x1Fu;
                ps->smem[ps->nsmem].sdst = (lo >> 15) & 0x7Fu;
                ps->smem[ps->nsmem].sbase = (lo >> 9) & 0x3Fu;
                ps->smem[ps->nsmem].off = lo & 0xFFu;
                ps->nsmem++;
            }
            at += 1u;
            continue;
        }
        if ((lo & 0x80000000u) == 0u) { /* VOP2 */
            unsigned op = (lo >> 25) & 0x3Fu;
            if (ps->nalu < 64u && (op == 8u || op == 31u || op == 63u || op == 47u)) {
                ps->alu[ps->nalu].op = op;
                ps->alu[ps->nalu].vdst = (lo >> 17) & 0xFFu;
                ps->alu[ps->nalu].src0 = lo & 0x1FFu; /* VOP2 src0 is nine bits (see above) */
                ps->alu[ps->nalu].vsrc1 = (lo >> 9) & 0xFFu;
                ps->alu[ps->nalu].raw = lo;
                ps->nalu++;
            }
            if (op == 8u) { /* V_MUL_F32: vdst = src0 * vsrc1 */
                unsigned src0 = lo & 0x1FFu;
                unsigned vsrc1 = (lo >> 9) & 0xFFu;
                if (ps->muls < 4u) {
                    ps->mul_src0[ps->muls] = src0;
                    ps->mul_sgpr[ps->muls] = xf_src_kind(src0) == XF_OP_SGPR
                                                 ? (src0 & 127u)
                                                 : ~0u;
                    ps->mul_vgpr[ps->muls] = vsrc1;
                    ps->mul_vdst[ps->muls] = (lo >> 17) & 0xFFu;
                }
                ps->muls++;
            } else if (op == 47u) {
                /* V_CVT_PKRTZ_F16_F32: vdst = pack(f16(src0), f16(vsrc1)). The opcode and the
                 * field layout are shadPS4's (frontend/opcodes.h: V_CVT_PKRTZ_F16_F32 = 47;
                 * frontend/decode.cpp decodeInstructionVOP2: src0 = bits[8:0], vsrc1 =
                 * bits[16:9], vdst = bits[24:17], op = bits[30:25]). */
                unsigned src0 = lo & 0x1FFu;
                unsigned vsrc1 = (lo >> 9) & 0xFFu;
                if (ps->paks < 2u) {
                    ps->pak_dst[ps->paks] = (lo >> 17) & 0xFFu;
                    ps->pak_src0[ps->paks] = src0;
                    ps->pak_vsrc1[ps->paks] = vsrc1;
                    ps->pak_src0_kind[ps->paks] = xf_src_kind(src0);
                }
                ps->paks++;
            }
        }
        at += xf_inst_words(lo);
    }
}

/* The number of non-zero dwords and a histogram of the top values, for the report. */
static void xf_value_histogram(const uint8_t *p, size_t pixels, size_t stride,
                               unsigned long *nonblack, uint32_t top[2], unsigned long top_n[2])
{
    uint32_t best[2] = {0, 0};
    unsigned long count[2] = {0, 0};
    *nonblack = 0;
    for (size_t i = 0; i < pixels; i++) {
        uint32_t v;
        memcpy(&v, p + i * stride, 4u);
        if ((v & 0x00FFFFFFu) == 0u)
            continue;
        (*nonblack)++;
        if (v == best[0]) {
            count[0]++;
        } else if (v == best[1]) {
            count[1]++;
        } else if (!best[0]) {
            best[0] = v;
            count[0] = 1;
        } else if (!best[1]) {
            best[1] = v;
            count[1] = 1;
        }
    }
    if (count[1] > count[0]) {
        uint32_t t = best[0]; best[0] = best[1]; best[1] = t;
        unsigned long c = count[0]; count[0] = count[1]; count[1] = c;
    }
    top[0] = best[0]; top[1] = best[1];
    top_n[0] = count[0]; top_n[1] = count[1];
}

/* Colour targets the draws of this frame have named, so the sampled surface can be
 * matched to a write the guest itself ordered earlier in the same frame. */
static uint32_t g_frame_target[32];
static unsigned g_frame_targets;

static int xf_frame_target_has(uint32_t word)
{
    for (unsigned i = 0; i < g_frame_targets; i++)
        if (g_frame_target[i] == word)
            return 1;
    return 0;
}

static void xf_frame_target_add(uint32_t word)
{
    if (!word || g_frame_targets >= 32u || xf_frame_target_has(word))
        return;
    g_frame_target[g_frame_targets++] = word;
}


/* ------------------------------------------------------------------------- *
 * (eq) The fetch stage.
 *
 * A draw's vertex attributes are not a constant quad: they are the buffers the
 * guest's own buffer resource descriptors (V#s) in the table its SH 0x4e/0x4f
 * pointer names describe. On hardware a fetch shader loads each descriptor's
 * attribute for each vertex and leaves it in a register block, v0..v3 being the
 * fetch shader's own vertex/instance indices, so attribute k lands in
 * v[4(k+1)..4(k+1)+3] and an interpolant PARAM p is attribute p-1. This title's
 * vertex program exports EXP 32 from v12..v15 (block 3 -> attribute 2, the
 * vertex colour) and EXP 33 from v8,v9,v4,v5 (blocks 2 and 1 -> attributes 1
 * and 0, texture coordinates and position), which is what fixes that mapping
 * for this engine without hardcoding a layout.
 *
 * Every field position below is Table 8.5 "Buffer Resource Descriptor" from the
 * vendored reference (third_party/refs/shadPS4/src/video_core/amdgpu/
 * resource.h): dw1[7:0] base[39:32], dw1[29:16] stride, dw2 num_records,
 * dw3[2:0]/[5:3]/[8:6]/[11:9] destination select x/y/z/w (0 = 0.0, 1 = 1.0,
 * 4..7 = x, y, z, w), dw3[14:12] number format, dw3[18:15] data format.
 * ------------------------------------------------------------------------- */
typedef struct {
    uint64_t base;
    unsigned stride;
    unsigned dfmt;
    unsigned nfmt;
    unsigned sel[4];
    unsigned nrec;
} xf_vsharp;

/* Channel count and per-channel bit widths of a buffer data format. The numbering
 * is the DATA_FORMAT field's own (DataFormat in the reference's pixel_format.h). */
static unsigned xf_dfmt_channels(unsigned f, unsigned bits[4])
{
    bits[0] = bits[1] = bits[2] = bits[3] = 0;
    switch (f) {
    case 1: bits[0] = 8; return 1;
    case 2: bits[0] = 16; return 1;
    case 3: bits[0] = 8; bits[1] = 8; return 2;
    case 4: bits[0] = 32; return 1;
    case 5: bits[0] = 16; bits[1] = 16; return 2;
    case 6: bits[0] = 10; bits[1] = 11; bits[2] = 11; return 3;
    case 7: bits[0] = 11; bits[1] = 11; bits[2] = 10; return 3;
    case 8: bits[0] = 10; bits[1] = 10; bits[2] = 10; bits[3] = 2; return 4;
    case 9: bits[0] = 2; bits[1] = 10; bits[2] = 10; bits[3] = 10; return 4;
    case 10: bits[0] = 8; bits[1] = 8; bits[2] = 8; bits[3] = 8; return 4;
    case 11: bits[0] = 32; bits[1] = 32; return 2;
    case 12: bits[0] = 16; bits[1] = 16; bits[2] = 16; bits[3] = 16; return 4;
    case 13: bits[0] = 32; bits[1] = 32; bits[2] = 32; return 3;
    case 14: bits[0] = 32; bits[1] = 32; bits[2] = 32; bits[3] = 32; return 4;
    default: return 0;
    }
}

/* Number format conversion (dw3[14:12]): 0 UNORM, 1 SNORM, 2/3 scaled, 4 UINT,
 * 5 SINT, 6 SRGB (the devices of this class fold it into UNORM), 7 FLOAT. */
static float xf_number(uint32_t raw, unsigned bits, unsigned nfmt)
{
    if (!bits)
        return 0.0f;
    switch (nfmt) {
    case 0:
    case 6: {
        uint32_t m = bits >= 32 ? 0xFFFFFFFFu : ((1u << bits) - 1u);
        return m ? (float)raw / (float)m : 0.0f;
    }
    case 1: {
        int32_t s = (int32_t)(raw << (32u - bits)) >> (32u - bits);
        float m = (float)((1u << (bits - 1u)) - 1u);
        float v = m > 0.0f ? (float)s / m : 0.0f;
        return v < -1.0f ? -1.0f : v;
    }
    case 4:
        return (float)raw;
    case 5: {
        int32_t s = (int32_t)(raw << (32u - bits)) >> (32u - bits);
        return (float)s;
    }
    case 7: {
        if (bits == 32u) {
            float f;
            uint32_t u = raw;
            memcpy(&f, &u, 4u);
            return f;
        }
        return 0.0f;
    }
    default:
        return (float)raw;
    }
}

/* One V# descriptor, as GCN packs it: the base in d0 plus the high byte of d1, the stride in
 * d1's bits 16..29, the record count in d2, and the four selects, nfmt and dfmt in d3. Exported
 * and covered by tests/test_vsharp.c, because both the fetch and the attribute window read it
 * and the front-end's colour slot is addressed as a *field offset* of the same 32-byte record:
 * `0x1fb9f8000` position, `0x1fb9f8010` colour, `0x1fb9f8018` UV (measured 2026-12-12 (ii)).
 * A rule that rounded that offset to the record start reads the position's bytes as the colour
 * and returns (0,0,0,1) for a sprite that is white (0xFFFFFFFF). */
int p2_vsharp_decode(const uint8_t *tab, unsigned index, uint64_t *base, unsigned *stride,
                     unsigned *nrec, unsigned *nfmt, unsigned *dfmt, unsigned sel[4]);
int p2_vsharp_decode(const uint8_t *tab, unsigned index, uint64_t *base, unsigned *stride,
                     unsigned *nrec, unsigned *nfmt, unsigned *dfmt, unsigned sel[4])
{
    if (!tab || index >= 16u)
        return 0;
    uint32_t d[4];
    memcpy(d, tab + (size_t)index * 16u, 16u);
    if (!(d[0] | d[1] | d[2] | d[3]))
        return 0;
    if (base)
        *base = (uint64_t)d[0] | ((uint64_t)(d[1] & 0xFFu) << 32);
    if (stride)
        *stride = (d[1] >> 16) & 0x3FFFu;
    if (nrec)
        *nrec = d[2];
    if (sel) {
        sel[0] = d[3] & 7u;
        sel[1] = (d[3] >> 3) & 7u;
        sel[2] = (d[3] >> 6) & 7u;
        sel[3] = (d[3] >> 9) & 7u;
    }
    if (nfmt)
        *nfmt = (d[3] >> 12) & 7u;
    if (dfmt)
        *dfmt = (d[3] >> 15) & 0xFu;
    return 1;
}

static int xf_vsharp_at(const uint8_t *tab, unsigned index, xf_vsharp *v)
{
    return p2_vsharp_decode(tab, index, &v->base, &v->stride, &v->nrec, &v->nfmt, &v->dfmt,
                            v->sel);
}


/* Resolves the descriptor's record for one vertex; NULL when the buffer does not
 * resolve. The length asked for covers the record plus the four bytes a packed
 * attribute's last read spans. */
static const uint8_t *xf_fetch_record(const xf_vsharp *v, unsigned vertex)
{
    unsigned bits[4];
    unsigned nch = xf_dfmt_channels(v->dfmt, bits);
    if (!nch)
        return NULL;
    unsigned nbytes = 0;
    for (unsigned c = 0; c < nch; c++)
        nbytes += bits[c] / 8u;
    uint64_t want = (uint64_t)v->stride * (vertex + 1u) + nbytes + 4u;
    uint64_t tag = xf_map_tag();
    const uint8_t *p = tag ? xf_resolve(v->base | tag, want) : NULL;
    if (!p)
        p = xf_resolve(v->base, want);
    if (!p)
        return NULL;
    return p + (size_t)vertex * v->stride;
}

static int xf_fetch_ready(const uint8_t *tab, unsigned index, unsigned vertex, xf_vsharp *v,
                          unsigned bits[4])
{
    (void)vertex;
    if (!xf_vsharp_at(tab, index, v))
        return 0;
    return xf_dfmt_channels(v->dfmt, bits) != 0u;
}
/* Loads attribute `index` of vertex `vertex` out of the guest's buffer. Returns 0 when
 * the descriptor is empty or its buffer does not resolve, so the caller reports it
 * instead of substituting a value. */
static int xf_fetch(const uint8_t *tab, unsigned index, unsigned vertex, float out[4])
{
    xf_vsharp v;
    unsigned bits[4];
    if (!xf_fetch_ready(tab, index, vertex, &v, bits))
        return 0;
    unsigned nch = xf_dfmt_channels(v.dfmt, bits);
    const uint8_t *rec = xf_fetch_record(&v, vertex);
    /* A vertex past the buffer's mapped range resolves to NULL; reading it was a null dereference
     * that only a garbage vertex count could reach (measured (ni): a batched draw reported
     * 3,221,321,984 vertices and the fetch faulted at address 0). */
    if (!rec)
        return 0;
    float comp[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    unsigned bit = 0;
    for (unsigned c = 0; c < nch && c < 4u; c++) {
        uint32_t raw = 0;
        for (unsigned k = 0; k < 4u; k++)
            raw |= (uint32_t)rec[(bit >> 3) + k] << (8u * k);
        raw >>= (bit & 7u);
        raw &= bits[c] >= 32u ? 0xFFFFFFFFu : ((1u << bits[c]) - 1u);
        comp[c] = xf_number(raw, bits[c], v.nfmt);
        bit += bits[c];
    }
    for (unsigned c = 0; c < 4u; c++) {
        unsigned s = v.sel[c];
        float val = 0.0f;
        if (s == 1u)
            val = 1.0f;
        else if (s >= 4u && s <= 7u) {
            unsigned src = s - 4u;
            val = src < nch ? comp[src] : 0.0f;
        }
        out[c] = val;
    }
    return 1;
}

/* ------------------------------------------------------------------------- *
 * The present draw's pixel parameter 0, evaluated from the guest's own vertex
 * program.
 *
 * The pixel program interpolates parameter 0, so its value is what the vertex
 * program writes to EXP target 12 DURING THE DRAW - not a vertex attribute, and
 * not something this file may guess. The bound vertex program is a trampoline:
 *
 *   S_SWAPPC_B64 s[0:1], s[0:1]      jump to the fetch body, return address in s0:s1
 *   <body>  3 x MUBUF buffer_load_format_* from the descriptors at SGPR 12/16/20,
 *           which the body loads with S_LOAD_DWORDX4 from the pointer pair s2:s3
 *           (SH 0x4e/0x4f, the vertex descriptor table) at offsets 0/4/8 dwords
 *   S_SETPC_B64 s[0:1]               back to the trampoline
 *   4 x S_LOAD_DWORDX4 from the same table, S_WAITCNT
 *   V_MUL/V_MAC_F32 chain over the fetched registers
 *   EXP target 12 (v0,v1,v2,v3), 32 (v12..v15), 33 (v8,v9,v4,v5)
 *
 * This walks those bytes: the fetches use this runtime's own descriptor fetch
 * (same table, same addresses), and each VOP2 in the chain is decoded and applied
 * with the semantics of the vendored table (V_MUL_F32 = 8, V_MAC_F32 = 31,
 * dst = src0 OP vsrc1). Nothing here is a value chosen by this file.
 * ------------------------------------------------------------------------- */
#define XF_VS_MAX_VGPR 256

/* Loads `count` components of a buffer descriptor at an explicit address. The descriptor
 * is the four words the program's own S_LOAD brought into SGPRs, and the address is what
 * its MUBUF instruction computed. */
static int xf_vs_load(const uint32_t d[4], uint64_t addr, unsigned count, float out[4],
                      unsigned *dfmt_out)
{
    xf_vsharp v;
    memset(&v, 0, sizeof(v));
    v.base = (uint64_t)d[0] | ((uint64_t)(d[1] & 0xFFu) << 32);
    v.stride = (d[1] >> 16) & 0x3FFFu;
    v.nrec = d[2];
    v.sel[0] = d[3] & 7u;
    v.sel[1] = (d[3] >> 3) & 7u;
    v.sel[2] = (d[3] >> 6) & 7u;
    v.sel[3] = (d[3] >> 9) & 7u;
    v.nfmt = (d[3] >> 12) & 7u;
    v.dfmt = (d[3] >> 15) & 0xFu;
    unsigned bits[4];
    unsigned nch = xf_dfmt_channels(v.dfmt, bits);
    if (dfmt_out)
        *dfmt_out = v.dfmt;
    if (!nch)
        return 0;
    unsigned nbytes = 0;
    for (unsigned c = 0; c < nch; c++)
        nbytes += bits[c] / 8u;
    uint64_t tag = xf_map_tag();
    const uint8_t *p = tag ? xf_resolve(addr | tag, nbytes + 4u) : NULL;
    if (!p)
        p = xf_resolve(addr, nbytes + 4u);
    if (!p)
        return 0;
    float comp[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    unsigned bit = 0;
    for (unsigned c = 0; c < nch && c < 4u; c++) {
        uint32_t raw = 0;
        for (unsigned k = 0; k < 4u; k++)
            raw |= (uint32_t)p[(bit >> 3) + k] << (8u * k);
        raw >>= (bit & 7u);
        raw &= bits[c] >= 32u ? 0xFFFFFFFFu : ((1u << bits[c]) - 1u);
        comp[c] = xf_number(raw, bits[c], v.nfmt);
        bit += bits[c];
    }
    for (unsigned c = 0; c < 4u; c++)
        out[c] = c < count ? comp[c] : 0.0f;
    return 1;
}

/* Executes the bound vertex program and returns what it writes to EXP target 12.
 *
 * The program is a trampoline: `S_SWAPPC_B64 s[0:1], s[0:1]` jumps to the body whose
 * pointer is user data word 0 (SGPR 0:1 = SH 0x4c/0x4d) and returns to the next word.
 * The body loads buffer descriptors with `S_LOAD_DWORDX4` from the pointer in its own
 * user data (sbase = bits[14:9], SGPR pair = sbase*2) and fetches vertex data with
 * `MUBUF buffer_load_format_*` (op = bits[24:18], vaddr bits[39:32], vdata bits[47:40],
 * srsrc bits[52:48], soffset bits[63:56], offset/offen/idxen from InstControlMUBUF).
 * The trampoline then computes with VOP2 `V_MUL_F32`/`V_MAC_F32` and exports.
 *
 * Nothing here is chosen by this file: the instructions are the guest's, the descriptors
 * are the guest's, and the bytes are read where the guest's own instruction says.
 */
/* The same walk, but it records **both** exports the program produces: POS0 (target 0) and the
 * interpolated parameter 0 (target 12). The probe below needs POS0, because the question is
 * whether the guest's own program fetches its position from the same bytes the port's fixed
 * attribute-slot fetch reads. Returns a mask: 1 = POS0 exported, 2 = parameter 0 exported. */
static int xf_vs_run(const uint8_t *tab, unsigned vertex, float *pos, float *out, char *trace,
                     size_t tracelen)
{
    (void)tab;
    uint64_t vs_addr = 0;
    const uint8_t *code = xform_program(0x48u, &vs_addr);
    if (!code)
        return 0;
    float v[XF_VS_MAX_VGPR];
    memset(v, 0, sizeof(v));
    /* The index this draw hands the fetch instruction; IDXEN addresses with it. */
    v[0] = (float)vertex;
    uint32_t s[128];
    for (unsigned k = 0; k < 128u; k++)
        s[k] = g_xf.sh[0x4cu + k];

    char notes[6][200];
    unsigned nnotes = 0;
    char chain[600];
    size_t cn = 0;
    chain[0] = 0;

    /* The body, executed from the pointer in user data word 0. */
    uint64_t body = (uint64_t)s[0] | ((uint64_t)s[1] << 32);
    const uint8_t *bp = NULL;
    for (uint64_t want = 0x200u; body && want >= 0x40u; want >>= 1) {
        bp = xf_resolve(body, want);
        if (bp)
            break;
    }
    if (!bp) {
        if (trace && tracelen)
            snprintf(trace, tracelen, "body pointer 0x%llx does not resolve",
                     (unsigned long long)body);
        return 0;
    }
    for (unsigned i = 0; i < 64u; i++) {
        uint32_t lo;
        memcpy(&lo, bp + i * 4u, 4u);
        if ((lo & 0xFF800000u) == 0xBE800000u) /* S_SETPC_B64: back to the trampoline */
            break;
        /* SMEM: opcode bits[25:22] (2 = S_LOAD_DWORDX4), SDST bits[20:15], SBASE bits[14:9]
         * in SGPR pairs, OFFSET bits[7:0] in dwords (InstControlSMRD, shadPS4 decode.cpp). */
        if ((lo & 0xFC000000u) == 0xC0000000u && ((lo >> 22) & 0xFu) == 2u) {
            unsigned sdata = (lo >> 15) & 0x3Fu, sb = ((lo >> 9) & 0x3Fu) * 2u, off = lo & 0xFFu;
            uint64_t ptr = (uint64_t)s[sb] | ((uint64_t)s[sb + 1u] << 32);
            const uint8_t *cd = ptr ? xf_resolve(ptr, (off + 4u) * 4u) : NULL;
            if (cd) {
                memcpy(&s[sdata], cd + off * 4u, 16u);
                if (nnotes < 6u)
                    snprintf(notes[nnotes++], sizeof(notes[0]),
                             "sload s%u<-0x%llx+%u = {%08x %08x %08x %08x}", sdata,
                             (unsigned long long)ptr, off, s[sdata], s[sdata + 1u],
                             s[sdata + 2u], s[sdata + 3u]);
            }
            continue;
        }
        if ((lo & 0xFC000000u) == 0xE0000000u) { /* MUBUF, two dwords */
            uint32_t hi;
            memcpy(&hi, bp + i * 4u + 4u, 4u);
            uint64_t w = (uint64_t)lo | ((uint64_t)hi << 32);
            unsigned op = (unsigned)((w >> 18) & 0x7Fu);
            unsigned vaddr = (unsigned)((w >> 32) & 0xFFu);
            unsigned vdata = (unsigned)((w >> 40) & 0xFFu);
            unsigned srsrc = (unsigned)((w >> 48) & 0x1Fu);
            unsigned soffset = (unsigned)((w >> 56) & 0xFFu);
            unsigned offset = (unsigned)(w & 0xFFFu);
            unsigned idxen = (unsigned)((w >> 13) & 1u);
            i++;
            if (op > 3u || vaddr >= 64u || vdata >= 60u)
                continue; /* only the format loads this engine uses */
            uint32_t d[4] = {s[srsrc * 4u], s[srsrc * 4u + 1u], s[srsrc * 4u + 2u],
                             s[srsrc * 4u + 3u]};
            uint64_t base = (uint64_t)d[0] | ((uint64_t)(d[1] & 0xFFu) << 32);
            unsigned stride = (d[1] >> 16) & 0x3FFFu;
            uint64_t addr = base + offset;
            if (idxen)
                addr += (uint64_t)v[vaddr & 63u] * stride;
            if (soffset < 128u)
                addr += s[soffset & 127u];
            float fc[4];
            unsigned dfmt = 0;
            if (!xf_vs_load(d, addr, op + 1u, fc, &dfmt)) {
                if (trace && tracelen)
                    snprintf(trace, tracelen,
                             "mubuf v%u <- vdata v%u: address 0x%llx (desc s%u base 0x%llx "
                             "stride %u dfmt %u) does not resolve",
                             vaddr, vdata, (unsigned long long)addr, srsrc,
                             (unsigned long long)base, stride, dfmt);
                return 0;
            }
            for (unsigned c = 0; c < 4u; c++)
                if (vdata + c < XF_VS_MAX_VGPR && c < op + 1u)
                    v[vdata + c] = fc[c];
            if (nnotes < 6u)
                snprintf(notes[nnotes++], sizeof(notes[0]),
                         "mubuf op%u v%u<-v%u @0x%llx dfmt%u s%u stride %u = (%.6g %.6g %.6g "
                         "%.6g)",
                         op, vaddr, vdata, (unsigned long long)addr, dfmt, srsrc, stride,
                         (double)fc[0], (double)fc[1], (double)fc[2], (double)fc[3]);
            continue;
        }
    }

    {   /* The vertex program's own words, once: body and trampoline, for byte-level checks. */
        static int dumped;
        if (!dumped) {
            dumped = 1;
            uint32_t m0, len0;
            memcpy(&m0, code, 4u);
            memcpy(&len0, code + 4u, 4u);
            fprintf(stderr, "[vsraw] trampoline 0x%llx magic %08x length %u\n",
                    (unsigned long long)vs_addr, m0, len0);
            for (unsigned w = 0; w < 40u; w++) {
                uint32_t d;
                memcpy(&d, code + w * 4u, 4u);
                fprintf(stderr, "[vsraw] t+%02x %08x\n", w * 4u, d);
            }
            fprintf(stderr, "[vsraw] body 0x%llx\n", (unsigned long long)body);
            for (unsigned w = 0; w < 24u; w++) {
                uint32_t d;
                memcpy(&d, bp + w * 4u, 4u);
                fprintf(stderr, "[vsraw] b+%02x %08x\n", w * 4u, d);
            }
        }
    }
    /* The trampoline, from the word after S_SWAPPC to the exports it writes. */
    int exported = 0;
    for (unsigned at = 1; at < 96u; at++) {
        uint32_t lo;
        memcpy(&lo, code + at * 4u, 4u);
        if ((lo & 0xFC000000u) == 0xF8000000u) { /* EXP */
            uint32_t hi;
            memcpy(&hi, code + at * 4u + 4u, 4u);
            unsigned target = (lo >> 4) & 0x3Fu;
            if (target != 12u && target != 0u) {
                at++;
                continue;
            }
            unsigned c0 = hi & 0xFFu, c1 = (hi >> 8) & 0xFFu, c2 = (hi >> 16) & 0xFFu,
                     c3 = (hi >> 24) & 0xFFu;
            float *dst = target == 0u ? pos : out;
            if (dst) {
                dst[0] = v[c0 & 63u];
                dst[1] = v[c1 & 63u];
                dst[2] = v[c2 & 63u];
                dst[3] = v[c3 & 63u];
            }
            exported |= target == 0u ? 1 : 2;
            if (trace && tracelen) {
                char head[700];
                head[0] = 0;
                size_t hn = 0;
                for (unsigned k = 0; k < nnotes; k++)
                    hn += (size_t)snprintf(head + hn, sizeof(head) - hn, "%s; ",
                                           notes[k]);
                float *shown = dst ? dst : v;
                snprintf(trace, tracelen,
                         "%schain: %s; EXP target %u from v%u,v%u,v%u,v%u = "
                         "(%.6g %.6g %.6g %.6g)",
                         head, chain[0] ? chain : "none", target, c0, c1, c2, c3,
                         (double)shown[0], (double)shown[1], (double)shown[2],
                         (double)shown[3]);
            }
            at++;
            continue;
        }
        unsigned op = (lo >> 25) & 0x3Fu;
        /* VOP2 words have bit 31 clear - the same test the pixel-program decoder uses. The
         * earlier mask (bits[31:26] non-zero) also matched SALU and branch encodings, so the walk
         * decoded an S_CBRANCH as V_MUL_F32 and produced the denormals in the (kc) trace. */
        if ((lo & 0x80000000u) == 0u && (op == 8u || op == 31u)) { /* V_MUL_F32 / V_MAC_F32 */
            unsigned dst = (lo >> 17) & 0xFFu, vs1 = (lo >> 9) & 0xFFu, s0 = lo & 0x1FFu;
            /* One decoder for the operand field: the same reader the pixel program uses. */
            float a = xf_src0_value(s0, s, v);
            if (vs1 < 256u && dst < XF_VS_MAX_VGPR) {
                float b = v[vs1];
                v[dst] = (op == 8u) ? a * b : a * b + v[dst];
                if (cn < sizeof(chain) - 64)
                    cn += (size_t)snprintf(chain + cn, sizeof(chain) - cn, "v%u%s v%u*v%u(%.6g) ",
                                           dst, op == 8u ? "=" : "+=", s0, vs1,
                                           (double)v[dst]);
            }
            continue;
        }
        if ((lo & 0xFE000000u) == 0x7E000000u) { /* V_MOV_B32 */
            unsigned dst = (lo >> 17) & 0xFFu, s0 = lo & 0x1FFu;
            float a = xf_src0_value(s0, s, v);
            if (dst < XF_VS_MAX_VGPR) {
                v[dst] = a;
                if (cn < sizeof(chain) - 64)
                    cn += (size_t)snprintf(chain + cn, sizeof(chain) - cn, "v%u=v%u(%.6g) ", dst,
                                           s0, (double)v[dst]);
            }
            continue;
        }
        if (lo == 0xBF810000u)
            break;
    }
    if (trace && tracelen) {
        char head[700];
        head[0] = 0;
        size_t hn = 0;
        for (unsigned k = 0; k < nnotes; k++)
            hn += (size_t)snprintf(head + hn, sizeof(head) - hn, "%s; ", notes[k]);
        snprintf(trace, tracelen, "%sno EXP target 0 or 12 in the program", head);
    }
    return exported;
}

static int xf_vs_param0(const uint8_t *tab, unsigned vertex, float out[4], char *trace,
                        size_t tracelen)
{
    float pos[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    return (xf_vs_run(tab, vertex, pos, out, trace, tracelen) & 2) != 0;
}
/* ------------------------------------------------------------------------- *
 * Which fetched attribute each pixel-program parameter interpolates.
 *
 * The parameter offsets a pixel program's V_INTERP names are the vertex program's exports,
 * numbered in ascending export-target order above POS0: target 32 is the first parameter
 * (offset 0) and 33 the second (offset 1). Measured on the presenting draw's own bytes: the
 * vertex trampoline exports 12 from v0..v3 (POS0), 32 from v12..v15 and 33 from v8,v9,v4,v5;
 * its fetch body fills v4..v7, v8 and v12..v15 from the three descriptors it loads into
 * s12, s16 and s20. So the attribute a parameter samples is the descriptor that filled the
 * export's source registers, and both halves of that are read here from the programs' bytes.
 *
 * (ke) mapped parameter 0 to attribute 0 and measured the interpolated position: SPIs
 * SPI_PS_INPUT_CNTL_0 has OFFSET 0, but the export the pixel program actually reads is the
 * colour block, so the parameter is attribute 2. Returns -1 when either program does not
 * resolve, so the caller keeps its previous reading instead of a substituted one.
 * ------------------------------------------------------------------------- */
static int xf_vs_param_slot(unsigned offset)
{
    static uint64_t cached_prog, cached_body;
    static int cached_slot[16];
    static int have_cache;
    uint64_t prog = 0;
    const uint8_t *code = xform_program(0x48u, &prog);
    if (!code)
        return -1;
    uint64_t body = ((uint64_t)g_xf.sh[0x4du] << 32) | g_xf.sh[0x4cu];
    if (!have_cache || prog != cached_prog || body != cached_body) {
        have_cache = 1;
        cached_prog = prog;
        cached_body = body;
        int vgpr_slot[256];
        for (unsigned i = 0; i < 256u; i++)
            vgpr_slot[i] = -1;
        for (unsigned i = 0; i < 16u; i++)
            cached_slot[i] = -1;
        /* The fetch body: its S_LOAD_DWORDX4 fills four SGPRs with one descriptor of the table
         * (the offset selects it), and its MUBUF loads that descriptor's record into VGPRs. */
        const uint8_t *bp = NULL;
        for (uint64_t want = 0x200u; body && want >= 0x40u; want >>= 1) {
            bp = xf_resolve(body, want);
            if (bp)
                break;
        }
        if (bp) {
            int desc_sbase[64];
            for (unsigned i = 0; i < 64u; i++)
                desc_sbase[i] = -1;
            for (unsigned i = 0; i < 64u; i++) {
                uint32_t lo;
                memcpy(&lo, bp + i * 4u, 4u);
                if ((lo & 0xFF800000u) == 0xBE800000u) /* S_SETPC_B64: back to the trampoline */
                    break;
                if ((lo & 0xFC000000u) == 0xC0000000u && ((lo >> 22) & 0xFu) == 2u) {
                    /* S_LOAD_DWORDX4: SDST bits[20:15], offset bits[7:0] in dwords. */
                    unsigned sdst = (lo >> 15) & 0x3Fu, off = lo & 0xFFu;
                    if (sdst < 64u)
                        desc_sbase[sdst] = (int)(off / 4u);
                    continue;
                }
                if ((lo & 0xFC000000u) == 0xE0000000u) { /* MUBUF, two dwords */
                    uint32_t hi;
                    memcpy(&hi, bp + i * 4u + 4u, 4u);
                    unsigned op = (lo >> 18) & 0x7Fu; /* 3 = format_xyzw, 1 = format_x */
                    unsigned vdata = (hi >> 8) & 0xFFu, srsrc = (hi >> 16) & 0x1Fu;
                    unsigned base = srsrc * 4u;
                    i++;
                    if (base < 64u && desc_sbase[base] >= 0) {
                        unsigned ncomp = op >= 3u ? 4u : op + 1u;
                        for (unsigned c = 0; c < ncomp && vdata + c < 256u; c++)
                            vgpr_slot[vdata + c] = desc_sbase[base];
                    }
                    continue;
                }
            }
        }
        /* The vertex program's parameter exports, in ascending target order. */
        for (unsigned i = 0; i < 96u; i++) {
            uint32_t lo, hi;
            memcpy(&lo, code + i * 4u, 4u);
            if ((lo & 0xFC000000u) != 0xF8000000u) /* EXP */
                continue;
            memcpy(&hi, code + i * 4u + 4u, 4u);
            unsigned target = (lo >> 4) & 0x3Fu;
            unsigned src = hi & 0xFFu;
            if (target >= 32u && target - 32u < 16u)
                cached_slot[target - 32u] = src < 256u ? vgpr_slot[src] : -1;
        }
    }
    return offset < 16u ? cached_slot[offset] : -1;
}

/* ------------------------------------------------------------------------- *
 * (eq) The sampled texel.
 *
 * One decode for every consumer, so a format fixed here is fixed for the whole
 * draw list instead of for one atlas. The numbering is the T# DATA_FORMAT field
 * (the reference's DataFormat): 10 = 8_8_8_8, 37 = BC3. BC3 is the format the
 * 4096x4096 atlas bound by the content draws declares, and it was being read as
 * RGBA8, so its bytes were sampled as if they were pixels.
 * ------------------------------------------------------------------------- */
static uint64_t xf_texel_bytes(unsigned dfmt, unsigned w, unsigned h)
{
    switch (dfmt) {
    case 35: /* BC1 */
        return (uint64_t)((w + 3u) / 4u) * ((h + 3u) / 4u) * 8u;
    case 36: /* BC2 */
    case 37: /* BC3 */
    case 38: /* BC4 */
    case 39: /* BC5 */
        return (uint64_t)((w + 3u) / 4u) * ((h + 3u) / 4u) * 16u;
    default:
        return (uint64_t)w * h * 4u;
    }
}

static void xf_rgb565(unsigned c, float out[3])
{
    out[0] = (float)((c >> 11) & 0x1Fu) / 31.0f;
    out[1] = (float)((c >> 5) & 0x3Fu) / 63.0f;
    out[2] = (float)(c & 0x1Fu) / 31.0f;
}

/* BC3 (DXT5): bytes 0..7 are the alpha block (two endpoints, sixteen 3-bit indices),
 * bytes 8..15 the colour block (two RGB565 endpoints, sixteen 2-bit indices). */
static void xf_bc3_block(const uint8_t *blk, unsigned px, unsigned py, float out[4])
{
    unsigned a0 = blk[0], a1 = blk[1];
    unsigned ai = (unsigned)blk[2 + ((py * 4u + px) * 3u) / 8u] >>
                  (((py * 4u + px) * 3u) & 7u);
    /* The three-bit index can straddle the byte boundary: take it from the 48-bit field. */
    uint64_t abits = 0;
    for (unsigned k = 0; k < 6u; k++)
        abits |= (uint64_t)blk[2 + k] << (8u * k);
    unsigned idx = (unsigned)((abits >> ((py * 4u + px) * 3u)) & 7u);
    (void)ai;
    float alpha[8];
    alpha[0] = (float)a0 / 255.0f;
    alpha[1] = (float)a1 / 255.0f;
    if (a0 > a1) {
        for (unsigned i = 0; i < 6u; i++)
            alpha[2 + i] = ((float)(6u - i) * alpha[0] + (float)(1u + i) * alpha[1]) / 7.0f;
    } else {
        for (unsigned i = 0; i < 4u; i++)
            alpha[2 + i] = ((float)(4u - i) * alpha[0] + (float)(1u + i) * alpha[1]) / 5.0f;
        alpha[6] = 0.0f;
        alpha[7] = 1.0f;
    }
    unsigned c0 = (unsigned)blk[8] | ((unsigned)blk[9] << 8);
    unsigned c1 = (unsigned)blk[10] | ((unsigned)blk[11] << 8);
    float e0[3], e1[3];
    xf_rgb565(c0, e0);
    xf_rgb565(c1, e1);
    uint32_t cbits = (uint32_t)blk[12] | ((uint32_t)blk[13] << 8) | ((uint32_t)blk[14] << 16) |
                     ((uint32_t)blk[15] << 24);
    unsigned ci = (unsigned)((cbits >> (2u * (py * 4u + px))) & 3u);
    float col[4][3];
    for (unsigned c = 0; c < 3u; c++) {
        col[0][c] = e0[c];
        col[1][c] = e1[c];
        if (c0 > c1)
            col[2][c] = (2.0f * e0[c] + e1[c]) / 3.0f;
        else
            col[2][c] = (e0[c] + e1[c]) / 2.0f;
        col[3][c] = c0 > c1 ? (e0[c] + 2.0f * e1[c]) / 3.0f : 0.0f;
    }
    out[0] = col[ci][0];
    out[1] = col[ci][1];
    out[2] = col[ci][2];
    out[3] = alpha[idx];
}

/* One BC3 block's sixteen texels as RGBA bytes, with both palettes built once.
 *
 * `xf_bc3_block` answers one texel and rebuilds the two palettes (eight alpha values and four
 * colours) for each of the sixteen, and it converts each texel through floats: a 4096x4096 BC3
 * atlas is 1,048,576 blocks, and the decode took **688.2 ms** on the presenting frame
 * (measured 2026-12-09, pass (bj)) - a frame-path stall, not a warm-up. The palettes depend on
 * the block's endpoints only, so they belong outside the texel loop. The arithmetic below is
 * `xf_bc3_block`'s, in the same order and with the same float rounding, so the bytes are
 * identical; the decode line prints an FNV-1a checksum of the RGBA output so that claim is
 * checkable against the per-texel path's. */
static void xf_bc3_decode_block(const uint8_t *blk, uint8_t out[16][4])
{
    const unsigned a0 = blk[0], a1 = blk[1];
    float alpha[8];
    alpha[0] = (float)a0 / 255.0f;
    alpha[1] = (float)a1 / 255.0f;
    if (a0 > a1) {
        for (unsigned i = 0; i < 6u; i++)
            alpha[2 + i] = ((float)(6u - i) * alpha[0] + (float)(1u + i) * alpha[1]) / 7.0f;
    } else {
        for (unsigned i = 0; i < 4u; i++)
            alpha[2 + i] = ((float)(4u - i) * alpha[0] + (float)(1u + i) * alpha[1]) / 5.0f;
        alpha[6] = 0.0f;
        alpha[7] = 1.0f;
    }
    const unsigned c0 = (unsigned)blk[8] | ((unsigned)blk[9] << 8);
    const unsigned c1 = (unsigned)blk[10] | ((unsigned)blk[11] << 8);
    float e0[3], e1[3];
    xf_rgb565(c0, e0);
    xf_rgb565(c1, e1);
    float col[4][3];
    for (unsigned c = 0; c < 3u; c++) {
        col[0][c] = e0[c];
        col[1][c] = e1[c];
        if (c0 > c1)
            col[2][c] = (2.0f * e0[c] + e1[c]) / 3.0f;
        else
            col[2][c] = (e0[c] + e1[c]) / 2.0f;
        col[3][c] = c0 > c1 ? (e0[c] + 2.0f * e1[c]) / 3.0f : 0.0f;
    }
    uint64_t abits = 0;
    for (unsigned k = 0; k < 6u; k++)
        abits |= (uint64_t)blk[2 + k] << (8u * k);
    const uint32_t cbits = (uint32_t)blk[12] | ((uint32_t)blk[13] << 8) |
                           ((uint32_t)blk[14] << 16) | ((uint32_t)blk[15] << 24);
    /* The two palettes as bytes, with the same float arithmetic and the same +0.5 rounding
     * `xf_bc3_block` applies per texel: a texel is then four byte copies, so the 16.7 M texels
     * of a 4096x4096 atlas cost no float work beyond the endpoints. */
    uint8_t cpal[4][3];
    for (unsigned ci = 0; ci < 4u; ci++)
        for (unsigned c = 0; c < 3u; c++) {
            const float v = col[ci][c] * 255.0f + 0.5f;
            cpal[ci][c] = (uint8_t)(v < 0.0f ? 0.0f : (v > 255.0f ? 255.0f : v));
        }
    uint8_t apal[8];
    for (unsigned i = 0; i < 8u; i++) {
        const float v = alpha[i] * 255.0f + 0.5f;
        apal[i] = (uint8_t)(v < 0.0f ? 0.0f : (v > 255.0f ? 255.0f : v));
    }
    for (unsigned t = 0; t < 16u; t++) {
        const unsigned idx = (unsigned)((abits >> (t * 3u)) & 7u);
        const unsigned ci = (unsigned)((cbits >> (2u * t)) & 3u);
        uint8_t *p = out[t];
        p[0] = cpal[ci][0];
        p[1] = cpal[ci][1];
        p[2] = cpal[ci][2];
        p[3] = apal[idx];
    }
}

static unsigned xf_isqrt(unsigned v)
{
    unsigned r = 0;
    while ((r + 1u) * (r + 1u) <= v)
        r++;
    return r;
}

/* The one address decode this runtime uses, for both directions: where an element (a 4-byte
 * texel of an 8_8_8_8 target, or a 16-byte 4x4 BC3 block) sits in a surface laid out by
 * `tile_mode_index`, at `elems_per_row` elements per row. Same bytes for the store path and the
 * sampler, so the two cannot drift apart. Decoded from the reference's own tables: index 0 is
 * linear; index 10 is Display2DThin (shadPS4 video_core/amdgpu/tiling.h, Array2DTiledThin1),
 * whose 4 KB block holds a square run of elements - 32x32 at 4 bytes, 16x16 at 16 bytes - of
 * 8x8 (or 4x4) micro tiles at 256 B each, micro tiles row-major inside the block and blocks
 * row-major across the surface (Ryty TextureTiling.cpp, kLog2BlockThin4KB). */
static size_t xf_surface_offset_e(unsigned tile, unsigned elems_per_row, unsigned elem_bytes,
                                  unsigned x, unsigned y)
{
    if (tile == 0u || !elems_per_row || !elem_bytes)
        return ((size_t)y * elems_per_row + (size_t)x) * elem_bytes;
    const unsigned side = xf_isqrt(4096u / elem_bytes); /* elements across a 4 KB block */
    const unsigned mside = xf_isqrt(256u / elem_bytes); /* elements across a micro tile */
    const unsigned blocks_per_row = elems_per_row ? elems_per_row / side : 0u;
    size_t off = (size_t)(y / side) * blocks_per_row * 4096u + (size_t)(x / side) * 4096u;
    off += (size_t)(((y % side) / mside) * (side / mside) + ((x % side) / mside)) * 256u;
    off += (size_t)(((y % mside) * mside) + (x % mside)) * elem_bytes;
    return off;
}

int p2_texel_sample(unsigned dfmt, unsigned tile, const uint8_t *surf, unsigned w, unsigned h,
                    int x, int y, float out[4])
{
    return xf_texel(dfmt, tile, surf, w, h, x, y, out);
}

/* 4-byte texels: the colour-store path's view of the same decode. */
static size_t xf_surface_offset(unsigned tile, unsigned pitch_px, unsigned x, unsigned y)
{
    return xf_surface_offset_e(tile, pitch_px, 4u, x, y);
}

/* The tiling walk for a block-compressed surface, in block units. The PS4's texture layout for a
 * block-compressed surface is a row-major grid of 8x8-block tiles (32x32 texels, 1024 bytes), each
 * tile in Morton order with the index bits x0, y0, x1, y1, x2, y2 from the lowest. Read from
 * peggle2-nx's `lib/conv/ptx.js` (MORTON = [0, 3, 1, 4, 2, 5], `ps4Untile`, and the matching
 * `tools/ps4_dlc/ptx.py`; GPL-3.0, read for behaviour and reimplemented here). Measured (nf): this
 * walk decodes the guest's own 4096x4096 UI atlas into the title screen's own art (vertical
 * neighbour difference 0.88), where the generic walk above gives stripes (2.53 for its best tile,
 * 17.18 linear). A surface whose block row is not a whole number of tiles is read linearly, because
 * the tile walk cannot address it. */
static size_t xf_surface_offset_bc(unsigned tile, unsigned blocks_per_row, unsigned bx, unsigned by)
{
    if (tile == 0u || !blocks_per_row || (blocks_per_row % 8u))
        return ((size_t)by * blocks_per_row + bx) * 16u;
    const unsigned tiles_per_row = blocks_per_row / 8u;
    const unsigned inside = (bx & 1u) | ((by & 1u) << 1) | (((bx >> 1) & 1u) << 2) |
                            (((by >> 1) & 1u) << 3) | (((bx >> 2) & 1u) << 4) |
                            (((by >> 2) & 1u) << 5);
    const size_t t = (size_t)(by / 8u) * tiles_per_row + (bx / 8u);
    return (t * 64u + inside) * 16u;
}

/* One reader for a GCN/Orbis image resource descriptor (T#), field for field from the vendored
 * reference (third_party/refs/shadPS4/src/video_core/amdgpu/resource.h, struct Image):
 *   [37:0] BASE_256B, [39:38] MTYPE_L2, [51:40] MIN_LOD, [57:52] DATA_FORMAT, [61:58] NUM_FORMAT,
 *   [63:62] MTYPE, [77:64] WIDTH-1, [91:78] HEIGHT-1, [108:96] DEPTH-1, [116:112] TILING_INDEX,
 *   [143:130] PITCH-1 (word 3 bits [26:13]), TYPE in word 2 bits [63:60].
 * The sampler, the composition and the inventory all decode through this one function, so no
 * second reader can disagree with the values that are reported. */
struct xf_image {
    uint32_t raw[4];
    uint64_t base_field; /* BASE_256B as encoded */
    uint64_t addr;       /* base_field << 8 */
    unsigned dfmt, nfmt, mtype, tile, width, height, depth, pitch;
    int tile_legal; /* a tiling_index the reference names (0..26, 31) */
};

static struct xf_image xf_image_decode(const uint32_t d[4])
{
    struct xf_image im;
    memset(&im, 0, sizeof(im));
    memcpy(im.raw, d, sizeof(im.raw));
    const uint64_t lo = (uint64_t)d[0] | ((uint64_t)d[1] << 32);
    im.base_field = lo & 0x3FFFFFFFFFull;
    im.addr = im.base_field << 8;
    im.dfmt = (unsigned)((lo >> 52) & 0x3Fu);
    im.nfmt = (unsigned)((lo >> 58) & 0x0Fu);
    im.mtype = (unsigned)((lo >> 62) & 0x3u);
    im.width = (d[2] & 0x3FFFu) + 1u;
    im.height = ((d[2] >> 14) & 0x3FFFu) + 1u;
    im.tile = (d[3] >> 20) & 0x1Fu;
    im.depth = (d[3] & 0x1FFFu) + 1u;
    im.pitch = ((d[3] >> 13) & 0x3FFFu) + 1u;
    im.tile_legal = im.tile <= 26u || im.tile == 31u; /* amdgpu/tiling.h TileMode */
    return im;
}

static int xf_texel(unsigned dfmt, unsigned tile, const uint8_t *surf, unsigned w, unsigned h,
                    int x, int y, float out[4])
{
    if (!surf || x < 0 || y < 0 || (unsigned)x >= w || (unsigned)y >= h)
        return 0;
    switch (dfmt) {
    case 37: {
        /* BC3: 4x4 blocks of 16 bytes; the block index goes through the same decode as the
         * colour stores, so a tiled BC3 surface is read where it was written. */
        /* BC3 is one byte per texel (16 bytes per 4x4 block), and the tile geometry is defined in
         * texels, not in blocks: walking it with 16-byte "elements" indexes the wrong micro tile for
         * every block past the first and returns filler (measured (mx): the same dump scores 171.9
         * as 16-byte block units against 130.7 as texels, and a texel sample reads a real
         * (148, 72, 74)). The block's first texel is the block corner, so the offset is taken there. */
        const unsigned bx = (unsigned)x & ~3u, by = (unsigned)y & ~3u;
        const uint8_t *blk = surf + xf_surface_offset_bc(tile, w / 4u, bx / 4u, by / 4u);
        xf_bc3_block(blk, (unsigned)x & 3u, (unsigned)y & 3u, out);
        return 1;
    }
    case 10: {
        const uint8_t *p = surf + xf_surface_offset_e(tile, w, 4u, (unsigned)x, (unsigned)y);
        for (unsigned c = 0; c < 4u; c++)
            out[c] = (float)p[c] / 255.0f;
        return 1;
    }
    default:
        return 0;
    }
}

/* ------------------------------------------------------------------------- *
 * (eq) The pixel program's scalar reads.
 *
 * A pixel program that scales its sample does so with constants it loads itself:
 * `S_LOAD_DWORD* sN, s[base:base+1], off` reads from the guest buffer the user-data
 * pair s[base] points at, and `S_BUFFER_LOAD_DWORD* sN, s[base:+4], off` from the
 * buffer resource descriptor held in s[base..base+3]. The SGPR file starts as the
 * stage's user data (SH 0x0c onward), so every value here is guest state: no scale
 * is invented, and a load that does not resolve leaves its destination at zero.
 *
 * Field positions: SMRD op = bits[26:22], sdst = bits[21:15], sbase = bits[14:9],
 * immediate offset in dwords = bits[7:0] (tools/gpu_shader.py, the same field
 * layout as amdgpu/regs.h in the vendored reference).
 * ------------------------------------------------------------------------- */
#define P2_PS_SGPRS 128u

static void xf_ps_scalars(const uint8_t *code, unsigned dwords, uint32_t sg[P2_PS_SGPRS])
{
    for (unsigned i = 0; i < P2_PS_SGPRS; i++)
        sg[i] = g_xf.sh[0x0cu + (i < P2_XF_SHREGS - 0x10u ? i : 0u)]; /* user data window */
    for (unsigned at = 2u; at + 2u <= dwords; at += 2u) {
        uint32_t lo, hi;
        memcpy(&lo, code + at * 4u, 4u);
        memcpy(&hi, code + at * 4u + 4u, 4u);
        if (lo == 0xBEEB03FFu || (lo & 0xFFFF0000u) == 0xBF810000u)
            break;
        if ((lo & 0xFC000000u) != 0xC0000000u)   /* not SMRD */
            continue;
        unsigned op = (lo >> 22) & 0x1Fu;
        unsigned sdst = (lo >> 15) & 0x7Fu;
        unsigned sbase = (lo >> 9) & 0x3Fu;
        unsigned off = lo & 0xFFu;
        unsigned n = 0;
        int descriptor = 0;
        switch (op) {
        case 0: n = 1; break;
        case 1: n = 2; break;
        case 2: n = 4; break;
        case 3: n = 8; break;
        case 4: n = 16; break;
        case 8: n = 1; descriptor = 1; break;
        case 9: n = 2; descriptor = 1; break;
        case 10: n = 4; descriptor = 1; break;
        case 11: n = 8; descriptor = 1; break;
        case 12: n = 16; descriptor = 1; break;
        default: continue;
        }
        if (sbase + 1u >= P2_PS_SGPRS || sdst + n > P2_PS_SGPRS)
            continue;
        uint64_t base = ((uint64_t)sg[sbase + 1u] << 32) | sg[sbase];
        if (descriptor) {
            /* The V# in s[base..base+3]: dw0 base[31:0], dw1 bits 7:0 base[39:32]. */
            base = (uint64_t)sg[sbase] | ((uint64_t)(sg[sbase + 1u] & 0xFFu) << 32);
            base |= xf_map_tag();
        }
        const uint8_t *p = base ? xf_resolve(base + (uint64_t)off * 4u, (uint64_t)n * 4u) : NULL;
        if (!p)
            continue;
        for (unsigned k = 0; k < n; k++)
            memcpy(&sg[sdst + k], p + (size_t)k * 4u, 4u);
    }
}

/* Executes one draw's pixel stage as far as its own instructions define it: the
 * resource descriptor is fetched from the window IMAGE_SAMPLE names, decoded, and
 * sampled at the coordinates the interpolants carry; the colour written is what the
 * program's own arithmetic computes from those values. */

/* f32 -> f16 bits, round toward zero: the conversion V_CVT_PKRTZ_F16_F32 applies. */
static uint16_t xf_half_bits_rtz(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4u);
    uint32_t sign = (u >> 16) & 0x8000u;
    uint32_t expo = (u >> 23) & 0xFFu;
    uint32_t man = u & 0x7FFFFFu;
    if (expo == 0xFFu)
        return (uint16_t)(sign | 0x7C00u | (man ? 0x200u : 0u));
    int e = (int)expo - 127;
    if (e > 15)
        return (uint16_t)(sign | 0x7C00u);
    if (e < -14) {
        int shift = -14 - e;
        if (shift > 24)
            return (uint16_t)sign;
        return (uint16_t)(sign | ((man | 0x800000u) >> (shift + 13)));
    }
    return (uint16_t)(sign | ((uint32_t)(e + 15) << 10) | (man >> 13));
}

static float xf_half_to_float(uint16_t h)
{
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t expo = (h >> 10) & 0x1Fu;
    uint32_t man = h & 0x3FFu;
    uint32_t bits;
    if (expo == 0u) {
        if (!man)
            bits = sign;
        else {
            int e = -14;
            while (!(man & 0x400u)) {
                man <<= 1;
                e--;
            }
            bits = sign | ((uint32_t)(e + 127) << 23) | ((man & 0x3FFu) << 13);
        }
    } else if (expo == 0x1Fu) {
        bits = sign | 0x7F800000u | (man << 13);
    } else {
        bits = sign | ((expo + 112u) << 23) | (man << 13);
    }
    float f;
    memcpy(&f, &bits, 4u);
    return f;
}

/* Executes the tail of a pixel program that samples nothing: its V_CVT_PKRTZ_F16_F32 packs and
 * the compressed EXP that follows them. The packs' SGPR operand is the guest's own user data
 * (SGPR n = SH 0x0c + n); a VGPR operand the program never writes is the zero the fresh wave
 * starts with. Returns 0 when the program is not that shape, so nothing is invented for it. */
/* ---- P2_GPU_SCAN: what every draw of the run actually binds ------------------
 * The paint instrument costs two million pixels per full-screen draw, so a whole run cannot be
 * painted; it can be classified. This walks every draw, decodes the pixel program it binds and
 * records the user data the guest's own SET_SH_REG packets left in the window, the sampling
 * state, the texture descriptor it names and its format. It answers "which draws in this run
 * carry colour" from the command stream, without touching a pixel. */
static void xf_scan_draw(unsigned long draw_no)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("P2_GPU_SCAN");
        on = v && v[0] && v[0] != '0';
    }
    if (!on)
        return;
    static struct {
        uint64_t ps;
        unsigned long first, count;
        int sample;
        unsigned dfmt, w, h;
        uint32_t tb;
    } t[64];
    static unsigned n;
    static unsigned long scanned, sampling_draws, ud_nonzero_draws;
    uint64_t addr = 0;
    const uint8_t *code = xform_program(0x08u, &addr);
    if (!code)
        return;
    struct xf_psinfo ps;
    xf_ps_decode(code, 0x400u, &ps);
    scanned++;
    int udnz = 0;
    for (unsigned i = 0; i < 16u; i++)
        if (g_xf.sh[0x0c + i]) {
            udnz = 1;
            break;
        }
    if (udnz)
        ud_nonzero_draws++;
    if (ps.sample)
        sampling_draws++;
    unsigned k = 0;
    while (k < n && t[k].ps != addr)
        k++;
    if (k == n && n < 64u) {
        t[n].ps = addr;
        t[n].first = draw_no;
        t[n].count = 0;
        t[n].sample = ps.sample;
        t[n].dfmt = 0;
        t[n].w = t[n].h = 0;
        t[n].tb = 0;
        if (ps.sample) {
            uint32_t d[4];
            memcpy(d, &g_xf.sh[0x0cu + ps.srsrc * 4u], sizeof(d));
            t[n].dfmt = (d[1] >> 20) & 0x3Fu;
            t[n].w = (d[2] & 0x3FFFu) + 1u;
            t[n].h = ((d[2] >> 14) & 0x3FFFu) + 1u;
            t[n].tb = d[0];
        }
        n++;
        fprintf(stderr,
                "[scan] program %u: ps 0x%llx first at draw #%lu, sample %d (vdata v%u), T# 0x%08x "
                "%ux%u dfmt %u; ud s0..s7 %08x %08x %08x %08x %08x %08x %08x %08x\n",
                n, (unsigned long long)addr, draw_no, ps.sample, ps.vdata, t[n - 1u].tb,
                t[n - 1u].w, t[n - 1u].h, t[n - 1u].dfmt, g_xf.sh[0x0c], g_xf.sh[0x0d],
                g_xf.sh[0x0e], g_xf.sh[0x0f], g_xf.sh[0x10], g_xf.sh[0x11], g_xf.sh[0x12],
                g_xf.sh[0x13]);
        {
            const uint32_t *pw = (const uint32_t *)(const void *)code;
            fprintf(stderr, "[scan]   words:");
            for (unsigned w = 0; w < 56u; w++)
                fprintf(stderr, " %08x", pw[w]);
            fprintf(stderr, "\n[scan]   decoded: srsrc %u ssamp %u vaddr v%u vdata v%u dmask %x "
                            "sample %d muls %u paks %u exp en %x target %u compr %u\n",
                    ps.srsrc, ps.ssamp, ps.vaddr, ps.vdata, ps.dmask, ps.sample, ps.muls, ps.paks,
                    ps.exp_en, ps.exp_target, ps.exp_compr);
        }
    } else if (k < n) {
        t[k].count++;
    }
    if (draw_no && draw_no % 25000ul == 0ul)
        fprintf(stderr,
                "[scan] draw #%lu: %lu scanned, %lu bind a sampling program, %lu have non-zero PS "
                "user data, %u distinct program(s)\n",
                draw_no, scanned, sampling_draws, ud_nonzero_draws, n);
}

/* ---- the pixel stage's own register file and arithmetic --------------------
 * The guest's content programs are not a single sample times a parameter. The one that paints
 * this run's content takes three single-channel samples, combines them with constants it loads
 * out of a buffer whose address is in its user data, and exports the packed result. Executing
 * that needs the program's scalar loads and its VOP2 chain, not a model of what they probably
 * do, so both are executed here from the decoded program. */

/* A VOP2/VOP1 src0 field is eight bits wide: 0-239 name an SGPR, 240-247 are the inline
 * constants. Reading nine bits (as the first version of this file did) turned "s2" into
 * "inline 0.0" and "s3 * v7" into "2.0 * v7", which is what made the present program's export
 * a constant while its sampled input varied. The widths are the ones gpu/gcn_decode.cpp and
 * the ISA both give: opcode bits[30:25], vdst bits[24:17], src0 bits[7:0] (or [8:0] only where
 * the encoding says so) and vsrc1 bits[16:9]. */

/* The guest's pixel user data, then the program's own scalar loads against guest memory. The
 * loads are what compute the descriptors of the second and third sample: their base pair is
 * PS user data words 2:3, which the guest's SET_SH_REG packets do write (non-zero). */
static void xf_ps_sgprs(const struct xf_psinfo *ps, uint32_t sg[128], char *note, size_t notelen)
{
    memset(sg, 0, 128u * sizeof(sg[0]));
    for (unsigned n = 0; n < 16u; n++)
        sg[n] = g_xf.sh[0x0cu + n];
    note[0] = 0;
    for (unsigned i = 0; i < ps->nsmem; i++) {
        unsigned op = ps->smem[i].op, sdst = ps->smem[i].sdst;
        unsigned sbase = ps->smem[i].sbase, off = ps->smem[i].off;
        unsigned width;
        if (op <= 4u)
            width = 1u << op; /* S_LOAD_DWORD, X2, X4, X8, X16 */
        else if (op >= 10u && op <= 13u)
            width = 1u << (op - 10u); /* S_BUFFER_LOAD_DWORD .. X8 */
        else
            continue;
        if (sdst + width > 128u || sbase * 2u + 1u >= 128u)
            continue;
        uint64_t base;
        if (op <= 4u)
            base = ((uint64_t)sg[sbase * 2u + 1u] << 32) | sg[sbase * 2u];
        else
            base = sg[sbase * 2u] | ((uint64_t)(sg[sbase * 2u + 1u] & 0xFFu) << 32);
        uint64_t addr = base + (uint64_t)off * 4u;
        const uint8_t *src = addr ? xf_resolve(addr, (uint64_t)width * 4u) : NULL;
        if (!src) {
            size_t used = strlen(note);
            snprintf(note + used, notelen - used, " s%u<-[s%u:%u]+%u did not resolve at 0x%llx;",
                     sdst, sbase * 2u, sbase * 2u + 1u, off, (unsigned long long)addr);
            continue;
        }
        memcpy(&sg[sdst], src, (size_t)width * 4u);
    }
}

/* One pixel through the program: samples at the interpolated coordinate, the VOP2 chain in
 * program order, then the export. Returns 0 when a sample's descriptor does not resolve. */
static int xf_ps_pixel(const struct xf_psinfo *ps, const uint32_t sg[128], const float uv[2],
                       int uv_pixels, const float *interp, float out[4])
{
    float vg[256];
    memset(vg, 0, sizeof(vg));
    for (unsigned i = 0; i < ps->nmimg; i++) {
        const uint32_t *d = &sg[ps->mimg[i].srsrc * 4u];
        struct xf_image im = xf_image_decode(d);
        uint32_t dw3 = d[3];
        unsigned dfmt = im.dfmt;
        unsigned fwidth = im.width;
        unsigned fheight = im.height;
        uint8_t *surf = (uint8_t *)(uintptr_t)xf_resolve_gcn((uint32_t)d[0],
                                                             xf_texel_bytes(dfmt, fwidth, fheight));
        if (!surf)
            surf = (uint8_t *)(uintptr_t)xf_resolve_gcn((uint32_t)d[0], 0x1000u);
        if (!surf)
            return 0;
        (void)dw3;
        float tu = uv_pixels ? uv[0] : uv[0] * (float)fwidth;
        float tv = uv_pixels ? uv[1] : uv[1] * (float)fheight;
        int ix = (int)floorf(tu), iy = (int)floorf(tv);
        if (ix < 0) ix = 0;
        if (iy < 0) iy = 0;
        if (ix > (int)fwidth - 1) ix = (int)fwidth - 1;
        if (iy > (int)fheight - 1) iy = (int)fheight - 1;
        float tex[4];
        if (!xf_texel(dfmt, im.tile, surf, fwidth, fheight, ix, iy, tex))
            return 0;
        unsigned base = ps->mimg[i].vdata, mask = ps->mimg[i].dmask, slot = 0;
        for (unsigned c = 0; c < 4u; c++) {
            if (!(mask & (1u << c)))
                continue;
            if (base + slot < 256u)
                vg[base + slot] = tex[c];
            slot++;
        }
    }
    /* The program's interpolants, before its arithmetic runs: V_INTERP writes the value of
     * PARAM p channel c into a VGPR, and the caller supplies those per-pixel values from the
     * attributes the fetch prologue delivered. Without this seeding the export of a program that
     * packs an interpolated register reads a VGPR nothing ever wrote, which is what made the fill
     * export 0 whatever the guest's attribute held. */
    if (interp) {
        for (unsigned i = 0; i < ps->interp_count && i < 8u; i++) {
            unsigned par = ps->interp_attr[i], ch = ps->interp_chan[i], r = ps->interp_vgpr[i];
            if (par < 8u && ch < 4u && r < 256u)
                vg[r] = interp[par * 4u + ch];
        }
    }
    for (unsigned i = 0; i < ps->nalu; i++) {
        unsigned op = ps->alu[i].op, dst = ps->alu[i].vdst;
        if (dst >= 256u)
            continue;
        float a = xf_src0_value(ps->alu[i].src0, sg, vg);
        unsigned s1 = ps->alu[i].vsrc1;
        float b = s1 < 256u ? vg[s1] : 0.0f;
        if (op == 63u) { /* V_MOV_B32: src0 is an SGPR, a VGPR or an inline constant */
            uint32_t bits = xf_src_bits(ps->alu[i].src0, sg, vg);
            memcpy(&vg[dst], &bits, 4u);
        } else if (op == 8u) { /* V_MUL_F32 */
            vg[dst] = a * b;
        } else if (op == 31u) { /* V_MAC_F32 */
            vg[dst] = vg[dst] + a * b;
        } else if (op == 47u) { /* V_CVT_PKRTZ_F16_F32 */
            uint32_t packed = (uint32_t)xf_half_bits_rtz(b) << 16 | (uint32_t)xf_half_bits_rtz(a);
            memcpy(&vg[dst], &packed, 4u);
        }
    }
    if (ps->exp_compr) {
        for (unsigned e = 0; e < 2u; e++) {
            uint32_t packed;
            unsigned src = ps->exp_src[e];
            if (src >= 256u)
                continue;
            memcpy(&packed, &vg[src], 4u);
            out[e * 2u] = xf_half_to_float(packed & 0xFFFFu);
            out[e * 2u + 1u] = xf_half_to_float(packed >> 16);
        }
    } else {
        for (unsigned e = 0; e < 4u; e++) {
            unsigned src = ps->exp_src[e];
            out[e] = src < 256u ? vg[src] : 0.0f;
        }
    }
    return 1;
}

/* Does this program's export actually carry its sampled texel? The presented program's bytes
 * say no: its sample lands in v2..v5 and two V_MUL_F32 then overwrite v2/v3 before the packs read
 * them, so its export is built from user-data SGPRs and interpolated attributes. Writing such an
 * export over a registered surface would erase the colour the guest did draw there, so the
 * decision is made from the program's own dataflow: walk the arithmetic in order, track which
 * registers still hold a sample-derived value, and ask whether an EXP source is one of them. */
static int xf_ps_export_uses_sample(const struct xf_psinfo *ps)
{
    if (!ps->nmimg)
        return 0;
    unsigned char from_sample[256];
    memset(from_sample, 0, sizeof(from_sample));
    for (unsigned i = 0; i < ps->nmimg; i++) {
        unsigned base = ps->mimg[i].vdata, mask = ps->mimg[i].dmask, slot = 0;
        for (unsigned c = 0; c < 4u; c++) {
            if (!(mask & (1u << c)))
                continue;
            if (base + slot < 256u)
                from_sample[base + slot] = 1;
            slot++;
        }
    }
    for (unsigned i = 0; i < ps->nalu; i++) {
        unsigned op = ps->alu[i].op, dst = ps->alu[i].vdst;
        if (dst >= 256u)
            continue;
        unsigned s1 = ps->alu[i].vsrc1;
        unsigned k0 = xf_src_kind(ps->alu[i].src0);
        unsigned s0v = (ps->alu[i].src0 - 256u) & 255u;
        int from_s0 = k0 == XF_OP_VGPR && from_sample[s0v];
        int from_s1 = s1 < 256u && from_sample[s1];
        if (op == 47u || op == 8u || op == 31u) /* pack/mul/mac: both operands feed the result */
            from_sample[dst] = (unsigned char)((from_s0 || from_s1) ? 1 : 0);
        else if (op == 63u) /* mov: derived from its source only */
            from_sample[dst] = (unsigned char)(from_s0 ? 1 : 0);
    }
    for (unsigned e = 0; e < 4u; e++) {
        unsigned src = ps->exp_src[e];
        if (src < 256u && from_sample[src])
            return 1;
    }
    return 0;
}

/* ---- P2_GPU_TARGETS: who writes the surface a flip presents? -----------------
 * For every draw, the colour target the guest has bound is compared with the buffers actually
 * registered with sceVideoOutSubmitFlip, both as the exact base word and as a range containing
 * it. For a match it reports the draw index, the bound pixel program, the program's own sample
 * descriptor and whether that program's export carries its sampled texel. Nothing is painted;
 * this is attribution from the guest's own command stream. */
static void xf_targetscan_draw(unsigned long draw_no)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("P2_GPU_TARGETS");
        on = v && v[0] && v[0] != '0';
    }
    if (!on)
        return;
    static unsigned long seen[8];
    uint64_t target = (uint64_t)g_xf.ctx[0x318];
    int matched = xform_scanout_of(target);
    if (matched < 0)
        return;
    static unsigned long limit;
    if (!limit) {
        const char *v = getenv("P2_GPU_TARGETS_MAX");
        limit = (v && v[0]) ? (unsigned long)strtoul(v, NULL, 0) : 40ul;
    }
    if (seen[matched] >= limit)
        return;
    seen[matched]++;
    uint64_t ps_addr = 0;
    const uint8_t *code = xform_program(0x08u, &ps_addr);
    if (!code)
        return;
    struct xf_psinfo ps;
    xf_ps_decode(code, 0x400u, &ps);
    uint32_t sg[128];
    char note[512];
    int uses = 0;
    uint32_t tb = 0, tw = 0, th = 0, tfmt = 0;
    if (ps.nmimg) {
        xf_ps_sgprs(&ps, sg, note, sizeof(note));
        const uint32_t *d = &sg[ps.mimg[0].srsrc * 4u];
        tb = d[0];
        tw = (d[2] & 0x3FFFu) + 1u;
        th = ((d[2] >> 14) & 0x3FFFu) + 1u;
        tfmt = (d[1] >> 20) & 0x3Fu;
    }
    uses = xf_ps_export_uses_sample(&ps);
    fprintf(stderr,
            "[targets] draw #%lu -> registered buffer %d (CB 0x%llx): ps 0x%llx, sample %d (%u "
            "IMAGE_SAMPLE), export carries sample: %s, T# 0x%08x %ux%u dfmt %u, ud s1 %08x s3 %08x\n",
            draw_no, matched, (unsigned long long)target, (unsigned long long)ps_addr, ps.sample,
            ps.nmimg, uses ? "yes" : "no", tb, tw, th, tfmt, g_xf.sh[0x0d], g_xf.sh[0x0f]);
    fprintf(stderr,
            "[targets] draw #%lu CB_COLOR0: BASE %08x SIZE %08x INFO %08x VIEW %08x CMASK %08x "
            "| DB_Z %08x..%08x\n",
            draw_no, g_xf.ctx[0x318], g_xf.ctx[0x319], g_xf.ctx[0x31a], g_xf.ctx[0x31b],
            g_xf.ctx[0x31c] + g_xf.ctx[0x31d], g_xf.ctx[0x2f0], g_xf.ctx[0x2f1]);
}

/* ---- the draw that samples the watched surface, from the guest's own stream ------- *
 *
 * The sampler's descriptor is not in the register window: the pixel program loads it from a
 * resource table in guest memory with its own S_LOAD/S_BUFFER_LOAD. So the stream is read the way
 * the paint stage reads it - decode the bound PS, fill its SGPRs from the user-data window through
 * the loads the program performs (`xf_ps_sgprs`), and decode each image descriptor with
 * `xf_image_decode` - and a draw is named as the sampler when one of those descriptors carries the
 * watched base. No second descriptor decode is added. Each match reports the image slot, the
 * descriptor's own words, the render target the draw binds and whether that target is a registered
 * flip buffer, which is what says whether the copy can land where the guest presents.
 */
static int g_sample_hit;

static void xf_sample_draw(unsigned long draw_no)
{
    static uint32_t watch;
    static int init, said_more;
    static unsigned long matches, printed;
    if (!init) {
        init = 1;
        watch = xf_watch_word();
    }
    if (!watch)
        return;
    if (xf_trace_max_draw() && draw_no > xf_trace_max_draw())
        return;
    uint64_t ps_addr = 0;
    const uint8_t *code = xform_program(0x08u, &ps_addr);
    if (!code)
        return;
    struct xf_psinfo ps;
    xf_ps_decode(code, 0x400u, &ps);
    if (!ps.nmimg)
        return;
    uint32_t sg[128];
    char note[512];
    static int debug = -1;
    static unsigned long shown;
    if (debug < 0) {
        const char *v = getenv("P2_GPU_SAMPLE_DEBUG");
        debug = v && v[0] && v[0] != '0';
    }
    xf_ps_sgprs(&ps, sg, note, sizeof(note));
    if (debug && shown++ < 24u) {
        fprintf(stderr,
                "[sample] draw #%lu: ps 0x%llx sample %d (%u IMAGE_SAMPLE), %u image(s), note:%s\n",
                draw_no, (unsigned long long)ps_addr, ps.sample, ps.nmimg, ps.nmimg,
                note[0] ? note : " none");
        for (unsigned i = 0; i < ps.nmimg; i++) {
            const uint32_t *dd = &sg[ps.mimg[i].srsrc * 4u];
            struct xf_image ci = xf_image_decode(dd);
            fprintf(stderr, "[sample] draw #%lu:   image %u s%u %08x %08x %08x %08x base 0x%llx %ux%u\n",
                    draw_no, i, ps.mimg[i].srsrc, dd[0], dd[1], dd[2], dd[3],
                    (unsigned long long)ci.base_field, ci.width, ci.height);
        }
    }
    int slot = -1;
    struct xf_image im;
    memset(&im, 0, sizeof(im));
    const char *whow = NULL;
    const uint8_t *whost = xf_watch_footprint_base(watch, xf_watch_bytes(), &whow);
    for (unsigned i = 0; i < ps.nmimg; i++) {
        const uint32_t *d = &sg[ps.mimg[i].srsrc * 4u];
        struct xf_image cand = xf_image_decode(d);
        if ((uint32_t)cand.base_field == watch) {
            slot = (int)i;
            im = cand;
            break;
        }
        if (!whost)
            continue;
        const char *how = NULL;
        const uint8_t *host = xf_resolve_gcn_ex((uint32_t)cand.base_field, xf_watch_bytes(), &how);
        if (host && host == whost) {
            slot = (int)i;
            im = cand;
            break;
        }
    }
    /* The watched base is reported as it appears, but so is every other base a draw samples: the
     * set is what says whether the watched surface is sampled at all in this run, and at which
     * draw, instead of leaving "no match" as an unexplained absence. */
    for (unsigned i = 0; i < ps.nmimg; i++) {
        const uint32_t *dd = &sg[ps.mimg[i].srsrc * 4u];
        struct xf_image ci = xf_image_decode(dd);
        static uint32_t seen[16];
        static unsigned long seen_draw[16];
        static unsigned nseen, said_full;
        unsigned k = 0;
        for (; k < nseen; k++)
            if (seen[k] == (uint32_t)ci.base_field)
                break;
        if (k < nseen)
            continue;
        if (nseen >= 16u) {
            if (!said_full) {
                said_full = 1;
                fprintf(stderr, "[sample] more than 16 distinct sampled bases; further ones are not "
                                "listed\n");
            }
            continue;
        }
        seen[nseen] = (uint32_t)ci.base_field;
        seen_draw[nseen] = draw_no;
        nseen++;
        const char *how = NULL;
        const uint8_t *host = xf_resolve_gcn_ex((uint32_t)ci.base_field, xf_watch_bytes(), &how);
        char hold[256];
        if (host)
            p2_direct_describe_host((uintptr_t)host, 0x1000u, hold, sizeof(hold));
        else
            snprintf(hold, sizeof(hold), "does not resolve");
        uint32_t w0 = 0, w1 = 0, w8 = 0;
        if (host) {
            memcpy(&w0, host, 4u);
            memcpy(&w1, host + 4u, 4u);
            memcpy(&w8, host + 0x20u, 4u);
        }
        fprintf(stderr,
                "[sample] base #%u first sampled by draw #%lu: %08x %08x %08x %08x base 0x%llx "
                "%ux%u dfmt %u tile %u -> host 0x%llx (%s) [%s] words +0 %08x +4 %08x +0x20 %08x%s\n",
                nseen, draw_no, dd[0], dd[1], dd[2], dd[3], (unsigned long long)ci.base_field,
                ci.width, ci.height, ci.dfmt, ci.tile, (unsigned long long)(uintptr_t)host,
                how ? how : "no stage", hold, w0, w1, w8,
                (uint32_t)ci.base_field == watch ? " <- the watched base" : "");
        (void)seen_draw;
    }
    if (slot < 0)
        return;
    matches++;
    if (printed >= 16u) {
        if (!said_more) {
            said_more = 1;
            fprintf(stderr,
                    "[sample] draws after this one that sample 0x%08x are counted, not printed\n",
                    watch);
        }
        return;
    }
    printed++;
    uint64_t target = (uint64_t)g_xf.ctx[0x318];
    int buffer = xform_scanout_of(target);
    const uint8_t *dst = xf_resolve_gcn(g_xf.ctx[0x318], 0x1000u);
    char held[384];
    if (dst)
        p2_direct_describe_host((uintptr_t)dst, 0x1000u, held, sizeof(held));
    else
        snprintf(held, sizeof(held), "the target does not resolve");
    const uint32_t *d = &sg[ps.mimg[slot].srsrc * 4u];
    fprintf(stderr,
            "[sample] draw #%lu: ps 0x%llx IMAGE_SAMPLE %d descriptor s%u %08x %08x %08x %08x -> base "
            "0x%llx %ux%u dfmt %u nfmt %u tile %u mtype %u (%s)\n",
            draw_no, (unsigned long long)ps_addr, slot, ps.mimg[slot].srsrc, d[0], d[1], d[2], d[3],
            (unsigned long long)im.base_field, im.width, im.height, im.dfmt, im.nfmt, im.tile,
            im.mtype, im.tile_legal ? "legal tiling" : "illegal tiling");
    fprintf(stderr,
            "[sample] draw #%lu: render target CB 0x%08x %s (%d), host 0x%llx: %s; %lu draw(s) so far "
            "sample 0x%08x\n",
            draw_no, g_xf.ctx[0x318],
            buffer >= 0 ? "is a registered flip buffer" : "is not a registered flip buffer", buffer,
            (unsigned long long)(uintptr_t)dst, held, matches, watch);
    /* Handed to the dispatch site in the same draw, which is the only place that knows whether
     * this draw was executed and what it wrote. */
    g_sample_hit = 1;
}


static int xf_ps_solid(const struct xf_psinfo *ps, float out[4], char *note, size_t notelen)
{
    if (ps->exp_target != 0u || !ps->paks || !ps->exp_compr)
        return 0;
    uint16_t h[64][2];
    memset(h, 0, sizeof(h));
    char n1[300];
    size_t k = 0;
    n1[0] = 0;
    for (unsigned p = 0; p < ps->paks && p < 2u; p++) {
        unsigned dst = ps->pak_dst[p] & 63u;
        uint32_t sa = 0;
        float a = 0.0f;
        if (ps->pak_src0_kind[p] == XF_OP_SGPR) {
            unsigned reg = (0x0cu + (ps->pak_src0[p] & 127u)) & 0xFFu;
            sa = g_xf.sh[reg];
            memcpy(&a, &sa, 4u);
            k += (size_t)snprintf(n1 + k, sizeof(n1) - k,
                                  "pak%u v%u <- SGPR %u (SH 0x%02x = %08x, as float %.9g); ", p,
                                  dst, ps->pak_src0[p], reg, sa, (double)a);
        } else {
            k += (size_t)snprintf(n1 + k, sizeof(n1) - k,
                                  "pak%u v%u <- %s code %u (no scalar value); ", p, dst,
                                  ps->pak_src0_kind[p] == XF_OP_VGPR ? "VGPR" : "inline", 
                                  ps->pak_src0[p]);
        }
        h[dst][0] = xf_half_bits_rtz(a);
        h[dst][1] = xf_half_bits_rtz(0.0f);
    }
    unsigned r0 = ps->exp_src[0] & 63u, r1 = ps->exp_src[1] & 63u;
    out[0] = xf_half_to_float(h[r0][0]);
    out[1] = xf_half_to_float(h[r0][1]);
    out[2] = xf_half_to_float(h[r1][0]);
    out[3] = xf_half_to_float(h[r1][1]);
    if (!(ps->exp_en & 1u)) out[0] = 0.0f;
    if (!(ps->exp_en & 2u)) out[1] = 0.0f;
    if (!(ps->exp_en & 4u)) out[2] = 0.0f;
    if (!(ps->exp_en & 8u)) out[3] = 1.0f;
    snprintf(note, notelen,
             "%sEXP MRT0 compr=1 en=%x srcs v%u,v%u -> (%.6g %.6g %.6g %.6g)", n1, ps->exp_en, r0,
             r1, (double)out[0], (double)out[1], (double)out[2], (double)out[3]);
    return 1;
}

/* Where the guest's bound layout puts texel (x,y) of its colour target. Decoded from the
 * reference's own tables rather than assumed: CB_COLOR0_ATTRIB tile_mode_index 0 is linear;
 * index 10 is Display2DThin (shadPS4 amdgpu/tiling.h), an Array2DTiledThin1 macro tile whose
 * 4 KB block is 32x32 32-bit texels - 8x8 micro tiles of 8x8 texels, 256 B each (Ryty
 * TextureTiling.cpp: kLog2BlockThin4KB = {5,5} at 4 bytes per element). Micro tiles run
 * row-major inside the block, blocks row-major across the surface. */

/* The draw's own triangles, evaluated per pixel by the guest's own pixel program with the
 * guest's own interpolated parameters, written into the guest's own colour target at the pitch
 * its CB_COLOR0_SIZE declares. Nothing here is chosen by this file: the parameters are the
 * fetched attributes the prologue delivered for the slots the parameters name, the arithmetic is
 * the program's instruction list, the export is its EXP, and the destination is its CB_COLOR0
 * target with its own pitch. */
static int xf_ps_raster_params(unsigned long draw_no, const struct xf_psinfo *ps,
                               const uint32_t sg[128], uint32_t vcount, const float clip[][4],
                               const uint8_t *tab, int log)
{
    uint32_t w = 0, h = 0, vout_pitch = 0;
    uint64_t ps_addr = 0;
    if (!xform_program(0x08u, &ps_addr))
        return 0;
    if (p2_vo_surface(&w, &h, &vout_pitch) != 0 || !w || !h)
        return 0;
    /* CB_COLOR0_SIZE: PITCH_TILE_MAX in bits[10:0] (-1, eight-pixel units), HEIGHT_TILE_MAX in
     * bits[26:16]. The write pitch is the guest's, not the video-out surface's. */
    /* The bound colour-buffer state, decoded the way the vendored reference decodes it
     * (third_party/refs/shadPS4/src/video_core/amdgpu/regs_color.h, ColorBuffer): 0x318 base,
     * 0x319 pitch.tile_max[10:0] with Pitch() = (tile_max+1)<<3, 0x31a slice.tile_max[21:0] with
     * Height() = (tile_max+1)*64/Pitch(), 0x31b view, 0x31c info (format:5 at [6:2],
     * number_type:3 at [9:7], comp_swap:2 at [11:10]), 0x31d attrib (tile_mode_index:5 at [4:0]). */
    uint32_t sz = g_xf.ctx[0x319];
    uint32_t info = g_xf.ctx[0x31c];
    uint32_t attrib = g_xf.ctx[0x31d];
    uint32_t mask = g_xf.ctx[0x08e]; /* CB_TARGET_MASK: MRT0 in bits[3:0] */
    unsigned cb_dfmt = (info >> 2) & 0x1Fu;
    unsigned cb_nfmt = (info >> 7) & 7u;
    unsigned cb_swap = (info >> 10) & 3u;
    unsigned cb_tile = attrib & 0x1Fu;
    unsigned pitch_px = ((sz & 0x7FFu) + 1u) * 8u;
    unsigned pitch = pitch_px ? pitch_px * 4u : vout_pitch;
    /* The storage the guest's own bytes ask for, honoured rather than assumed: the micro/block
     * layout below is the thin-4KB block the bound tile mode names, decoded from the reference's
     * own tables. */
    int storable = cb_dfmt == 10u && (cb_tile == 0u || cb_tile == 10u);
    static unsigned long reported;
    if (!storable) {
        if (reported++ < 6u)
            fprintf(stderr,
                    "[shade] draw #%lu: CB_COLOR0 dfmt %u tile %u is not a layout this path stores\n",
                    draw_no, cb_dfmt, cb_tile);
        return 0;
    }
    if (reported++ < 6u)
        fprintf(stderr,
                "[shade] draw #%lu: CB_COLOR0 storage from the register bytes: dfmt %u nfmt %u swap "
                "%u tile %u pitch %u, TARGET_MASK %08x (MRT0 %x), INFO %08x ATTRIB %08x VIEW %08x "
                "SLICE %08x\n",
                draw_no, cb_dfmt, cb_nfmt, cb_swap, cb_tile,
                (int)(((sz & 0x7FFu) + 1u) * 8u), mask, mask & 0xFu, info, attrib,
                g_xf.ctx[0x31b], g_xf.ctx[0x31a]);
    uint8_t *dst = NULL;
    uint64_t dstaddr = 0;
    int presented = xform_scanout_of((uint64_t)g_xf.ctx[0x318]);
    if (presented >= 0) {
        uint64_t reg = 0;
        if (p2_vo_buffer_address(presented, &reg) == 0 && reg) {
            dst = (uint8_t *)(uintptr_t)reg;
            dstaddr = reg;
        }
    }
    if (!dst) {
        dst = (uint8_t *)(uintptr_t)xf_resolve_gcn(g_xf.ctx[0x318], (uint64_t)pitch * h);
        if (!dst)
            dst = (uint8_t *)(uintptr_t)xf_resolve_gcn(g_xf.ctx[0x318], 0x1000u);
        if (dst)
            dstaddr = ((uint64_t)g_xf.ctx[0x318] << 8) | xf_map_tag();
    }
    if (!dst) {
        fprintf(stderr, "[shade] draw #%lu: per-pixel export: target 0x%08x does not resolve\n",
                draw_no, g_xf.ctx[0x318]);
        return 0;
    }
    /* The parameters the program interpolates, from the attributes their slots name. */
    float attr[8][4][4];
    memset(attr, 0, sizeof(attr));
    for (unsigned par = 0; par < 8u; par++) {
        unsigned slot = xf_param_slot(par);
        for (unsigned v = 0; v < 4u && v < vcount; v++)
            if (!xf_fetch(tab, slot, v, attr[par][v]))
                memset(attr[par][v], 0, sizeof(attr[par][v]));
    }
    float xs = xf_ctx_float(0x10Fu), xo = xf_ctx_float(0x110u);
    float ys = xf_ctx_float(0x111u), yo = xf_ctx_float(0x112u);
    if (xs == 0.0f) xs = (float)w * 0.5f;
    if (ys == 0.0f) ys = -(float)h * 0.5f;
    if (xo == 0.0f) xo = (float)w * 0.5f;
    if (yo == 0.0f) yo = (float)h * 0.5f;
    unsigned long written = 0, nonzero = 0;
    static unsigned long logged;
    for (uint32_t t = 0; t + 2u < vcount; t++) {
        float ax = clip[t][0] * xs + xo, ay = clip[t][1] * ys + yo;
        float bx = clip[t + 1u][0] * xs + xo, by = clip[t + 1u][1] * ys + yo;
        float cx2 = clip[t + 2u][0] * xs + xo, cy2 = clip[t + 2u][1] * ys + yo;
        float area = (bx - ax) * (cy2 - ay) - (by - ay) * (cx2 - ax);
        if (area == 0.0f)
            continue;
        int x0 = (int)floorf(fminf(ax, fminf(bx, cx2)));
        int x1 = (int)ceilf(fmaxf(ax, fmaxf(bx, cx2)));
        int y0 = (int)floorf(fminf(ay, fminf(by, cy2)));
        int y1 = (int)ceilf(fmaxf(ay, fmaxf(by, cy2)));
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > (int)w) x1 = (int)w;
        if (y1 > (int)h) y1 = (int)h;
        for (int y = y0; y < y1; y++) {
            for (int x = x0; x < x1; x++) {
                float px = (float)x + 0.5f, py = (float)y + 0.5f;
                float e0 = ((cx2 - bx) * (py - by) - (cy2 - by) * (px - bx)) / area;
                float e1 = ((ax - cx2) * (py - cy2) - (ay - cy2) * (px - cx2)) / area;
                float e2 = ((bx - ax) * (py - ay) - (by - ay) * (px - ax)) / area;
                if ((e0 < 0.0f || e1 < 0.0f || e2 < 0.0f) &&
                    (e0 > 0.0f || e1 > 0.0f || e2 > 0.0f))
                    continue;
                float interp[32];
                memset(interp, 0, sizeof(interp));
                for (unsigned par = 0; par < 8u; par++)
                    for (unsigned c = 0; c < 4u; c++)
                        interp[par * 4u + c] = e0 * attr[par][0][c] + e1 * attr[par][1][c] +
                                               e2 * attr[par][2][c];
                float uv[2] = {interp[4], interp[5]};
                float out[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                if (!xf_ps_pixel(ps, sg, uv, 0, interp, out))
                    continue;
                uint8_t bytes[4];
                for (unsigned c = 0; c < 4u; c++) {
                    float f = out[c];
                    if (!(f > 0.0f)) f = 0.0f;
                    if (f > 1.0f) f = 1.0f;
                    bytes[c] = (uint8_t)(f * 255.0f + 0.5f);
                }
                uint32_t word = (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
                                ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
                memcpy(dst + xf_surface_offset(cb_tile, pitch_px, (unsigned)x, (unsigned)y),
                       bytes, 4u);
                written++;
                if (word & 0x00FFFFFFu)
                    nonzero++;
                if (log && logged < 6u) {
                    logged++;
                    uint32_t p0[4], p1[4];
                    memcpy(p0, &interp[0], sizeof(p0));
                    memcpy(p1, &interp[4], sizeof(p1));
                    fprintf(stderr,
                            "[shade] draw #%lu: per-pixel export at (%d,%d): param0 %08x %08x %08x "
                            "%08x, param1 %08x %08x -> %08x (pitch %u from CB_COLOR0_SIZE %08x)\n",
                            draw_no, x, y, p0[0], p0[1], p0[2], p0[3], p1[0], p1[1], word, pitch,
                            sz);
                }
            }
        }
    }
    if (written)
        fprintf(stderr,
                "[shade] draw #%lu: per-pixel export wrote %lu pixel(s), %lu with a non-zero "
                "channel, at pitch %u into 0x%llx (CB_COLOR0 SIZE %08x INFO %08x)\n",
                draw_no, written, nonzero, pitch, (unsigned long long)dstaddr, sz,
                g_xf.ctx[0x31a]);
    /* Write-order attribution: for every draw that writes a registered flip buffer, the whole
     * set of facts that decides the buffer's final word - the draw, its program, the parameters
     * it interpolated, the export word at the first covered pixel, and how many pixels it wrote.
     * The last line for a buffer is its final writer. */
    if (presented >= 0 && written) {
        uint32_t p0[4] = {0, 0, 0, 0}, pw = 0;
        memcpy(p0, &attr[0][0][0], sizeof(p0));
        memcpy(&pw, dst, 4u);
        fprintf(stderr,
                "[write] draw #%lu -> buffer %d: ps 0x%llx param0 %08x %08x %08x %08x, stored "
                "word at (0,0) %08x, %lu pixel(s) written, pitch %u, CB INFO %08x VIEW %08x\n",
                draw_no, presented, (unsigned long long)ps_addr,
                p0[0], p0[1], p0[2], p0[3], pw, written, pitch, g_xf.ctx[0x31a],
                g_xf.ctx[0x31b]);
    }
    return written ? 1 : 0;
}

/* Fills the draw's own triangles in its own target with the colour its program exports. */
static int g_shade_wrote;

static void xf_ps_fill_solid(unsigned long draw_no, uint32_t vcount, const float clip[][4],
                             const float col[4])
{
    uint32_t w = 0, h = 0, pitch = 0;
    if (p2_vo_surface(&w, &h, &pitch) != 0 || !w || !h)
        return;
    uint8_t *dst = NULL;
    int presented = xform_scanout_of((uint64_t)g_xf.ctx[0x318]);
    if (presented >= 0) {
        uint64_t reg = 0;
        if (p2_vo_buffer_address(presented, &reg) == 0 && reg)
            dst = (uint8_t *)(uintptr_t)reg;
    }
    if (!dst) {
        dst = (uint8_t *)(uintptr_t)xf_resolve_gcn(g_xf.ctx[0x318], (uint64_t)pitch * h);
        if (!dst)
            dst = (uint8_t *)(uintptr_t)xf_resolve_gcn(g_xf.ctx[0x318], 0x1000u);
    }
    if (!dst) {
        fprintf(stderr, "[shade] draw #%lu: solid export: target 0x%08x does not resolve\n",
                draw_no, g_xf.ctx[0x318]);
        return;
    }
    float xs = xf_ctx_float(0x10Fu), xo = xf_ctx_float(0x110u);
    float ys = xf_ctx_float(0x111u), yo = xf_ctx_float(0x112u);
    if (xs == 0.0f) xs = (float)w * 0.5f;
    if (ys == 0.0f) ys = -(float)h * 0.5f;
    if (xo == 0.0f) xo = (float)w * 0.5f;
    if (yo == 0.0f) yo = (float)h * 0.5f;
    uint8_t out[4];
    for (unsigned c = 0; c < 4u; c++) {
        float f = col[c];
        if (!(f > 0.0f)) f = 0.0f;
        if (f > 1.0f) f = 1.0f;
        out[c] = (uint8_t)(f * 255.0f + 0.5f);
    }
    unsigned long written = 0;
    for (uint32_t t = 0; t + 2u < vcount; t++) {
        float ax = clip[t][0] * xs + xo, ay = clip[t][1] * ys + yo;
        float bx = clip[t + 1u][0] * xs + xo, by = clip[t + 1u][1] * ys + yo;
        float cx2 = clip[t + 2u][0] * xs + xo, cy2 = clip[t + 2u][1] * ys + yo;
        float area = (bx - ax) * (cy2 - ay) - (by - ay) * (cx2 - ax);
        if (area == 0.0f)
            continue;
        int x0 = (int)floorf(fminf(ax, fminf(bx, cx2))), x1 = (int)ceilf(fmaxf(ax, fmaxf(bx, cx2)));
        int y0 = (int)floorf(fminf(ay, fminf(by, cy2))), y1 = (int)ceilf(fmaxf(ay, fmaxf(by, cy2)));
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > (int)w) x1 = (int)w;
        if (y1 > (int)h) y1 = (int)h;
        for (int y = y0; y < y1; y++) {
            for (int x = x0; x < x1; x++) {
                float px = (float)x + 0.5f, py = (float)y + 0.5f;
                float e0 = ((cx2 - bx) * (py - by) - (cy2 - by) * (px - bx)) / area;
                float e1 = ((ax - cx2) * (py - cy2) - (ay - cy2) * (px - cx2)) / area;
                float e2 = ((bx - ax) * (py - ay) - (by - ay) * (px - ax)) / area;
                if ((e0 < 0.0f || e1 < 0.0f || e2 < 0.0f) &&
                    (e0 > 0.0f || e1 > 0.0f || e2 > 0.0f))
                    continue;
                memcpy(dst + (size_t)y * pitch + (size_t)x * 4u, out, 4u);
                written++;
            }
        }
    }
    fprintf(stderr, "[shade] draw #%lu: solid export wrote %lu pixel(s) %02x%02x%02x%02x\n",
            draw_no, written, out[0], out[1], out[2], out[3]);
    if (written)
        g_shade_wrote = 1;
    {
        /* Every distinct colour the guest's own programs export, with the draw that first
         * produced it: the frame's palette as the guest defines it, not as this file guesses. */
        static uint32_t seen[16];
        static unsigned nseen;
        uint32_t v;
        memcpy(&v, out, 4u);
        unsigned k = 0;
        for (; k < nseen; k++)
            if (seen[k] == v)
                break;
        if (k == nseen && nseen < 16u) {
            seen[nseen++] = v;
            fprintf(stderr, "[solid] new export colour %08x at draw #%lu (%u distinct so far)\n", v,
                    draw_no, nseen);
        }
    }
}

/* ---- the default composition: the guest's own full-surface copies ------------ *
 *
 * Every frame this engine submits ends with draws that copy a 1920x1080 surface into the
 * surface a flip presents: the pixel program samples the source T# and exports it, and the
 * sample coordinates span the whole surface (measured: uv at pixel (0,0) is
 * (0.00026, 0.00046) = half a texel, i.e. an identity full-surface mapping). Those copies are
 * what put a frame on the screen, and until this pass the runtime executed none of them, so
 * every flip presented a buffer the guest had never had drawn into.
 *
 * This path executes them. It recognises the guest's own copy by its own state - the
 * destination register CB_COLOR0_BASE naming a registered flip buffer or a surface the
 * present copy samples, and a T# at SH 0x10 whose bounds equal the target's - and performs
 * the copy as a row copy. It is not a synthesised image and not a copy of any reference
 * frame: both ends are addresses the guest's command stream named, and the bytes moved are
 * the guest's own surface contents. A draw whose source does not match the target is left to
 * the instrumented stages and reported once, never guessed at.
 *
 * The cost is what decides where it may run: a full surface is 8.3 MB, so a pass costs a few
 * milliseconds. P2_GPU_COMPOSE=0 disables it; P2_GPU_COMPOSE_BUDGET_MS caps how many
 * milliseconds per second it may spend (default 120). */
static int compose_mode(void)
{
    static int mode = -1;
    if (mode < 0) {
        const char *v = getenv("P2_GPU_COMPOSE");
        mode = !(v && v[0] && v[0] == '0');
    }
    return mode;
}

/* Offscreen composition is the ordinary frame path now: the surface a flip presents is filled by
 * draws into surfaces of the guest's own (the fill layer writes 0x01f9bf80, 38 textured draws
 * compose it into 0x01f88900, and the present copy reads that). It was opt-in while the executor
 * for those draws did not exist, because following every offscreen draw cost frames for pixels
 * that could not land. `P2_GPU_COMPOSE_OFFSCREEN=0` turns it off for a run that wants the
 * scanout-only path. */
static int compose_offscreen(void)
{
    static int mode = -1;
    if (mode < 0) {
        const char *v = getenv("P2_GPU_COMPOSE_OFFSCREEN");
        mode = !(v && v[0] && v[0] == '0');
    }
    return mode;
}

/* Per submitting thread: the composition and atlas time credited to the submission in flight, so
 * the frame path's cost is attributed where it is spent (#bk next measurement). */
static __thread double t_retire_compose_ms;
static __thread double t_retire_atlas_ms;

static double g_compose_sec_start;
static double g_compose_ms_in_sec;
/* Draws the full-target row path executed, and draws that still took the per-pixel loop: the two
 * numbers that say whether the frame's composition cost is on the fast path. */
static unsigned long g_quad_row_path;
static unsigned long g_quad_loop_path;
static double g_last_submit_hle_ms, g_last_front_ms, g_last_front2_ms, g_last_retire_ms;
/* Draws whose own CB names a registered flip buffer: the frames the guest asks this port to put on
 * screen. Compared with the composed writes at the flip, this separates "the guest never asked"
 * from "the port refused" (measured (bm)). */
static unsigned long g_present_draws;
/* Present draws this runtime executed into their registered flip buffer, by any path. */
static unsigned long g_present_composed_any;
/* The same, per registered buffer: the flip that presents a buffer with 0 draws is a buffer the
 * guest never named as a target, which is a black frame this port did not refuse (measured (bm)). */
static unsigned long g_present_draws_buf[8];
static unsigned long g_present_writes_buf[8];
/* Per registered buffer: the source surface of the last copy this runtime executed into it, and
 * whether that copy happened since the buffer was last presented. A flip of a buffer with no copy
 * since the previous flip presents a bare cleared target, which is what 8 of 22 sampled flips did
 * (measured (bn)); the source is kept so the present can fill it instead of showing nothing. */
static uint64_t g_present_src_buf[8];
static unsigned g_present_src_w, g_present_src_h;
static uint8_t g_present_dirty_buf[8];

/* The surfaces a presented frame reads, as the presenter recorded them (`g_present_src_buf`). A draw
 * that fills one of them is part of the frame this flip shows, so the composition's byte budget must
 * not drop it - the rule the budget's own comment states. `xf_present_source()` cannot answer this
 * on its own: it is learned from draws that *sample* a surface, so the draws that *fill* the surface
 * the presenter copies from were never in that set and were charged to the budget instead (measured
 * 2026-12-10 (cx): `presented -1 present_source 0 budget 0` on the atlas draws that build the
 * composite). */
static int xf_present_paints(uint32_t cb)
{
    const uint64_t tagged = ((uint64_t)cb << 8) | xf_map_tag();
    for (unsigned i = 0; i < 8u; i++)
        if (g_present_src_buf[i] && g_present_src_buf[i] == tagged)
            return 1;
    return 0;
}

/* Whether a draw that samples `tsharp` may take the shared head scaffold (record 0: positions
 * `(0,0)/(1920,0)/(0,1080)/(1920,1080)`, UV `0..1`) as its geometry when its own window carries no UV
 * rect the reader accepts. The head is a *copy's* geometry - a full-target quad over the whole extent of
 * a surface - so only a draw that samples a surface the presented frame is built from may take it. The
 * three words are this guest's present chain (`01f9bf80 -> 01f88900` and back, then the flip); the
 * presenter's own record (`xf_present_paints()`) covers the rest. One owner for the question, so the
 * rule and the traces cannot drift apart. Kept as a function of its input so ctest pins it
 * (`tests/test_compose_quad.c`, case `compose_quad`). */
int p2_head_window_allowed(uint32_t tsharp);
int p2_head_window_allowed(uint32_t tsharp)
{
    if (tsharp == 0x01f9bf80u || tsharp == 0x01f88900u || tsharp == 0x01fc7680u)
        return 1;
    return xf_present_paints(tsharp);
}

/* `P2_GPU_COMPOSE_STATS=1` splits one draw's composition time into the work before the execution
 * decision (the geometry reads and the state census) and the four ways it can end (per-quad draw,
 * sampling blit, identity row copy), so a submission's cost is attributed to code, not a stage. */
static double g_ct_pre_ms, g_ct_quad_ms, g_ct_blit_ms, g_ct_copy_ms;
/* The whole composition of one flip: every `compose_try()` call's wall time, whatever stage it ended
 * in, so a per-flip figure is read rather than summed from stages. */
static double g_all_compose_ms;
/* The full-target row path's own census: how many copies it wrote, how many bytes, and how many
 * repeated the previous copy's (source, destination) pair, which is the redundancy a skip would
 * remove. */
static unsigned long g_row_writes, g_row_bytes, g_row_repeats, g_row_skipped;
static const uint8_t *g_row_last_src;
static uint8_t *g_row_last_dst;
static unsigned long g_row_last_draw;
static int compose_stats_on(void)
{
    static int on = -1;
    if (on < 0)
        on = getenv("P2_GPU_COMPOSE_STATS") != NULL;
    return on;
}

/* `P2_GPU_FLIP_COST=1` splits one flip's composition time, so the per-flip cost is read from a run
 * instead of derived from the flip rate. */
static int compose_cost_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("P2_GPU_FLIP_COST");
        on = compose_stats_on() || (v && v[0] && v[0] != '0');
    }
    return on;
}

void p2_gnm_flip_cost_report(unsigned long flip)
{
    /* (jj) A fused blend group never survives the flip it opened in. */
    blend_group_flush();
    if (!compose_cost_on())
        return;
    /* The interval is tracked on every flip; only the printing is filtered. `P2_GPU_FLIP_COST=2` prints
     * every flip, which is what a per-sample interval distribution is read from. */
    static double last_wall, last_cpu;
    const double wall = xform_now_ms(), cpu = xform_now_cpu_ms();
    const double interval = last_wall > 0.0 ? wall - last_wall : 0.0;
    const double busy = last_cpu > 0.0 ? cpu - last_cpu : 0.0;
    last_wall = wall;
    last_cpu = cpu;
    static unsigned told;
    const char *mode = getenv("P2_GPU_FLIP_COST");
    const int all = mode && mode[0] == '2';
    if (!all && (told > 40u || !(flip < 16u || (flip >= 440u && flip <= 560u) || flip % 200u == 0u)))
        return;
    told++;
    /* The flip's interval on the wall clock and on this thread's CPU clock, next to the composition: the
     * gap between them is time the host did not run this thread (measured (bs)). */
    fprintf(stderr,
            "[cost] flip %lu: interval %.2f ms wall / %.2f ms on this thread (%.2f off it), hle submit "
            "%.2f ms (start %.2f, begin %.2f, retire %.2f), composition %.2f ms total (stages: before "
            "the decision %.2f, per-quad %.2f, blit %.2f, copies %.2f)\n",
            flip, interval, busy, interval - busy, g_last_submit_hle_ms, g_last_front_ms,
            g_last_front2_ms, g_last_retire_ms, g_all_compose_ms, g_ct_pre_ms, g_ct_quad_ms,
            g_ct_blit_ms, g_ct_copy_ms);
    g_all_compose_ms = 0.0;
    g_ct_pre_ms = g_ct_quad_ms = g_ct_blit_ms = g_ct_copy_ms = 0.0;
}

static void compose_stats_print(void)
{
    static unsigned long n;
    if (!compose_stats_on())
        return;
    if (++n % 2000ul)
        return;
    fprintf(stderr,
            "[compose-stats] %lu draw(s): before the decision %.1f ms, per-quad draw %.1f ms, "
            "blit %.1f ms, identity copy %.1f ms; row path %lu, per-pixel loop %lu; row writes "
            "%lu (%lu MB, %lu repeated the previous source and target, %lu skipped)\n",
            n, g_ct_pre_ms, g_ct_quad_ms, g_ct_blit_ms, g_ct_copy_ms, g_quad_row_path,
            g_quad_loop_path, g_row_writes, g_row_bytes >> 20, g_row_repeats, g_row_skipped);
}
static unsigned long g_compose_calls;
static unsigned long g_compose_pixels;
static unsigned long g_compose_skipped;
static unsigned long g_compose_refused;

/* How much offscreen composition one presented frame may run, in draws.
 *
 * It used to be milliseconds per wall-clock second, and that made the presented pixels a function of
 * how fast the host ran: in a slow run fewer offscreen draws executed, so a part of the frame was
 * painted in one run and left as it was in another (measured (bo): the same flip presented 171,640
 * distinct colours in one run and 101,308 in another, and the differing region was the right-hand part
 * of the frame). A count per flip is a function of the guest's own stream: the same stream lets the
 * same draws through, whatever the host speed. */
/* ---- a copy the surfaces already agree with is not a copy (measured (bp)) -----------
 *
 * The trace shows the composite chain copying one pair of surfaces both ways inside one frame
 * (`01f9bf80 -> 01f88900`, then `01f88900 -> 01f9bf80`), 8.3 MB each, and one of the two costs the whole
 * step between 58.4 and 37.3 flips/s. When the second one runs, its source's content was produced by
 * copying its target and the target has not been written since, so both surfaces already hold the same
 * bytes. This records, per surface, its write serial and where its content came from; **every** write
 * path that this runtime performs a draw into records here, and a write that copies nothing known
 * records the content as unknown (0), which can never satisfy the test. */
struct p2_surface_rec {
    uint32_t word;
    unsigned long serial;
    uint32_t content_of;
    unsigned long content_serial;
};
static struct p2_surface_rec g_surf_rec[8];
static unsigned long g_surf_serial;
static unsigned long g_copy_noops;
static unsigned long long g_copy_noop_bytes;

static void surface_note(uint32_t word, uint32_t from)
{
    if (!word)
        return;
    struct p2_surface_rec *r = NULL;
    for (unsigned i = 0; i < 8u; i++)
        if (g_surf_rec[i].word == word)
            r = &g_surf_rec[i];
    for (unsigned i = 0; !r && i < 8u; i++)
        if (!g_surf_rec[i].word)
            r = &g_surf_rec[i];
    if (!r)
        return;
    r->word = word;
    r->serial = ++g_surf_serial;
    r->content_of = from;
    r->content_serial = 0ul;
    if (from) {
        for (unsigned i = 0; i < 8u; i++) {
            if (g_surf_rec[i].word == from) {
                r->content_serial = g_surf_rec[i].serial;
                break;
            }
        }
    }
}

/* True when `dst` already holds what `src` holds: `src`'s content came from `dst`, and `dst` has not been
 * written since that copy. */
static int surface_copy_is_noop(uint32_t src, uint32_t dst)
{
    if (!src || !dst || src == dst)
        return 0;
    const struct p2_surface_rec *s = NULL, *d = NULL;
    for (unsigned i = 0; i < 8u; i++) {
        if (g_surf_rec[i].word == src)
            s = &g_surf_rec[i];
        if (g_surf_rec[i].word == dst)
            d = &g_surf_rec[i];
    }
    if (!s || !d || !d->serial)
        return 0;
    return s->content_of == dst && s->content_serial == d->serial;
}

/* A textured full-target copy writes exactly the source bytes when every texel's alpha is 255: the row
 * path's blend then evaluates `t[3]/255 = 1` for every channel, so `t*1 + o*0` is `t` in float, exactly.
 * The scan runs once per decoded surface and is cached by its address and size. */
static int present_source_opaque(const uint8_t *atlas, size_t texels)
{
    if (!atlas || !texels)
        return 0;
    /* The verdict is a property of the surface's *current* bytes, and the page is rewritten every
     * flip, so the cache carries the flip it was taken on: a verdict from an earlier flip licenses a
     * skip against content that is no longer there (audit (hd)). One walk per surface per flip, cached
     * for every repeat within that flip. */
    static struct { const uint8_t *p; size_t n; unsigned long flip; int v; } cache[4];
    const unsigned long flip = p2_vo_flips();
    for (unsigned i = 0; i < 4u; i++)
        if (cache[i].p == atlas && cache[i].n == texels && cache[i].flip == flip)
            return cache[i].v;
    int v = 1;
    for (size_t i = 0; i < texels; i++)
        if (atlas[i * 4u + 3u] != 255u) {
            v = 0;
            break;
        }
    for (unsigned i = 0; i < 4u; i++)
        if (!cache[i].p || (cache[i].p == atlas && cache[i].n == texels)) {
            cache[i].p = atlas;
            cache[i].n = texels;
            cache[i].flip = flip;
            cache[i].v = v;
            break;
        }
    return v;
}

/* ---- the per-flip full-target copy trace (P2_GPU_COPY_TRACE) -----------------------
 *
 * One 8.3 MB full-target copy is the whole step between 58.4 and 37.3 flips/s (measured (bo)), and which
 * of them are needed is a question about the guest's own stream, not about the code's intent. This keeps
 * the copies of one flip, folded by (source, target, path), and prints them as a few lines when the flip
 * moves on: the surfaces, the bytes, the count and the last draw that issued each one. */
struct p2_copy_row {
    uint32_t src, dst;
    const char *path;
    unsigned count;
    unsigned long long bytes;
    unsigned long last_draw;
    int blend;
    int alpha;
    int opaque;
    /* The drawn rectangle, so a folded row says whether its copies are the same draw re-issued or
     * different regions that share a pair of surfaces (added 2026-12-12 (ji)). */
    int qx0, qy0, qx1, qy1;
};
static struct p2_copy_row g_copy_rows[8];
static unsigned g_copy_nrows;
static unsigned long g_copy_flip_mark;
static unsigned long long g_copy_flip_bytes;
static unsigned g_copy_flip_count;
static unsigned g_copy_printed;
/* Why a present copy could not be aliased: counted per reason so the next pass reads the answer instead of
 * re-deriving it. Printed by the copy trace when the run ends (see `p2_gnm_copy_reason_report`). */
static unsigned long g_alias_hit, g_alias_blend_not_opaque, g_alias_size_mismatch, g_alias_fill;

/* The surface a presented buffer's bytes came from when the copy into it was skipped: the flip then reads
 * that surface. Cleared by any other write into the buffer. */
static const void *g_present_alias[8];
static uint32_t g_present_alias_w[8], g_present_alias_h[8];

static int present_alias_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("P2_GPU_PRESENT_ALIAS");
        on = !(v && v[0] == '0');
    }
    return on;
}

/* `P2_SURFACE_DUMP=<cb>[,<cb>...]` (2026-12-12 (hc)): the bytes of a guest surface as this runtime
 * resolved them, written beside the presented flip. It answers which surface holds a layer instead of
 * inferring it: the presented buffer is a copy of one of these, and a layer missing from the presented
 * frame is either missing here too (never composed) or lost in the copy. */
const void *p2_gnm_surface(uint32_t cb, uint64_t bytes)
{
    /* `xf_resolve_gcn()` clamps to the resolved extent and discards the clamped length, so a caller
     * that then reads `bytes` would read past it. Ask for the extent and refuse the surface when it is
     * shorter than the caller needs (audit (hc): libvideoout reads width*height*4 for the dump). */
    uint64_t have = bytes;
    const char *how = NULL;
    const uint8_t *p = xf_resolve_gcn_sized(cb, &have, &how);
    if (!p || have < bytes)
        return NULL;
    return (const void *)p;
}

const void *p2_gnm_present_alias(unsigned buffer, uint32_t *w, uint32_t *h)
{
    /* (jj) The flip is about to read a surface: settle any fused blend into one first. */
    blend_group_flush();
    if (buffer >= 8u || !g_present_alias[buffer])
        return NULL;
    if (w)
        *w = g_present_alias_w[buffer];
    if (h)
        *h = g_present_alias_h[buffer];
    return g_present_alias[buffer];
}

/* The presenter wrote the flip buffer from the translated Vulkan target: the composition's
 * alias record no longer describes its bytes, so the flip reads the buffer itself. */
void p2_gnm_present_alias_clear(unsigned buffer)
{
    if (buffer < 8u)
        g_present_alias[buffer] = NULL;
}

/* Records the exact-copy alias for `buffer` (used by the composition below and by the
 * presenter-copy ctest to check that a presenter write clears it). */
void p2_gnm_present_alias_set(unsigned buffer, const void *surface, uint32_t w, uint32_t h)
{
    if (buffer < 8u) {
        g_present_alias[buffer] = surface;
        g_present_alias_w[buffer] = w;
        g_present_alias_h[buffer] = h;
    }
}

static void compose_copy_trace_flush(unsigned long flips)
{
    if (g_copy_flip_count && g_copy_printed < 40u) {
        g_copy_printed++;
        fprintf(stderr, "[copy] flip %lu: %u full-target copy(ies), %llu KB, %lu already equal\n",
                flips, g_copy_flip_count, g_copy_flip_bytes / 1024ull, g_copy_noops);
        for (unsigned i = 0; i < g_copy_nrows; i++)
            fprintf(stderr,
                    "[copy]   %08x -> %08x %-8s %ux %llu KB (last draw %lu, blend %d, tint alpha %d, "
                    "source fully opaque %d, rect %d,%d-%d,%d)\n",
                    g_copy_rows[i].src, g_copy_rows[i].dst, g_copy_rows[i].path, g_copy_rows[i].count,
                    g_copy_rows[i].bytes / 1024ull, g_copy_rows[i].last_draw, g_copy_rows[i].blend,
                    g_copy_rows[i].alpha, g_copy_rows[i].opaque, g_copy_rows[i].qx0, g_copy_rows[i].qy0,
                    g_copy_rows[i].qx1, g_copy_rows[i].qy1);
        if (g_copy_printed % 10u == 0u)
            fprintf(stderr,
                    "[copy] present copies so far: %lu aliased (the flip reads the source), %lu a fill, %lu blended "
                    "over a transparent source, %lu a different size\n",
                    g_alias_hit, g_alias_fill, g_alias_blend_not_opaque, g_alias_size_mismatch);
    }
    g_copy_nrows = 0;
    g_copy_flip_bytes = 0;
    g_copy_flip_count = 0;
}

/* Only a copy that costs real time is printed: that is the question the trace answers. */
static void compose_copy_slow(const char *path, size_t bytes, double ms, unsigned long draw)
{
    if (!getenv("P2_GPU_COPY_TRACE") || ms < 2.0)
        return;
    static unsigned told;
    if (told++ > 12u)
        return;
    fprintf(stderr, "[copy] slow: %s draw #%lu, %zu byte(s) in %.1f ms (%.0f MB/s)\n", path, draw,
            bytes, ms, (double)bytes / (ms * 1000.0));
}

static void compose_copy_note(const char *path, uint32_t src, uint32_t dst, size_t bytes,
                              unsigned long draw, int blend, int alpha, int opaque,
                              int qx0, int qy0, int qx1, int qy1)
{
    if (!getenv("P2_GPU_COPY_TRACE"))
        return;
    const unsigned long flips = p2_vo_flips();
    if (flips != g_copy_flip_mark) {
        compose_copy_trace_flush(g_copy_flip_mark);
        g_copy_flip_mark = flips;
    }
    g_copy_flip_bytes += (unsigned long long)bytes;
    g_copy_flip_count++;
    for (unsigned i = 0; i < g_copy_nrows; i++) {
        if (g_copy_rows[i].src == src && g_copy_rows[i].dst == dst && g_copy_rows[i].path == path &&
            g_copy_rows[i].blend == blend && g_copy_rows[i].alpha == alpha &&
            g_copy_rows[i].qx0 == qx0 && g_copy_rows[i].qy0 == qy0 && g_copy_rows[i].qx1 == qx1 &&
            g_copy_rows[i].qy1 == qy1) {
            g_copy_rows[i].count++;
            g_copy_rows[i].bytes += (unsigned long long)bytes;
            g_copy_rows[i].last_draw = draw;
            return;
        }
    }
    if (g_copy_nrows < 8u) {
        g_copy_rows[g_copy_nrows].src = src;
        g_copy_rows[g_copy_nrows].dst = dst;
        g_copy_rows[g_copy_nrows].path = path;
        g_copy_rows[g_copy_nrows].count = 1u;
        g_copy_rows[g_copy_nrows].bytes = (unsigned long long)bytes;
        g_copy_rows[g_copy_nrows].last_draw = draw;
        g_copy_rows[g_copy_nrows].blend = blend;
        g_copy_rows[g_copy_nrows].alpha = alpha;
        g_copy_rows[g_copy_nrows].qx0 = qx0;
        g_copy_rows[g_copy_nrows].qy0 = qy0;
        g_copy_rows[g_copy_nrows].qx1 = qx1;
        g_copy_rows[g_copy_nrows].qy1 = qy1;
        g_copy_rows[g_copy_nrows].opaque = opaque;
        g_copy_nrows++;
    }
}

/* The cost of a composition draw is the number of bytes it writes, not its number: one full-target
 * 8.3 MB copy costs as much as hundreds of small sprites. Measured (bo) with a count of 2 per flip:
 * 58.4 flips/s and no art at flip 520; with 4 per flip: the art and 37.9 flips/s. The step from 2 to 4
 * is one more 8.3 MB copy per flip, so the allowance is charged in bytes and small draws stay free. */
static unsigned long compose_budget_bytes(void)
{
    static unsigned long budget = 0ul;
    if (!budget) {
        const char *v = getenv("P2_GPU_COMPOSE_BUDGET_MB");
        const unsigned long mb = (v && v[0]) ? strtoul(v, NULL, 0) : 8ul;
        budget = (mb ? mb : 8ul) * 1024ul * 1024ul;
    }
    return budget;
}

static int compose_budget_ok(void)
{
    static unsigned long flip_mark, spent, last_pixels, last_alias;
    const unsigned long flips = p2_vo_flips();
    if (flips != flip_mark) {
        flip_mark = flips;
        spent = 0ul;
        last_pixels = g_compose_pixels;
        last_alias = g_copy_noop_bytes;
        g_compose_ms_in_sec = 0.0;
        g_compose_sec_start = xform_now_ms();
        return 1;
    }
    /* What the draws since the previous check wrote, charged at 4 bytes per pixel. A copy the flip reads
     * instead of receiving is charged as if it had written (see the alias in `quad_exec_one()`), so the
     * allowance selects the same draws as before and the saving shows up as frame time. */
    spent += 4ul * (g_compose_pixels - last_pixels);
    last_pixels = g_compose_pixels;
    (void)last_alias;
    return spent < compose_budget_bytes();
}

/* True when the bound pixel program contains an `IMAGE_SAMPLE`, i.e. when this draw samples a
 * texture at all. The T# lives in user data (SH 0x10) and outlives the program that wrote it, so the
 * descriptor alone cannot answer it: 42 full-target draws per flip carry the 2048x2048 font page's
 * T# while their own program decodes `sample 0 srsrc 0 ssamp 0 dmask 0`, and painting that descriptor
 * over the target put the whole glyph sheet on the page (measured 2026-12-12 (ha): `[page] draw
 * #21113: first 0 window 550 have_uv 1 covers 1 kind 2`, `band pixel program: sample 0`, T# `01e71380
 * 02500000 01ffc7ff 94d00fac`). The art draws that must keep painting decode `sample 1 srsrc 1` with
 * the 4096x4096 page, so the program's own instruction list separates them without naming a draw, a
 * texture or a draw index. */
static int p2_draw_samples_image(void)
{
    static const uint8_t *cached_code;
    static int cached_sample = -1;
    const uint8_t *code = xform_program(0x08u, NULL);
    if (!code)
        return 1; /* no pixel stage to read: the descriptor is all the guest gave */
    if (code != cached_code) {
        struct xf_psinfo ps;
        xf_ps_decode(code, 0x400u, &ps);
        cached_code = code;
        cached_sample = ps.sample;
    }
    return cached_sample != 0;
}

/* `P2_GPU_UI_TRACE`: the window of user data the bound pixel program's `IMAGE_SAMPLE` names, beside
 * the fixed slot the composition reads (`compose_source()` reads SH 0x10, i.e. srsrc 1). A program
 * that names another window is sampling a different descriptor than the one this port decodes into
 * the draw's source image, so the picture is built from a texture the guest never named for that draw
 * (2026-12-12 (ha); the whole-target page draw of (ie) is the one this pass reads). Non-acting. */
static void ps_window_trace(const char *tag, unsigned long draw_no)
{
    const uint8_t *code = xform_program(0x08u, NULL);
    if (!code)
        return;
    struct xf_psinfo ps;
    xf_ps_decode(code, 0x400u, &ps);
    const unsigned w = 0x0cu + ps.srsrc * 4u;
    const uint32_t base = (uint32_t)g_xf.sh[w];
    unsigned nz = 0;
    const uint8_t *p = base ? xf_resolve(((uint64_t)base << 8) | xf_map_tag(), 0x1000u) : NULL;
    for (unsigned i = 0; p && i < 64u; i++)
        nz += p[i] != 0u;
    fprintf(stderr,
            "[page]   %s pixel program #%lu: sample %d srsrc %u ssamp %u dmask %x; T# at the "
            "srsrc window %08x %08x %08x %08x (base %s, %u of 64 byte(s) non-zero), at SH 0x10 "
            "%08x %08x %08x %08x\n",
            tag, draw_no, ps.sample, ps.srsrc, ps.ssamp, ps.dmask, g_xf.sh[w], g_xf.sh[w + 1u],
            g_xf.sh[w + 2u], g_xf.sh[w + 3u], p ? "resolves" : "no record", nz, g_xf.sh[0x10u],
            g_xf.sh[0x11u], g_xf.sh[0x12u], g_xf.sh[0x13u]);
}

/* The T# the draw's pixel stage samples, read from the four user-data words the guest writes
 * at SH 0x10 and decoded by the one reader the sampler and the inventory share (xf_image_decode),
 * so the blit cannot disagree with what the run reports. */
static int compose_source(struct xf_image *im)
{
    *im = xf_image_decode(&g_xf.sh[0x10]);
    if (!im->base_field || im->width < 16u || im->height < 16u)
        return 0;
    /* The descriptor alone is not the question: whether the *program* samples it is, and that is
     * asked where a texture is painted (2026-12-12 (ha)/(hb)). A surface (dfmt 10) is copied by the
     * 1:1 rect path and needs no sampler, so this reader stays the one T# decode. */
    return 1;
}

/* ---- the sampling blit: an atlas draw becomes writes into its own target -----
 *
 * The surfaces the present copy samples are filled by draws that sample a 4096x4096 BC3
 * texture (data_format 37) through a sub-rect of its UV space, which an identity full-surface
 * copy cannot express. This blit executes those draws: the source is the draw's own T# (address,
 * dims, data format and tiling index, decoded by xf_image_decode), the rect is read from the
 * UV attribute the draw's own vertex data carries, and the destination is the CB_COLOR0_BASE
 * surface the draw names. Every pixel comes from the guest's own texture bytes; nothing is
 * synthesised and no reference frame is read.
 *
 * The cost is the reason for the cache: decoding 16.8 M BC3 texels per draw would not fit any
 * frame budget, so each atlas is decoded once into an RGBA surface and every later draw is a
 * row copy of its rect (1:1 when the rect is the target's size, nearest-sample otherwise).
 */
#define P2_ATLAS_MAX 4
struct p2_atlas_slot {
    uint64_t addr;
    unsigned w, h;
    /* The descriptor the texture was registered with: the row decoder needs nothing else, so the
     * decode can continue on a frame where no draw samples this texture (measured (bk): the guest
     * stops submitting the sampled draws after 16 frames, and a decode driven only by those draws
     * stopped at row 199 of 1024). */
    struct xf_image im;
    const uint8_t *src; /* the guest's own bytes for this texture, resolved once at registration */
    uint8_t *rgba;
    int empty; /* decoded to nothing: the guest had not uploaded this texture yet */
    /* 0 while the surface is being decoded, 1 when it is whole. Published with a release store by
     * the decoder and read with an acquire load, because the decoder may be a worker thread. */
    int done;
    int threaded; /* a worker thread owns this decode; compose_atlas_advance() must leave it alone */
    /* A draw that comes before the decode is whole waits on this pair instead of spinning, so on a
     * two-core host the waiting thread gives its core back (measured (bm): a 200 us poll cost 35 %
     * of the frame rate; the condition variable does not). */
    pthread_mutex_t mtx;
    pthread_cond_t cv;
    int cv_ready;
    unsigned dfmt, tile;
    unsigned rows_total; /* block rows for BC3, pixel rows for a colour surface */
    unsigned next_row;
    unsigned non_black; /* 1-in-64 samples that came out non-black */
    unsigned slices;    /* how many frame slices the decode has taken */
    double ms;          /* total decode cost, summed over its slices */
};
static struct p2_atlas_slot g_atlas[P2_ATLAS_MAX];
static unsigned g_atlas_used;
static unsigned g_atlas_decodes;
static double g_atlas_ms;
static unsigned g_atlas_slices;
/* The one-frame gate a decode is spread across (2026-12-09 (bk)): at most one slice per frame, so a
 * 137.9 ms decode of a 4096x4096 atlas is never charged to one presented frame. The gate is global
 * rather than per atlas, so two atlases cannot each spend a slice in the same frame. */
static unsigned long g_atlas_slice_flips;
static double g_atlas_slice_ms;
static int g_atlas_slice_started;

/* ---- the rule that spreads an atlas decode over frames ----
 *
 * A slice runs at most once per frame: when the guest has flipped since the previous slice, or, when
 * the guest is not flipping (a loading stall), when 16.7 ms of wall clock have passed. Each slice
 * stops when its own budget is spent, so a slice cannot become the stall it exists to prevent.
 * Exported and covered by tests/test_compose_slice.c: a decode is a frame-path decision, so the rule
 * is checked without a 16 MiB texture. */
int p2_compose_slice_allowed(unsigned long flips, unsigned long last_flips, double now_ms,
                             double last_ms);
int p2_compose_slice_allowed(unsigned long flips, unsigned long last_flips, double now_ms,
                             double last_ms)
{
    if (flips != last_flips)
        return 1;
    return now_ms - last_ms >= 16.7;
}

int p2_compose_slice_more(double spent_ms, double budget_ms);
int p2_compose_slice_more(double spent_ms, double budget_ms)
{
    return spent_ms < budget_ms;
}

/* How much of one frame the decode may take. `P2_GPU_ATLAS_SLICE_MS` sets it; a large value
 * restores the single-shot decode of (bj) for a comparison, and the default is small enough that a
 * slice cannot be mistaken for a stall. */
static double compose_atlas_slice_budget_ms(void)
{
    static double budget = -1.0;
    if (budget < 0.0) {
        const char *v = getenv("P2_GPU_ATLAS_SLICE_MS");
        budget = (v && v[0]) ? strtod(v, NULL) : 2.0;
        if (budget < 0.0)
            budget = 0.0;
    }
    return budget;
}

static int compose_atlas_find(const struct xf_image *im)
{
    for (unsigned k = 0; k < g_atlas_used; k++)
        if (g_atlas[k].addr == im->addr && g_atlas[k].w == im->width &&
            g_atlas[k].h == im->height)
            return (int)k;
    return -1;
}

/* Decodes rows [first, last) of the atlas with one tiling index into `rgba` and returns how many
 * sampled texels of those rows came out non-black; `tally` accumulates the count across the slices
 * of one decode. A "row" is a block row for BC3 and a pixel row for a colour surface, so a slice
 * can stop between any two rows and the walk still covers the surface exactly once.
 *
 * The tiling index in the guest's T# is honoured: a variant that decodes to nothing is evidence the
 * index means something this address decode does not cover, but the count cannot tell a decoded
 * image from noise (measured (nf)), so no count chooses a layout. */
static unsigned compose_atlas_decode_rows(const struct xf_image *im, const uint8_t *surf,
                                         unsigned tile, uint8_t *rgba, unsigned first,
                                         unsigned last, unsigned *tally)
{
    if (!surf)
        return 0;
    unsigned non_black = 0;
    /* The resolved range is the surface, and a tiling walk must not leave it: an offset past the end
     * reads whatever allocation follows and turns untouched memory into "colour" (measured (nb): the
     * 2048x2048 BC3 atlas at 0x1e7138000 is 0 of 4,194,304 byte(s) non-zero at the moment of the draw
     * that samples it, while a walk without this bound reported 33-43 non-black texels). Counted and
     * reported so a walk that leaves the surface is visible rather than flattering. */
    const uint64_t span = xf_texel_bytes(im->dfmt, im->width, im->height);
    uint64_t outside = 0;
    if (im->dfmt == 37u) {
        const unsigned bw = (im->width + 3u) / 4u, bh = (im->height + 3u) / 4u;
        for (unsigned by = first; by < last && by < bh; by++) {
            for (unsigned bx = 0; bx < bw; bx++) {
                const size_t boff = xf_surface_offset_bc(tile, bw, bx, by);
                if ((uint64_t)boff + 16ull > span) {
                    outside++;
                    continue;
                }
                const uint8_t *blk = surf + boff;
                uint8_t texels[16][4];
                xf_bc3_decode_block(blk, texels);
                for (unsigned py = 0; py < 4u; py++) {
                    const unsigned y = by * 4u + py;
                    if (y >= im->height)
                        break;
                    for (unsigned px = 0; px < 4u; px++) {
                        const unsigned x = bx * 4u + px;
                        if (x >= im->width)
                            break;
                        uint8_t *p = rgba + ((size_t)y * im->width + x) * 4u;
                        memcpy(p, texels[py * 4u + px], 4u);
                        if ((y & 7u) == 0u && (x & 7u) == 0u && (p[0] | p[1] | p[2]))
                            non_black++;
                    }
                }
            }
        }
    } else {
        for (unsigned y = first; y < last && y < im->height; y++)
            for (unsigned x = 0; x < im->width; x++) {
                uint8_t *p = rgba + ((size_t)y * im->width + x) * 4u;
                {
                    const size_t poff = xf_surface_offset_e(tile, im->width, 4u, x, y);
                    if ((uint64_t)poff + 4ull <= span)
                        memcpy(p, surf + poff, 4u);
                    else
                        outside++;
                }
                if ((y & 7u) == 0u && (x & 7u) == 0u && (p[0] | p[1] | p[2]))
                    non_black++;
            }
    }
    if (tally)
        *tally += non_black;
    if (outside) {
        static unsigned told_outside;
        if (told_outside++ < 4u)
            fprintf(stderr,
                    "[compose] atlas 0x%llx: tiling %u walk left the %llu-byte surface at %llu "
                    "texel(s) and those were skipped (measured (nb): such a walk reported 33-43 "
                    "non-black texels on a surface whose bytes are all zero)\n",
                    (unsigned long long)im->addr, tile, (unsigned long long)span,
                    (unsigned long long)outside);
    }
    return non_black;
}

/* Publishes a whole atlas: `done` with a release store, then the line, the checksum and the
 * counters. Shared by the worker thread and by the frame-sliced fallback, so both paths report the
 * same numbers. */
static void compose_atlas_finish(struct p2_atlas_slot *a, double ms, const char *how)
{
    a->ms += ms;
    a->empty = a->non_black == 0u;
    g_atlas_decodes++;
    g_atlas_ms += ms;
    fprintf(stderr,
            "[compose] atlas 0x%llx %ux%u data_format %u: tiling %u decodes to %u non-black "
            "sample(s) on the 1-in-64 texels checked\n",
            (unsigned long long)a->addr, a->w, a->h, a->dfmt, a->tile, a->non_black);
    if (getenv("P2_GPU_ATLAS_SUM")) {
        /* FNV-1a over the decoded RGBA surface: the one number that says a decode change kept
         * every byte, on a frame whose pixels are otherwise all black. */
        uint64_t h = 1469598103934665603ull;
        const size_t n = (size_t)a->w * (size_t)a->h * 4u;
        for (size_t k = 0; k < n; k++) {
            h ^= a->rgba[k];
            h *= 1099511628211ull;
        }
        fprintf(stderr, "[compose] atlas 0x%llx: %zu byte(s) decode to checksum 0x%016llx\n",
                (unsigned long long)a->addr, n, (unsigned long long)h);
    }
    fprintf(stderr,
            "[compose] decoded the guest's %ux%u texture at 0x%llx once (data_format %u, tiling "
            "%u, %u non-black sample(s)): %u texel(s) in %.1f ms %s\n",
            a->w, a->h, (unsigned long long)a->addr, a->dfmt, a->tile, a->non_black, a->w * a->h,
            a->ms, how);
    __atomic_store_n(&a->done, 1, __ATOMIC_RELEASE);
    /* Wake a draw that came before the decode was whole (compose_atlas_wait). */
    if (a->cv_ready) {
        pthread_mutex_lock(&a->mtx);
        a->done = 1;
        pthread_cond_broadcast(&a->cv);
        pthread_mutex_unlock(&a->mtx);
    }
}

/* The whole surface in one pass, for the worker thread: no frame gate and no slice budget, because
 * this thread is not a frame. */
static void compose_atlas_decode_all(unsigned idx)
{
    struct p2_atlas_slot *a = &g_atlas[idx];
    const double t0 = xform_now_ms();
    char how[96];
    while (a->next_row < a->rows_total) {
        unsigned n = a->rows_total / 64u + 1u;
        if (n > a->rows_total - a->next_row)
            n = a->rows_total - a->next_row;
        compose_atlas_decode_rows(&a->im, a->src, a->tile, a->rgba, a->next_row,
                                  a->next_row + n, &a->non_black);
        a->next_row += n;
    }
    snprintf(how, sizeof(how), "on a worker thread (host thread %lu), off the presenting path",
             (unsigned long)pthread_self());
    compose_atlas_finish(a, xform_now_ms() - t0, how);
}

static void *compose_atlas_worker(void *arg)
{
    compose_atlas_decode_all((unsigned)(uintptr_t)arg);
    return NULL;
}

/* `P2_GPU_ATLAS_THREAD=0` selects the frame-sliced fallback, and so does a host that refuses the
 * thread: the decode never runs unsliced on the presenting thread. */
static int compose_atlas_threaded(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("P2_GPU_ATLAS_THREAD");
        on = !(v && v[0] && v[0] == '0');
    }
    return on;
}

/* Decodes one frame's slice of an atlas, or completes it. Returns 1 when the surface is whole. */
static int compose_atlas_slice(unsigned idx)
{
    struct p2_atlas_slot *a = &g_atlas[idx];
    const struct xf_image *im = &a->im;
    if (__atomic_load_n(&a->done, __ATOMIC_ACQUIRE))
        return 1;
    const double gate_now = xform_now_ms();
    if (g_atlas_slice_started &&
        !p2_compose_slice_allowed(p2_vo_flips(), g_atlas_slice_flips, gate_now, g_atlas_slice_ms))
        return 0;
    g_atlas_slice_started = 1;
    g_atlas_slice_flips = p2_vo_flips();
    g_atlas_slice_ms = gate_now;
    const double budget = compose_atlas_slice_budget_ms();
    unsigned rows = 0;
    do {
        compose_atlas_decode_rows(im, a->src, a->tile, a->rgba, a->next_row, a->next_row + 1u,
                                  &a->non_black);
        a->next_row++;
        rows++;
    } while (a->next_row < a->rows_total &&
             p2_compose_slice_more(xform_now_ms() - gate_now, budget));
    const double ms = xform_now_ms() - gate_now;
    a->slices++;
    g_atlas_slices++;
    g_atlas_slice_ms = xform_now_ms();
    g_compose_ms_in_sec += ms;
    if (a->next_row < a->rows_total) {
        /* Bounded: one line per slice until the atlas is whole. A draw that samples a half-decoded
         * texture is refused rather than drawn with the decoded rows only, so no frame shows a
         * picture the guest never submitted. */
        fprintf(stderr,
                "[compose] atlas 0x%llx %ux%u: decoding over frames, row %u of %u (%u row(s) in "
                "slice %u, %.2f ms this frame, %.1f ms so far)\n",
                (unsigned long long)a->addr, a->w, a->h, a->next_row, a->rows_total, rows,
                a->slices, ms, a->ms);
        a->ms += ms;
        return 0;
    }
    {
        char how[160];
        a->ms += ms;
        snprintf(how, sizeof(how),
                 "over %u frame slice(s), longest %.2f ms, so the presenting frame never paid it",
                 a->slices, a->ms / (double)(a->slices ? a->slices : 1u));
        compose_atlas_finish(a, 0.0, how);
    }
    return 1;
}

/* Waits until the atlas in `idx` is whole, then reports 1. A draw that samples a texture whose
 * decode is still in flight used to be refused, which made the presented pixels a function of the
 * worker thread's progress at that instant (measured (bm): the same flip came out as the guest's own
 * art in one run and a white wedge over black in another, and with the decode put back on the drawing
 * thread every sampled draw was refused and the frame was black). Waiting makes the pixels a function
 * of the guest's own draw stream: the same draw produces the same texel whether the decode finished
 * early or late. The wait is bounded; a decode that never finishes still refuses the draw. */
static int compose_atlas_wait(unsigned idx)
{
    struct p2_atlas_slot *a = &g_atlas[idx];
    const double t0 = xform_now_ms();
    if (a->threaded && a->cv_ready) {
        pthread_mutex_lock(&a->mtx);
        while (!a->done)
            pthread_cond_wait(&a->cv, &a->mtx);
        pthread_mutex_unlock(&a->mtx);
        return 1;
    }
    while (!__atomic_load_n(&a->done, __ATOMIC_ACQUIRE)) {
        if (!a->threaded) {
            /* The frame-sliced decode is the port's own; finish its remaining rows here, without the
             * per-frame slice gate, because this draw needs the whole surface now. */
            while (a->next_row < a->rows_total) {
                unsigned n = a->rows_total / 64u + 1u;
                if (n > a->rows_total - a->next_row)
                    n = a->rows_total - a->next_row;
                compose_atlas_decode_rows(&a->im, a->src, a->tile, a->rgba, a->next_row,
                                          a->next_row + n, &a->non_black);
                a->next_row += n;
            }
            compose_atlas_finish(a, xform_now_ms() - t0,
                                "on the drawing thread, when the first draw that samples it arrived");
            return 1;
        }
        if (xform_now_ms() - t0 > 5000.0) {
            fprintf(stderr,
                    "[compose] atlas 0x%llx %ux%u: the decode did not finish within 5000 ms (%u of "
                    "%u row(s)); the draw that samples it is refused\n",
                    (unsigned long long)a->addr, a->w, a->h, a->next_row, a->rows_total);
            return 0;
        }
        usleep(200);
    }
    /* A wait that costs more than a frame is a stall the guest pays for; report it so a slow run can
     * be attributed to the decode instead of guessed at. */
    if (xform_now_ms() - t0 >= 10.0)
        fprintf(stderr, "[compose] atlas 0x%llx %ux%u: the draw waited %.1f ms for the decode\n",
                (unsigned long long)a->addr, a->w, a->h, xform_now_ms() - t0);
    return 1;
}

/* Registers the atlas and decodes its first slice. Returns the slot index when the surface is
 * whole, -2 when it cannot be completed for this draw, and -1 when it cannot be decoded at all. */
static int compose_atlas_prepare(const struct xf_image *im)
{
    const int found = compose_atlas_find(im);
    if (found >= 0) {
        if (__atomic_load_n(&g_atlas[found].done, __ATOMIC_ACQUIRE))
            return found;
        return compose_atlas_wait((unsigned)found) ? found : -2;
    }
    if (g_atlas_used >= P2_ATLAS_MAX || (im->dfmt != 37u && im->dfmt != 10u))
        return -1;
    const size_t bytes = (size_t)im->width * (size_t)im->height * 4u;
    uint8_t *rgba = (uint8_t *)calloc(1, bytes);
    if (!rgba)
        return -1;
    {
        static int dumped;
        if (!dumped) {
            dumped = 1;
            for (unsigned i = 0; i < 16u; i++) {
                uint32_t g32 = 0;
                uint64_t host = 0, len = 0;
                int kind = 0;
                if (p2_direct_region_snapshot(i, &g32, &host, &len, &kind))
                    fprintf(stderr,
                            "[compose] direct region %u: gpu word 0x%08x, host 0x%llx, 0x%llx "
                            "byte(s), kind %d\n",
                            i, g32, (unsigned long long)host, (unsigned long long)len, kind);
            }
            const uint8_t *as_byte = xf_resolve(im->addr, 16u);
            const uint8_t *as_tagged =
                xf_resolve((im->base_field << 8) | xf_map_tag(), 16u);
            fprintf(stderr,
                    "[compose] atlas 0x%llx: byte address %s, tagged %s, unit form resolves to "
                    "%p\n",
                    (unsigned long long)im->addr, as_byte ? "resolves" : "no",
                    as_tagged ? "resolves" : "no",
                    (const void *)xf_resolve_gcn((uint32_t)im->base_field, 16u));
            {
                uint64_t hosts[4] = {0}, sizes[4] = {0}, sites[4] = {0};
                uint32_t words[4] = {0};
                int freed[4] = {0};
                const int n = p2_heap_candidates_gpu(im->base_field, 16u, hosts, sizes, words,
                                                     sites, freed, 4);
                fprintf(stderr, "[compose] atlas word 0x%08x: %d heap candidate(s)\n",
                        (uint32_t)im->base_field, n);
                for (int k = 0; k < n; k++)
                    fprintf(stderr,
                            "[compose]   candidate %d: host 0x%llx, 0x%llx byte(s), word 0x%08x, "
                            "site 0x%llx, %s\n",
                            k, (unsigned long long)hosts[k], (unsigned long long)sizes[k], words[k],
                            (unsigned long long)sites[k], freed[k] ? "freed" : "live");
            }
        }
        const uint8_t *raw = xf_resolve_gcn(
            (uint32_t)im->base_field, xf_texel_bytes(im->dfmt, im->width, im->height));
        unsigned nz = 0;
        if (raw)
            for (unsigned k = 0; k < 4096u; k++)
                if (raw[k])
                    nz++;
        fprintf(stderr,
                "[compose] atlas raw bytes: %s at %p, %u of the first 4096 byte(s) non-zero, "
                "first 16 = %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x "
                "%02x %02x\n",
                raw ? "resolves" : "NOT guest memory", (const void *)raw, nz, raw ? raw[0] : 0,
                raw ? raw[1] : 0, raw ? raw[2] : 0, raw ? raw[3] : 0, raw ? raw[4] : 0,
                raw ? raw[5] : 0, raw ? raw[6] : 0, raw ? raw[7] : 0, raw ? raw[8] : 0,
                raw ? raw[9] : 0, raw ? raw[10] : 0, raw ? raw[11] : 0, raw ? raw[12] : 0,
                raw ? raw[13] : 0, raw ? raw[14] : 0, raw ? raw[15] : 0);
    }
    /* One tiling, and it is the guest's own: the descriptor's TILING_INDEX for an uploaded texture,
     * and linear for a 10-format colour surface because every write this port makes into one is
     * linear. Choosing between candidate tilings by counting non-black texels picked the linear walk
     * over the guest's Thin1DThin for the UI atlas (176,445 against 173,784 samples) and the picture
     * arrived as diagonal bands (measured (nf)): a count cannot tell a decoded image from noise, so no
     * count decides the layout. */
    {
        struct p2_atlas_slot *a = &g_atlas[g_atlas_used];
        memset(a, 0, sizeof(*a));
        a->addr = im->addr;
        a->w = im->width;
        a->h = im->height;
        a->im = *im;
        a->rgba = rgba;
        a->dfmt = im->dfmt;
        a->tile = im->dfmt == 37u ? im->tile : 0u;
        a->rows_total = im->dfmt == 37u ? (im->height + 3u) / 4u : im->height;
        /* Resolved once, on this thread: the decoder then only reads that range of guest memory, so
         * a worker needs no runtime lookup of its own. */
        a->src = xf_resolve_gcn((uint32_t)im->base_field,
                                xf_texel_bytes(im->dfmt, im->width, im->height));
        /* The address decode is the one assumption behind "the guest never uploaded": print the raw
         * descriptor, the GPU word used to resolve it, the host pointer it produced and which region
         * that pointer belongs to, so the reading can be checked against P2_GPU_MEMSCAN's pools. */
        if (g_atlas_decodes < 8u) {
            char where[256];
            where[0] = 0;
            if (a->src)
                p2_direct_describe_host((uintptr_t)a->src,
                                        xf_texel_bytes(im->dfmt, im->width, im->height), where,
                                        sizeof(where));
            fprintf(stderr,
                    "[atlas] T# %08x %08x %08x %08x -> base_field 0x%llx addr 0x%llx "
                    "gpu32 0x%08x host %p (%s)\n",
                    im->raw[0], im->raw[1], im->raw[2], im->raw[3],
                    (unsigned long long)im->base_field, (unsigned long long)im->addr,
                    (unsigned)(uint32_t)im->base_field, (const void *)a->src,
                    where[0] ? where : "unresolved");
        }
        g_atlas_used++;
    }
    {
        const unsigned idx = g_atlas_used - 1u;
        if (compose_atlas_threaded()) {
            pthread_t th;
            if (pthread_mutex_init(&g_atlas[idx].mtx, NULL) == 0 &&
                pthread_cond_init(&g_atlas[idx].cv, NULL) == 0)
                g_atlas[idx].cv_ready = 1;
            g_atlas[idx].threaded = 1; /* set before the thread runs, so the frame path leaves it */
            if (pthread_create(&th, NULL, compose_atlas_worker, (void *)(uintptr_t)idx) == 0) {
                pthread_detach(th);
                fprintf(stderr,
                        "[compose] atlas 0x%llx %ux%u: decoding %u row(s) on a worker thread, off "
                        "the presenting path; the draw that needs it waits for it to be whole\n",
                        (unsigned long long)im->addr, im->width, im->height,
                        g_atlas[idx].rows_total);
                /* The draw that arrives with the surface's first use is the one that puts the
                 * surface's own content into the frame, so it must not be dropped. Refusing it left
                 * the frame without that content and put it back only on a later frame, which the
                 * guest may never submit again (measured 2026-12-10 (cv): 7 `the draw is refused this
                 * frame` lines in a 45 s run, each one a draw whose content reached no flip). The
                 * worker is already decoding the whole surface, so waiting here is the same decode,
                 * paid once, and the draw is then drawn from a whole surface. */
                if (compose_atlas_wait(idx))
                    return (int)idx;
                return -2;
            }
            g_atlas[idx].threaded = 0;
            fprintf(stderr,
                    "[compose] atlas 0x%llx: the worker thread did not start, so the decode is "
                    "spread over frames instead\n",
                    (unsigned long long)im->addr);
        }
        return compose_atlas_slice(idx) ? (int)idx : (compose_atlas_wait(idx) ? (int)idx : -2);
    }
}

/* Advances the frame's one slice of whichever atlas is still being decoded. Called on every draw,
 * not on the draws that sample the texture: the guest stops submitting those draws after sixteen
 * frames (measured (bk)), so a decode driven by them alone stopped at row 199 of 1024 and the
 * atlas never became whole. */
/* The done flag, read through a helper: -O3 with -funroll-loops makes GCC report a
 * stringop-overflow on the in-loop atomic load into a variable-length loop bound (a false
 * positive; the slot array is fixed and k < g_atlas_used). */
static int __attribute__((noinline)) compose_atlas_is_done(unsigned k)
{
    return __atomic_load_n(&g_atlas[k].done, __ATOMIC_ACQUIRE);
}

static void compose_atlas_advance(void)
{
    const double t0 = xform_now_ms();
    int did = 0;
    for (unsigned k = 0; k < g_atlas_used; k++) {
        if (compose_atlas_is_done(k))
            continue;
        if (g_atlas[k].threaded)
            continue; /* a worker owns it: the presenting thread must not touch its rows */
        compose_atlas_slice(k);
        did = 1;
        break; /* the frame's slice: the gate inside compose_atlas_slice() refuses a second one */
    }
    if (did)
        t_retire_atlas_ms += xform_now_ms() - t0;
}

/* The UV rect the draw's own vertex data carries: the first attribute whose two leading channels
 * are in [0,1] on every vertex and differ between them. Position blocks are rejected by the range
 * and a constant vertex colour by the spread, so no slot number is assumed. */
static int compose_uv_rect_from(unsigned first, unsigned nverts, float *u0, float *v0, float *u1,
                                float *v1)
{
    const uint8_t *tab = g_xf_attr_tab;
    if (!tab || nverts < 3u)
        return -1;
    const unsigned n = nverts > 32u ? 32u : nverts;
    for (unsigned slot = 0; slot < 4u; slot++) {
        float lo[2] = {1.0e30f, 1.0e30f}, hi[2] = {-1.0e30f, -1.0e30f};
        int ok = 1;
        for (unsigned v = 0; v < n && ok; v++) {
            float f[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            if (!xf_fetch(tab, slot, first + v, f)) {
                ok = 0;
                break;
            }
            for (unsigned c = 0; c < 2u; c++) {
                if (!(f[c] >= -0.01f && f[c] <= 1.01f)) {
                    ok = 0;
                    break;
                }
                if (f[c] < lo[c])
                    lo[c] = f[c];
                if (f[c] > hi[c])
                    hi[c] = f[c];
            }
        }
        if (!ok || (hi[0] - lo[0]) + (hi[1] - lo[1]) < 1.0e-6f)
            continue;
        *u0 = lo[0];
        *v0 = lo[1];
        *u1 = hi[0];
        *v1 = hi[1];
        return (int)slot;
    }
    return -1;
}

/* The same rect over the batch's first records. `compose_blit()` keeps that reading, so a draw whose
 * own window does not resolve still has the old path to fall back to. */
static int compose_uv_rect(unsigned nverts, float *u0, float *v0, float *u1, float *v1)
{
    return compose_uv_rect_from(0u, nverts, u0, v0, u1, v1);
}

/* The first vertex the current draw fetches, and the window its attributes really resolve at;
 * defined beside `quad_exec()` (2026-12-11 (df)). */
static unsigned quad_first_vertex(void);
static unsigned quad_draw_first(unsigned nverts);


/* The rule that decides whether a cached empty atlas is worth decoding again: the guest uploads
 * textures by writing GPU memory, so an atlas that was empty when first decoded can fill in later,
 * but a 4096x4096 decode costs ~1.7 s, so it is retried only when the memory now holds bytes and at
 * most once every three seconds. Kept as a function of its inputs so the rule is testable without a
 * 16 MiB texture (tests/test_compose_cache.c). */
int p2_compose_should_retry_empty_atlas(int has_bytes, double now_ms, double last_ms)
{
    return has_bytes != 0 && now_ms - last_ms >= 3000.0;
}

/* `P2_GPU_UV_DUMP=1`: every attribute slot's own values for the first vertices of the first four
 * draws that reach the composition, and the rect each slot spans. The rect rule in
 * `compose_uv_rect_from()` takes the first slot whose two leading channels stay in [0,1] and
 * differ, so a slot that holds a varying vertex colour reads exactly like a UV: this prints the
 * candidates side by side instead of leaving which one won to be inferred. */
static void compose_dump_uv_ex(unsigned long draw_no, unsigned nverts, int slot, float u0, float v0,
                               float u1, float v1, int force)
{
    static int on = -1;
    static unsigned shown;
    static long want = -2;
    if (on < 0)
        on = getenv("P2_GPU_UV_DUMP") != NULL;
    if (want == -2) {
        const char *v = getenv("P2_GPU_UV_DRAW");
        want = (v && v[0]) ? strtol(v, NULL, 10) : 0;
    }
    /* `P2_GPU_UV_DRAW=<n>`: the same slot dump for one named draw, however late it is, because the
     * first four composed draws are the opening copies and say nothing about the page draws. */
    const int named = (want > 0 && draw_no == (unsigned long)want) || force;
    if (!on || (shown >= 4u && !named))
        return;
    if (!named)
        shown++;
    const unsigned first = quad_draw_first(nverts);
    const unsigned n = nverts > 4u ? 4u : nverts;
    fprintf(stderr, "[uv] draw #%lu %u vert(s) at %u: rect slot %d u %g..%g v %g..%g\n", draw_no,
            nverts, first, slot, u0, u1, v0, v1);
    for (unsigned s = 0; s < 4u; s++) {
        float lo[2] = {1.0e30f, 1.0e30f}, hi[2] = {-1.0e30f, -1.0e30f};
        int got = 0;
        for (unsigned v = 0; v < n; v++) {
            float f[4];
            if (!xf_fetch(g_xf_attr_tab, s, first + v, f))
                continue;
            got++;
            fprintf(stderr, "[uv]   slot %u v%u: %g %g %g %g\n", s, v, f[0], f[1], f[2], f[3]);
            for (unsigned c = 0; c < 2u; c++) {
                if (f[c] < lo[c])
                    lo[c] = f[c];
                if (f[c] > hi[c])
                    hi[c] = f[c];
            }
        }
        if (got)
            fprintf(stderr, "[uv]   slot %u spans %g..%g %g..%g over %d vert(s)%s\n", s, lo[0], hi[0],
                    lo[1], hi[1], got, (int)s == slot ? " (chosen)" : "");
    }
}

static unsigned sane_nverts(unsigned nverts);

/* Executes one atlas draw into its render target. Returns 1 when it wrote. */
static int compose_blit(unsigned long draw_no, uint8_t *dst, unsigned dw, unsigned dh,
                        unsigned dpitch, const struct xf_image *im, unsigned nverts)
{
    static unsigned told;
    static unsigned told_slice;
    float u0 = 0.0f, v0 = 0.0f, u1 = 0.0f, v1 = 0.0f;
    /* The UV rect is read from a count the port can believe: a garbage count made this scan 32
     * records of a four-record window and return a rect that scaled a crop over the target. */
    const unsigned nvs = sane_nverts(nverts);
    const int slot = compose_uv_rect_from(quad_draw_first(nvs), nvs, &u0, &v0, &u1, &v1);
    /* The first draw whose source is larger than the target - the atlas page - is dumped however
     * late it lands: the first four composed draws are the opening copies and say nothing about it. */
    {
        static int page_shown;
        static unsigned told;
        const int force = !page_shown && im->width > dw;
        if (force)
            page_shown = 1;
        if (getenv("P2_GPU_UV_DUMP") && (force || told++ < 6u))
            fprintf(stderr,
                    "[uv] draw #%lu: cb 0x%08x %ux%u (CB_SIZE %08x CB_INFO %08x), source 0x%08x"
                    " %ux%u dfmt %u, nverts %u%s\n",
                    draw_no, g_xf.ctx[0x318], dw, dh, g_xf.ctx[0x319], g_xf.ctx[0x31a],
                    (unsigned)(uint32_t)im->base_field, im->width, im->height, im->dfmt, nverts,
                    force ? " (source larger)" : "");
        compose_dump_uv_ex(draw_no, nverts, slot, u0, v0, u1, v1, force);
    }
    /* `P2_GPU_UV_SEQ=1` (2026-12-12 (ie)): the first 40 draws whose source is larger than the
     * target - the atlas page - with the record window the decode read and the rect it produced.
     * This is the sequence that decides what lands on the composite, so a second copy of a layer
     * is read from the guest's own submissions rather than inferred from the frame. */
    if (slot >= 0 && im->width > dw) {
        static int on = -1;
        static unsigned shown;
        if (on < 0)
            on = getenv("P2_GPU_UV_SEQ") != NULL;
        if (on && shown < 40u) {
            shown++;
            fprintf(stderr,
                    "[uvseq] #%lu cb 0x%08x src 0x%08x %ux%u nverts %u window %u slot %d rect "
                    "%.4f,%.4f-%.4f,%.4f crop %d,%d %dx%d\n",
                    draw_no, (uint32_t)g_xf.ctx[0x318], (unsigned)(uint32_t)im->base_field, im->width,
                    im->height, nverts, quad_draw_first(sane_nverts(nverts)), slot, (double)u0,
                    (double)v0, (double)u1, (double)v1, (int)floorf(u0 * (float)im->width + 0.5f),
                    (int)floorf(v0 * (float)im->height + 0.5f),
                    (int)floorf((u1 - u0) * (float)im->width + 0.5f),
                    (int)floorf((v1 - v0) * (float)im->height + 0.5f));
            /* The bytes themselves, at the descriptor the decode read: the attribute layout is a
             * guess until the records are read off the mapped buffer. */
            if (shown <= 2u) {
                for (unsigned aa = 0; aa < 2u; aa++) {
                    xf_vsharp sv;
                    if (!xf_vsharp_at(g_xf_attr_tab, aa, &sv))
                        continue;
                    for (unsigned vv = 0; vv < 2u; vv++) {
                        const unsigned vi = quad_draw_first(sane_nverts(nverts)) + vv;
                        const uint8_t *rr = xf_fetch_record(&sv, vi);
                        fprintf(stderr,
                                "[uvseq] #%lu a%u base 0x%llx stride %u dfmt %u nfmt %u sel %u%u%u%u"
                                " v%u:",
                                draw_no, aa, (unsigned long long)sv.base, sv.stride, sv.dfmt,
                                sv.nfmt, sv.sel[0], sv.sel[1], sv.sel[2], sv.sel[3], vi);
                        for (unsigned dd = 0; rr && dd < 8u; dd++) {
                            uint32_t w;
                            memcpy(&w, rr + dd * 4u, 4u);
                            fprintf(stderr, " %08x", w);
                        }
                        fprintf(stderr, "\n");
                    }
                }
            }
        }
    }
    if (slot < 0) {
        if (told++ < 6u)
            fprintf(stderr,
                    "[compose] draw #%lu: source 0x%llx %ux%u data_format %u: the draw's "
                    "attributes (table 0x%llx) carry no UV rect, left to the instrumented "
                    "stages\n",
                    draw_no, (unsigned long long)im->addr, im->width, im->height, im->dfmt,
                    (unsigned long long)g_xf_attr_tab_addr);
        return 0;
    }
    {
        /* An atlas that decoded to nothing is remembered as such: re-decoding it for every draw of
         * the frame would cost the presenting path for no pixels (measured: 1.7 s per decode, three
         * tilings, on a 4096x4096 source). But the guest uploads textures by writing GPU memory, so
         * an atlas that was empty when first decoded can fill in later — and caching the empty result
         * forever is exactly how a late upload never shows on screen. The first 16 KiB are sampled
         * (microseconds) and the decode is retried only when bytes are actually there, at most once
         * every three seconds, so a load that has not happened yet costs nothing. */
        const int cached = compose_atlas_find(im);
        if (cached >= 0 && g_atlas[cached].empty) {
            /* The uploaded atlases are sparse: the 2048x2048 BC3 surface decodes to 33-43 non-black
             * texels, so its first 16 KiB are all zero and this probe called it empty forever
             * (measured (mz): `atlas raw bytes: resolves at 0x600001e71380, 0 of the first 4096
             * byte(s) non-zero` on an atlas the tiling probe decodes to colour). Sweep 1 KiB every
             * 64 KiB across the whole surface, at most once a second, so noticing an upload costs
             * a fraction of a millisecond rather than the frame. */
            static double last_probe;
            const double probe_now = xform_now_ms();
            if (probe_now - last_probe < 1000.0) {
                g_compose_refused++;
                return 0;
            }
            last_probe = probe_now;
            const uint64_t total = xf_texel_bytes(im->dfmt, im->width, im->height);
            const uint8_t *raw = xf_resolve_gcn((uint32_t)im->base_field, total);
            int has_bytes = 0;
            if (raw) {
                for (uint64_t off = 0; off + 1024ull <= total && !has_bytes; off += 0x10000ull)
                    for (unsigned k = 0; k < 1024u; k++)
                        if (raw[off + k]) {
                            has_bytes = 1;
                            break;
                        }
            }
            static double last_evict;
            static unsigned evictions;
            const double now_ms = xform_now_ms();
            if (!p2_compose_should_retry_empty_atlas(has_bytes, now_ms, last_evict)) {
                g_compose_refused++;
                return 0;
            }
            last_evict = now_ms;
            fprintf(stderr,
                    "[compose] atlas 0x%llx now holds bytes: evicting the empty decode (#%u) and "
                    "retrying\n",
                    (unsigned long long)im->addr, ++evictions);
            g_atlas_used--;
            if ((unsigned)cached != g_atlas_used)
                g_atlas[cached] = g_atlas[g_atlas_used];
            memset(&g_atlas[g_atlas_used], 0, sizeof(g_atlas[0]));
        }
    }
    {
        /* Does the guest's texture memory ever receive bytes? The stream has no copy/DMA packet
         * and no draw names the atlas as a target, so this probe answers the only remaining
         * question: whether the upload lands in the memory this resolver reaches at all. */
        static unsigned long probes, nonempty;
        static double last;
        const double now = xform_now_ms();
        if (now - last >= 60000.0) {
            last = now;
            const uint8_t *raw = xf_resolve_gcn(
                (uint32_t)im->base_field, xf_texel_bytes(im->dfmt, im->width, im->height));
            unsigned nz = 0;
            if (raw)
                for (unsigned k = 0; k < 16384u; k++)
                    if (raw[k])
                        nz++;
            probes++;
            if (nz)
                nonempty++;
            fprintf(stderr,
                    "[compose] texture probe %lu: 0x%llx first 16 KiB -> %u non-zero byte(s) "
                    "(%lu of %lu probe(s) with bytes)\n",
                    probes, (unsigned long long)im->addr, nz, nonempty, probes);
        }
    }
    if (getenv("P2_GPU_UI_TRACE") && im->dfmt == 37u) {
        static unsigned told_blit;
        if (told_blit++ < 6u)
            fprintf(stderr, "[ui] compose_blit draw #%lu samples atlas T# %08x %08x %08x %08x\n",
                    draw_no, im->raw[0], im->raw[1], im->raw[2], im->raw[3]);
    }
    const int idx = compose_atlas_prepare(im);
    if (idx < 0) {
        if (idx == -2) {
            if (told_slice++ < 6u)
                fprintf(stderr,
                        "[compose] draw #%lu: source 0x%llx %ux%u is still being decoded over "
                        "frames; the draw is refused this frame\n",
                        draw_no, (unsigned long long)im->addr, im->width, im->height);
            return 0;
        }
        if (told++ < 6u)
            fprintf(stderr,
                    "[compose] draw #%lu: cannot decode source 0x%llx %ux%u data_format %u "
                    "(tile %u)\n",
                    draw_no, (unsigned long long)im->addr, im->width, im->height, im->dfmt,
                    im->tile);
        return 0;
    }
    const unsigned aw = g_atlas[idx].w, ah = g_atlas[idx].h;
    const uint8_t *atlas = g_atlas[idx].rgba;
    int sx0 = (int)floorf(u0 * (float)aw + 0.5f), sy0 = (int)floorf(v0 * (float)ah + 0.5f);
    int sx1 = (int)floorf(u1 * (float)aw + 0.5f), sy1 = (int)floorf(v1 * (float)ah + 0.5f);
    if (sx0 < 0)
        sx0 = 0;
    if (sy0 < 0)
        sy0 = 0;
    if (sx1 > (int)aw)
        sx1 = (int)aw;
    if (sy1 > (int)ah)
        sy1 = (int)ah;
    const int rw = sx1 - sx0, rh = sy1 - sy0;
    if (rw < 2 || rh < 2 || (unsigned)sx0 >= aw || (unsigned)sy0 >= ah)
        return 0;
    const double t0 = xform_now_ms();
    if ((unsigned)rw == dw && (unsigned)rh == dh && (unsigned)(sx0 + rw) <= aw) {
        /* 1:1: the rect is the target's size, so a row copy is the whole draw. */
        for (unsigned y = 0; y < dh; y++)
            memcpy(dst + (size_t)y * dpitch, atlas + ((size_t)(sy0 + (int)y) * aw + sx0) * 4u,
                   (size_t)dw * 4u);
    } else {
        /* The horizontal mapping is a function of x alone: `sx0 + (x * rw) / dw`, a 64-bit division per
         * pixel - 2,073,600 of them for one 1920x1080 draw, which measured 182.6 ms in a single blit
         * (measured (br); it is the largest single item in the frame path). The same divisions are
         * computed once per draw into a table and reused for every row, so the bytes are identical.
         * Target rows that map to one source row are copies of the row above when the pitch is tight. */
        static int *xmap;
        static unsigned xmap_cap;
        if (xmap_cap < dw) {
            int *grown = realloc(xmap, (size_t)dw * sizeof(int));
            if (grown) {
                xmap = grown;
                xmap_cap = dw;
            } else {
                xmap_cap = 0;
            }
        }
        if (!xmap)
            return 0; /* no memory for the table: the draw is refused rather than mis-sampled */
        for (unsigned x = 0; x < dw; x++) {
            const long sx = (long)sx0 + ((long)x * (long)rw) / (long)dw;
            xmap[x] = (int)(sx < (long)aw ? sx : (long)aw - 1);
        }
        long last_sy = -1;
        for (unsigned y = 0; y < dh; y++) {
            const long sy = (long)sy0 + ((long)y * (long)rh) / (long)dh;
            uint8_t *out = dst + (size_t)y * dpitch;
            if (y > 0 && sy == last_sy && dpitch == dw * 4u) {
                memcpy(out, out - dpitch, (size_t)dw * 4u);
                continue;
            }
            last_sy = sy;
            const uint8_t *line = atlas + (size_t)(sy < (long)ah ? sy : (long)ah - 1) * aw * 4u;
            for (unsigned x = 0; x < dw; x++)
                memcpy(out + (size_t)x * 4u, line + (size_t)xmap[x] * 4u, 4u);
        }
    }
    g_compose_ms_in_sec += xform_now_ms() - t0;
    g_compose_calls++;
    g_compose_pixels += (unsigned long)dw * (unsigned long)dh;
    static unsigned told_ok;
    if (told_ok++ < 6u) {
        unsigned non_black = 0;
        for (unsigned y = 0; y < dh; y += 32u) {
            const uint8_t *row = dst + (size_t)y * dpitch;
            for (unsigned x = 0; x < dw; x++)
                if (row[(size_t)x * 4u] | row[(size_t)x * 4u + 1u] | row[(size_t)x * 4u + 2u])
                    non_black++;
        }
        fprintf(stderr,
                "[compose] draw #%lu: sampled the guest's %ux%u texture at 0x%llx (uv attr %d, "
                "rect %d,%d %dx%d) into a %ux%u target: %u non-black sample(s) on the 1-in-32 "
                "rows checked\n",
                draw_no, aw, ah, (unsigned long long)im->addr, slot, sx0, sy0, rw, rh, dw, dh,
                non_black);
    }
    return 1;
}

/* ---- the per-quad textured draw -------------------------------------------
 *
 * A frame of this engine is built from quads: the surface the present copy samples is filled by
 * 38 draws that each name a full-size source surface (so the "is the source as big as the target"
 * test in `compose_try` is true for all of them) but draw only their own small rectangle through
 * their own UV rectangle and their own vertex colour. Treating those as identity copies is what
 * kept the picture at the fill layer (measured (mq)): 38 whole-surface memcpys that carry nothing
 * because their quad covers a fraction of the target and their UVs are a sub-rect of the source.
 *
 * Everything here comes from the guest's stream and names no constant of its own:
 *   - the quad rectangle is the draw's own vertex positions through the guest's own constant
 *     matrix (`mat`, the 16 dwords at the V# the engine writes for the draw) and the viewport the
 *     guest programmed (`PA_CL_VPORT_*`),
 *   - the UV rectangle is the draw's own UV attribute (`compose_uv_rect`),
 *   - the tint is the draw's own per-vertex colour attribute (slot 2, the slot the raster stage
 *     already reads),
 *   - the blend is the guest's own `CB_BLEND0_CONTROL` enable bit: source-over when it is set,
 *     a straight write when it is not.
 * The texels are the guest's uploaded bytes, decoded by the same atlas cache the sampling blit
 * uses. Nothing is synthesised and no transform or colour is assumed. */
/* One draw's quad carries six vertices when the guest declares a triangle list (measured (cz): 383
draws of `verts 6 prim 4`), so the fan-from-vertex-0 that only ever needed four is not enough.
 * The title background's cloud fans name 9, 12 and 15 records in one window (measured 2026-12-12
 * (ja): flip 400's `[rect]` trace, `nverts 9`/`12`/`15` with the list's first record repeated at
 * every triple, and one 18-record list at flip 393). The six-record cap kept only the first two
 * triangles of each fan and dropped the rest, which is the straight-edged wedge over the sky; 32
 * holds the measured maximum with room for a longer list before a window is capped.
 */
#define P2_QUAD_MAX 32
/* `P2_GPU_COVER_MAP=<cb>` (2026-12-12 (hc)): which pixels of one guest surface any executed draw's own
 * triangles cover. It separates the two readings of a black region: a region no geometry covers at all
 * (the guest never asked for it) and a region geometry covers but leaves at the clear colour (the draw
 * ran and wrote nothing there). The map is filled from the same prepared quad the pixel loop uses, so
 * it answers for the geometry the port actually executes, not for what the guest submitted. */
static uint32_t *g_cov;
static uint32_t g_cov_draw; /* the draw whose triangles are being recorded */
static unsigned g_cov_w, g_cov_h, g_cov_pitch;
static uint8_t *g_cov_dst;
static unsigned long g_cov_flip;
/* The frame the map is analysed against, copied at the flip (2026-12-12 (ie)): reading the live
 * surface from the next draw's call read a surface the new flip had already written, so `[cover]`
 * alternated between "every pixel covered, 0 black" and "nothing covered" from one flip to the next.
 * A probe that answers for one flip must hold that flip's bytes. */
static uint8_t *g_cov_snap;
static unsigned g_cov_snap_w, g_cov_snap_h;

/* Off unless asked for, so the draw executor pays one load and nothing else (2026-12-12 (ie)). */
static int cov_active(void)
{
    static int on = -1;
    if (on < 0)
        on = getenv("P2_GPU_COVER_MAP") != NULL || getenv("P2_GPU_COVER_RECT") != NULL;
    return on;
}

/* Analyses the finished flip's map against the surface's own black pixels, then clears it. */
static void cov_report(void)
{
    if (!g_cov || !g_cov_snap)
        return;
    const uint8_t *g_cov_bytes = g_cov_snap; /* the flip's own frame, not the surface as it is now */
    (void)g_cov_bytes;
    unsigned long black = 0, covered = 0, uncovered = 0;
    int ux0 = 1 << 30, uy0 = 1 << 30, ux1 = -1, uy1 = -1;
    int cx0 = 1 << 30, cy0 = 1 << 30, cx1 = -1, cy1 = -1;
    struct { uint32_t draw; unsigned long n; } top[5];
    memset(top, 0, sizeof(top));
    for (unsigned y = 0; y < g_cov_h; y++) {
        const uint8_t *row = g_cov_snap + (size_t)y * g_cov_pitch;
        for (unsigned x = 0; x < g_cov_w; x++) {
            const uint8_t *p = row + (size_t)x * 4u;
            if (p[0] | p[1] | p[2])
                continue;
            black++;
            if (g_cov[(size_t)y * g_cov_w + (size_t)x]) {
                covered++;
                const uint32_t who = g_cov[(size_t)y * g_cov_w + (size_t)x];
                unsigned k = 0;
                for (; k < 5u; k++)
                    if (top[k].draw == who) {
                        top[k].n++;
                        break;
                    }
                if (k == 5u) {
                    unsigned worst = 0;
                    for (unsigned j = 1; j < 5u; j++)
                        if (top[j].n < top[worst].n)
                            worst = j;
                    if (top[worst].n == 0ul || who) {
                        top[worst].draw = who;
                        top[worst].n = 1ul;
                    }
                }
                if ((int)x < cx0) cx0 = (int)x;
                if ((int)y < cy0) cy0 = (int)y;
                if ((int)x > cx1) cx1 = (int)x;
                if ((int)y > cy1) cy1 = (int)y;
            } else {
                uncovered++;
                if ((int)x < ux0) ux0 = (int)x;
                if ((int)y < uy0) uy0 = (int)y;
                if ((int)x > ux1) ux1 = (int)x;
                if ((int)y > uy1) uy1 = (int)y;
            }
        }
    }
    fprintf(stderr,
            "[cover] flip %lu: %lu black pixel(s): %lu covered by an executed draw's own triangles "
            "(bbox %d,%d-%d,%d), %lu with no geometry over them (bbox %d,%d-%d,%d)\n",
            g_cov_flip, black, covered, cx0, cy0, cx1, cy1, uncovered, ux0, uy0, ux1, uy1);
    /* `P2_GPU_COVER_RECT=x0,y0,x1,y1`: the last draw whose triangles cover each pixel of that
     * rectangle, top eight, whatever the surface holds there. It names the layers of a region (the
     * ghost logo, the rays over the logo) instead of leaving them to be inferred from the image. */
    {
        static int rr[4] = {-1, 0, 0, 0};
        static int rr_read;
        if (!rr_read) {
            const char *e = getenv("P2_GPU_COVER_RECT");
            if (e && e[0])
                (void)sscanf(e, "%d,%d,%d,%d", &rr[0], &rr[1], &rr[2], &rr[3]);
            rr_read = 1;
        }
        if (rr[0] >= 0 && rr[2] > rr[0] && rr[3] > rr[1]) {
            struct { uint32_t draw; unsigned long n; } rt[8];
            memset(rt, 0, sizeof(rt));
            for (int y = rr[1] < 0 ? 0 : rr[1]; y < rr[3] && y < (int)g_cov_h; y++)
                for (int x = rr[0] < 0 ? 0 : rr[0]; x < rr[2] && x < (int)g_cov_w; x++) {
                    const uint32_t who = g_cov[(size_t)y * g_cov_w + (size_t)x];
                    unsigned k = 0;
                    for (; k < 8u; k++)
                        if (rt[k].draw == who) {
                            rt[k].n++;
                            break;
                        }
                    if (k == 8u) {
                        unsigned worst = 0;
                        for (unsigned j = 1; j < 8u; j++)
                            if (rt[j].n < rt[worst].n)
                                worst = j;
                        rt[worst].draw = who;
                        rt[worst].n = 1ul;
                    }
                }
            fprintf(stderr, "[cover] rect %d,%d-%d,%d last covering draws:", rr[0], rr[1], rr[2], rr[3]);
            for (unsigned k = 0; k < 8u; k++)
                if (rt[k].n)
                    fprintf(stderr, " #%u x%lu", (unsigned)rt[k].draw, rt[k].n);
            fprintf(stderr, "\n");
        }
    }
    if (covered) {
        fprintf(stderr, "[cover] last covering draw over those pixels:");
        for (unsigned k = 0; k < 5u; k++)
            if (top[k].n)
                fprintf(stderr, " #%u x%lu", (unsigned)top[k].draw, top[k].n);
        fprintf(stderr, "\n");
    }
    memset(g_cov, 0, (size_t)g_cov_w * (size_t)g_cov_h * sizeof(*g_cov));
}

static void cov_tick(void)
{
    if (!g_cov)
        return;
    const unsigned long f = p2_vo_flips();
    if (!g_cov_flip) {
        g_cov_flip = f;
        return;
    }
    if (f != g_cov_flip)
        g_cov_flip = f; /* the flip path reports against that flip's own bytes */
}

/* Called from the present path once per flip: copies the surface the map was built for, as that flip
 * left it, then analyses the finished map against the copy and clears the map. Reading the live surface
 * from the next draw instead answered for a surface the new flip had already written (measured (ie): the
 * 1,555,200/0 alternation). Nothing here runs per draw. */
void p2_gnm_cover_present(unsigned long flip)
{
    if (!g_cov || !g_cov_dst)
        return;
    if (g_cov_snap_w != g_cov_w || g_cov_snap_h != g_cov_h) {
        free(g_cov_snap);
        g_cov_snap = (uint8_t *)malloc((size_t)g_cov_w * (size_t)g_cov_h * 4u);
        g_cov_snap_w = g_cov_w;
        g_cov_snap_h = g_cov_h;
        if (!g_cov_snap)
            return;
    }
    for (unsigned y = 0; y < g_cov_h; y++)
        memcpy(g_cov_snap + (size_t)y * (size_t)g_cov_pitch, g_cov_dst + (size_t)y * g_cov_pitch,
               (size_t)g_cov_w * 4u);
    g_cov_flip = flip;
    cov_report();
    memset(g_cov, 0, (size_t)g_cov_w * (size_t)g_cov_h * sizeof(*g_cov));
}

/* CB_BLEND0_CONTROL: the enable bit is bit 30, not bit 0. shadPS4's Liverpool layout is
 * `BlendFactor color_src_factor : 5; BlendFunc color_func : 3; BlendFactor color_dst_factor : 5;
 * u32 : 3; BlendFactor alpha_src_factor : 5; BlendFunc alpha_func : 3; BlendFactor alpha_dst_factor : 5;
 * u32 separate_alpha_blend : 1; u32 enable : 1; u32 disable_rop3 : 1;`
 * (third_party/refs/shadPS4/src/video_core/amdgpu/regs_color.h:44, and `liverpool_to_vk.cpp:189`
 * consumes the same layout), so bit 0 is the low bit of `color_src_factor`. Read as bit 0, a draw that
 * asks for SrcAlpha/OneMinusSrcAlpha - the UI's own `0x40000504`: enable, src SrcAlpha, dst
 * OneMinusSrcAlpha - was drawn opaque, so its partly transparent texels replaced the frame instead of
 * blending into it (measured 2026-12-12 (hc)). */
/* The rule itself, kept as a function of its input so ctest pins it without a GPU
 * (`tests/test_compose_quad.c`, `test_blend_enable`). */
int p2_blend_enabled_word(uint32_t blend_control)
{
    return (int)((blend_control >> 30) & 1u);
}

static int xf_blend_enable(void)
{
    return p2_blend_enabled_word(g_xf.ctx[0x1E0]);
}

struct p2_quad {
    int ok;
    unsigned n;
    float x[P2_QUAD_MAX], y[P2_QUAD_MAX];
    float u[P2_QUAD_MAX], v[P2_QUAD_MAX];
    float c[P2_QUAD_MAX][4];
    float raw[P2_QUAD_MAX][4]; /* the vertex the guest fetched, before the transform */
    float x0, y0, x1, y1; /* pixel bbox, clamped to the target by the caller */
};

/* Rasterises the draw's own triangles into the map. Two triangles (0,1,2) and (0,2,3) for a quad, one
 * for a triangle, with the bbox as the scan range. Same corner order the pixel loop walks. */
static void cov_add(const struct p2_quad *q, unsigned dw, unsigned dh)
{
    if (!g_cov || q->n < 3u)
        return;
    const unsigned ntri = q->n >= 4u ? 2u : 1u;
    for (unsigned t = 0; t < ntri; t++) {
        const unsigned i0 = 0u, i1 = t ? 2u : 1u, i2 = t ? 3u : 2u;
        const float ax = q->x[i0], ay = q->y[i0], bx = q->x[i1], by = q->y[i1], cx = q->x[i2],
                    cy = q->y[i2];
        const float area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
        if (fabsf(area) < 1e-6f)
            continue;
        int x0 = (int)floorf(fminf(ax, fminf(bx, cx))), x1 = (int)ceilf(fmaxf(ax, fmaxf(bx, cx)));
        int y0 = (int)floorf(fminf(ay, fminf(by, cy))), y1 = (int)ceilf(fmaxf(ay, fmaxf(by, cy)));
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > (int)dw) x1 = (int)dw;
        if (y1 > (int)dh) y1 = (int)dh;
        for (int y = y0; y < y1; y++) {
            for (int x = x0; x < x1; x++) {
                const float px = (float)x + 0.5f, py = (float)y + 0.5f;
                const float w0 = ((bx - ax) * (py - ay) - (by - ay) * (px - ax)) / area;
                const float w1 = ((cx - bx) * (py - by) - (cy - by) * (px - bx)) / area;
                const float w2 = ((ax - cx) * (py - cy) - (ay - cy) * (px - cx)) / area;
                if (w0 >= -1e-5f && w1 >= -1e-5f && w2 >= -1e-5f)
                    g_cov[(size_t)y * g_cov_w + (size_t)x] = g_cov_draw;
            }
        }
    }
}


/* The guest's constant matrix for the current draw: the first 64 bytes at the base of the V#
 * written to SH 0x54. Read, never assumed; a draw whose descriptor does not resolve reports it.
 * (fa) measured that some UI draws' window holds a descriptor table instead of a 4x4 and that the
 * table's own dword 2 names the same projection, but following it was not shipped: the frame did
 * not improve (see docs/BOOTLOG.md (fa)). */
/* Whether 16 floats can be this draw's transform: finite, and with the two scales that map the
 * guest's pixel coordinates into clip space present. A pool word that reads as a denormal (the
 * stream's own command words do) fails on the scale, which is what a quad whose corners all land
 * on the viewport centre looks like from the outside. */
static int quad_matrix_plausible(const float m[16])
{
    for (unsigned k = 0; k < 16u; k++)
        if (!isfinite((double)m[k]))
            return 0;
    const float ax = fabsf(m[0]), ay = fabsf(m[5]);
    if (!(ax >= 1.0e-6f && ax <= 1.0e2f))
        return 0;
    if (!(ay >= 1.0e-6f && ay <= 1.0e2f))
        return 0;
    return 1;
}

/* How many draws took their transform from the descriptor nested in the window, and how many were
 * left with a window that reads as neither. */
static unsigned long g_mat_nested;
static unsigned long g_mat_live_implausible;

/* `P2_SURF_TRACE` provenance: how the last quad_matrix() call got its 16 floats - from the window
 * SH 0x54 binds (the guest's own write), from a descriptor nested inside that window, or from that
 * window even though it does not read as a transform (the only path that is not the guest's own
 * numbers). Carried out so a full-target quad can be traced to a register instead of guessed
 * (2026-12-11 (fj)). */
static int g_prep_mat_nested;
static int g_prep_mat_implausible;

static int quad_matrix(float mat[16])
{
    g_prep_mat_nested = 0;
    g_prep_mat_implausible = 0;
    xf_sharp c = xf_read_sharp(&g_xf.sh[0x54]);
    const uint8_t *m = c.base ? xf_resolve(c.base, 64u) : NULL;
    if (!m) {
        xf_sharp s = xf_read_sharp(&g_xf.sh[0x50]);
        m = s.base ? xf_resolve(s.base, 64u) : NULL;
    }
    if (!m)
        return 0;
    memcpy(mat, m, 64u);
    if (quad_matrix_plausible(mat))
        return 1;
    g_mat_live_implausible++;
    g_prep_mat_implausible = 1;
    /* The bound window does not read as a transform. It can hold the guest's own descriptor for
     * the buffer that does: (fa) read exactly that at draw #1686 (a table whose dword 2 named a
     * four-record buffer with the projection in it) and (fe) reads it again here, where the 64
     * bytes at the binding are the stream's command words and the fourth dword group names
     * `0x07e013b4` with 4 records of 16 bytes. Follow one level, accept it only when those bytes do
     * read as a transform, so a window with no such descriptor keeps its own bytes. */
    {
        uint32_t mw[16];
        memcpy(mw, m, 64u);
        static unsigned told;
        const int trace = getenv("P2_GPU_XFORM_DUMP") != NULL && told < 4u;
        for (unsigned i = 0; i + 2u < 16u; i++) {
            const uint32_t b0 = mw[i], b1 = mw[i + 1u], nrec = mw[i + 2u];
            const uint64_t base = (uint64_t)b0 | ((uint64_t)(b1 & 0xFFu) << 32);
            const unsigned stride = (b1 >> 16) & 0x3FFFu;
            if (!base || nrec < 4u || nrec > 65536u || stride < 16u)
                continue;
            const uint8_t *p = xf_resolve(base, 64u);
            float cand[16];
            const int ok = p && (memcpy(cand, p, 64u), quad_matrix_plausible(cand));
            if (trace)
                fprintf(stderr,
                        "[mat] draw #%lu implausible window: candidate at dword %u base %08llx"
                        " stride %u records %u -> %s\n",
                        g_xf.draws + 1u, i, (unsigned long long)base, stride, nrec,
                        !p ? "does not resolve" : (ok ? "reads as a transform" : "not a transform"));
            if (!ok)
                continue;
            if (trace)
                told++;
            memcpy(mat, cand, sizeof(cand));
            g_mat_nested++;
            g_prep_mat_nested = 1;
            return 1;
        }
    }
    return 1;
}

/* Fetches the draw's own geometry, UVs and tint, and transforms the corners into target pixels. */
/* A viewport word is usable only when it is a finite number of a size a viewport can have. Draw
 * #1943 of the front-end frame carries 0xc0016900 and 0x000001e0 in these registers, which are
 * buffer addresses, not floats (measured (mt)), so the check is needed rather than a default. */
int p2_vport_sane(float xs, float xo, float ys, float yo, unsigned tw, unsigned th);
int p2_vport_sane(float xs, float xo, float ys, float yo, unsigned tw, unsigned th)
{
    const float lim = 1.0e5f;
    if (!(xs > -lim && xs < lim) || !(xo > -lim && xo < lim) || !(ys > -lim && ys < lim) ||
        !(yo > -lim && yo < lim))
        return 0;
    /* A viewport that maps this target has a scale of the same order as the target: the guest's own
     * full-screen pass uses 960 for a 1920 wide surface. The addresses read on draw #1943 give
     * -2.02 and 0, which pass a finiteness test but cannot map a 1920 wide target. */
    const float ax = xs < 0.0f ? -xs : xs, ay = ys < 0.0f ? -ys : ys;
    if (ax < (float)tw / 16.0f || ax > (float)tw * 8.0f)
        return 0;
    if (ay < (float)th / 16.0f || ay > (float)th * 8.0f)
        return 0;
    return 1;
}

/* Prepares `n` vertices starting at `first`: a batched draw is drawn one quad of its strip at a
 * time, and each quad needs its own four corners (measured (ni)). */
/* `P2_SURF_TRACE` provenance: what the last quad_prepare_from() call did to the guest's viewport.
 * A substituted viewport makes a unit quad fill the whole target, which is indistinguishable from a
 * guest-authored full-screen quad in every number downstream, so the fact is carried out of the
 * decode instead of being inferred from the result (2026-12-11 (fi)). */
static int g_prep_vport_subst;
static unsigned g_prep_vwin;

static int quad_prepare_from(unsigned first, unsigned nverts, struct p2_quad *q, float mat[16],
                             unsigned tw, unsigned th)
{
    const uint8_t *tab = g_xf_attr_tab;
    memset(q, 0, sizeof(*q));
    g_prep_vport_subst = 0;
    g_prep_vwin = 0u;
    /* `P2_GPU_XFORM_DUMP=1`: which call filled which quad. Two quads can be prepared for one draw
     * (the executor's and another site's), and the numbers only read as a contradiction when the
     * two are told apart by their own identity. */
    {
        static int on = -1;
        if (on < 0)
            on = getenv("P2_GPU_XFORM_DUMP") != NULL;
        if (on)
            fprintf(stderr, "[xform] prepare q %p draw #%lu first %u nverts %u tw %u th %u\n",
                    (const void *)q, g_xf.draws + 1u, first, nverts, tw, th);
    }
    if (!tab || nverts < 3u || !quad_matrix(mat))
        return 0;
    q->n = nverts > P2_QUAD_MAX ? P2_QUAD_MAX : nverts;
    /* PA_CL_VPORT_XSCALE..: the guest's own SET_CONTEXT_REG census (58 registers, one write each)
     * names 0x10F..0x112 - 1920/1920 and -1080/1080 for a 1920x1080 surface. The 0x2xxx window this
     * used to read is never written by this engine, so every draw was taking the fallback below.
     * The 0x2xxx copy stays as a second source for the guests that do write it. */
    float xs = xf_ctx_float(0x10Fu), xo = xf_ctx_float(0x110u);
    float ys = xf_ctx_float(0x111u), yo = xf_ctx_float(0x112u);
    /* Which register window those four numbers came from. The zero-viewport test below has to judge
     * the same window it read: it used to test "0x10F was written" against values taken from 0x210F,
     * so a draw whose 0x10F words are a descriptor rather than floats (measured (mt): 0xc0016900, a
     * buffer address) and whose 0x2xxx copy is simply unwritten was refused as "the guest wrote a
     * zero viewport" - the draws the front-end sprites use (measured 2026-12-10 (cy): draws #50 and
     * #130+ of the batch, all with 0x10F written=1111 and 0x210F written=0000). */
    unsigned vwin = 0x10Fu;
    if (!p2_vport_sane(xs, xo, ys, yo, tw, th)) {
        xs = xf_ctx_float(0x210Fu);
        xo = xf_ctx_float(0x2110u);
        ys = xf_ctx_float(0x2111u);
        yo = xf_ctx_float(0x2112u);
        vwin = 0x210Fu;
    }
    /* A viewport the guest itself set to zero collapses every vertex onto the same point, so the
     * draw covers no pixel and writes nothing. The fallback below is for a viewport the guest never
     * wrote; it must not replace one it did write (measured (bt): the draws that sample the guest's
     * 4096x4096 atlas carry `viewport 0 0 y 0 0` and an empty scissor, and substituting a full-target
     * viewport made the port draw the whole atlas page over the composite). */
    if (xf_ctx_range_written(vwin, 4u) && xs == 0.0f && xo == 0.0f && ys == 0.0f && yo == 0.0f)
        return 0;
    if (!p2_vport_sane(xs, xo, ys, yo, tw, th)) {
        /* The mapping the guest's own full-screen passes use (draw #1's registers: 960/960 and
         * -540/540 for a 1920x1080 surface): the matrix already carries NDC, so the viewport is the
         * whole target. Derived from the guest's matrix and target, not a guessed transform. */
        xs = (float)tw * 0.5f;
        xo = xs;
        ys = -(float)th * 0.5f;
        yo = -ys;
        g_prep_vport_subst = 1;
    }
    g_prep_vwin = vwin;
    if (getenv("P2_GPU_UI_TRACE")) {
        static unsigned told;
        if (told++ < 12u)
            fprintf(stderr,
                    "[vport] draw path: cb 0x%08x xs %g xo %g ys %g yo %g target %ux%u\n",
                    (uint32_t)g_xf.ctx[0x318], (double)xs, (double)xo, (double)ys, (double)yo, tw,
                    th);
    }
    if (xs == 0.0f) {
        xs = (float)tw * 0.5f;
        g_prep_vport_subst = 1;
    }
    if (ys == 0.0f) {
        ys = -(float)th * 0.5f;
        g_prep_vport_subst = 1;
    }
    if (xo == 0.0f) {
        xo = xs;
        g_prep_vport_subst = 1;
    }
    if (yo == 0.0f) {
        yo = -ys;
        g_prep_vport_subst = 1;
    }
    q->x0 = q->y0 = 1.0e30f;
    q->x1 = q->y1 = -1.0e30f;
    for (unsigned i = 0; i < q->n; i++) {
        float p[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        if (!xf_fetch(tab, 0u, first + i, p))
            return 0;
        const float cx = mat[0] * p[0] + mat[4] * p[1] + mat[8] * p[2] + mat[12] * p[3];
        const float cy = mat[1] * p[0] + mat[5] * p[1] + mat[9] * p[2] + mat[13] * p[3];
        memcpy(q->raw[i], p, sizeof(q->raw[i]));
        q->x[i] = cx * xs + xo;
        q->y[i] = cy * ys + yo;
        /* `P2_GPU_XFORM_DUMP=1`: the arithmetic that puts a vertex where it lands, printed where it
         * happens - the matrix element, the clip-space value, the viewport scale/offset and the
         * result - because the same numbers read back later are read from a window the guest may
         * have rewritten (measured (fc): the constants pools are reused between draws). */
        {
            static int on = -1;
            static unsigned shown;
            if (on < 0)
                on = getenv("P2_GPU_XFORM_DUMP") != NULL;
            static long want = -2;
            if (want == -2) {
                const char *v = getenv("P2_GPU_XFORM_DRAW");
                want = (v && v[0]) ? strtol(v, NULL, 10) : 0;
            }
            /* `P2_GPU_XFORM_DRAW=<n>`: the same arithmetic for one named draw, however late it is in
             * the stream - the first-draws bound above covers the opening copies only. */
            const int named = want > 0 && g_xf.draws + 1u == (unsigned long)want;
            if (on && (shown < 12u || named)) {
                if (i == 0u) {
                    uint32_t mw[16];
                    memcpy(mw, mat, sizeof(mw));
                    fprintf(stderr, "[xform] draw #%lu: V# %08x %08x %08x %08x, vport xs %g xo %g ys"
                                    " %g yo %g, %lu implausible live / %lu from the nested"
                                    " descriptor, 16 dwords",
                            g_xf.draws + 1u, g_xf.sh[0x54], g_xf.sh[0x55], g_xf.sh[0x56],
                            g_xf.sh[0x57], (double)xs, (double)xo, (double)ys, (double)yo,
                            g_mat_live_implausible, g_mat_nested);
                    for (unsigned k = 0; k < 16u; k++)
                        fprintf(stderr, " %08x", mw[k]);
                    fprintf(stderr, "\n");
                }
                fprintf(stderr, "[xform]   v%u raw %g %g %g %g -> clip %g %g -> px %g %g\n", i,
                        (double)p[0], (double)p[1], (double)p[2], (double)p[3], (double)cx,
                        (double)cy, (double)q->x[i], (double)q->y[i]);
                if (!named)
                    shown++;
            }
        }
        if (q->x[i] < q->x0)
            q->x0 = q->x[i];
        if (q->x[i] > q->x1)
            q->x1 = q->x[i];
        if (q->y[i] < q->y0)
            q->y0 = q->y[i];
        if (q->y[i] > q->y1)
            q->y1 = q->y[i];
    }
    q->ok = 1;
    {
        static int on = -1;
        if (on < 0)
            on = getenv("P2_GPU_XFORM_DUMP") != NULL;
        if (on)
            fprintf(stderr, "[xform] prepared q %p draw #%lu n %u bbox (%g,%g)-(%g,%g) first %u nverts %u\n",
                    (const void *)q, g_xf.draws + 1u, q->n, (double)q->x0, (double)q->y0,
                    (double)q->x1, (double)q->y1, first, nverts);
    }
    return 1;
}

/* The draw's own window, never the buffer head. This wrapper used to pass `0u`, so every caller but
 * the paint path decoded record 0 - this engine's shared scaffold, positions
 * `(0,0)/(1920,0)/(0,1080)/(1920,1080)` with UV `0..1` - and described a quad the draw does not own.
 * Measured 2026-12-12 (io): every `[place]` line in a 60,000-draw run reported vertex colour
 * `(0,0,0,0)` and the same full-target box while the paint, which uses `quad_prepare_from(first, ...)`,
 * used the draw's own records; three passes read that column as a defect in the guest's data. One
 * owner for "which record is this draw's" - `quad_draw_first()` - so a trace cannot disagree with the
 * pixels again. */
static unsigned quad_draw_first(unsigned nverts);

static int quad_prepare(unsigned nverts, struct p2_quad *q, float mat[16], unsigned tw, unsigned th)
{
    return quad_prepare_from(quad_draw_first(nverts), nverts, q, mat, tw, th);
}

/* Reads `n` vertices from `first` as UVs and tint. UVs are a required input: a draw without them is
 * not a textured quad and the caller keeps its own path. */
static int quad_attributes_from(struct p2_quad *q, unsigned first, unsigned n, int slot)
{
    const uint8_t *tab = g_xf_attr_tab;
    if (slot < 0)
        return 0;
    for (unsigned i = 0; i < n; i++) {
        float t[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        if (!xf_fetch(tab, (unsigned)slot, first + i, t))
            return 0;
        q->u[i] = t[0];
        q->v[i] = t[1];
        float c[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        if (xf_fetch(tab, 2u, first + i, c)) {
            for (unsigned k = 0; k < 4u; k++)
                q->c[i][k] = c[k];
        } else {
            for (unsigned k = 0; k < 4u; k++)
                q->c[i][k] = 1.0f;
        }
    }
    return 1;
}


/* `P2_GPU_UI_TRACE` helper: the raw bytes and the decoded values of every bound attribute for the
 * first records of one vertex window. Added 2026-12-12 (ha) to answer whether the all-zero UVs of a
 * window are unwritten memory or a decode that reads the wrong bytes: the descriptor prints beside
 * the bytes, so offset, stride, format and normalisation are read rather than assumed. */
static void page_dump_window(unsigned long draw_no, const char *where, unsigned first)
{
    if (!g_xf_attr_tab)
        return;
    for (unsigned s = 0; s < 4u; s++) {
        xf_vsharp v;
        if (!xf_vsharp_at(g_xf_attr_tab, s, &v)) {
            fprintf(stderr, "[page]   %s slot %u: empty\n", where, s);
            continue;
        }
        unsigned bits[4];
        const unsigned nch = xf_dfmt_channels(v.dfmt, bits);
        fprintf(stderr,
                "[page]   %s slot %u: base 0x%llx stride %u nrec %u dfmt %u nfmt %u ch %u sel %u %u "
                "%u %u\n",
                where, s, (unsigned long long)v.base, v.stride, v.nrec, v.dfmt, v.nfmt, nch,
                v.sel[0], v.sel[1], v.sel[2], v.sel[3]);
        unsigned nbytes = 0;
        for (unsigned c = 0; c < nch && c < 4u; c++)
            nbytes += bits[c] / 8u;
        for (unsigned k = 0; k < 6u; k++) {
            float f[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            const int ok = xf_fetch(g_xf_attr_tab, s, first + k, f);
            const uint8_t *rec = xf_fetch_record(&v, first + k);
            fprintf(stderr, "[page]     %s v%u: %s (%g,%g,%g,%g) raw", where, first + k,
                    ok ? "ok" : "MISSING", (double)f[0], (double)f[1], (double)f[2], (double)f[3]);
            for (unsigned b = 0; rec && b < 16u && b < v.stride; b++)
                fprintf(stderr, " %02x", rec[b]);
            fprintf(stderr, " (record 16 of %u byte(s))\n", nbytes);
        }
    }
    (void)draw_no;
}

/* The copy kind for a draw: 1 = identity whole-surface copy (a real full-surface copy, UV 0..1),
 * 2 = textured quad, 0 = neither. Kept as a function of its inputs so the classification that was
 * wrong is testable without a GPU (tests/test_compose_quad.c). The bug it fixes: a draw whose
 * source is as large as the target but whose quad and UVs cover a sub-rect was taken for case 1,
 * which copied the whole surface and ignored the draw. */
int p2_compose_copy_kind(int quad_covers_target, int have_uv, float u0, float v0, float u1,
                         float v1)
{
    const float eps = 1.0f / 1024.0f;
    const int uv_full = u0 <= eps && v0 <= eps && u1 >= 1.0f - eps && v1 >= 1.0f - eps;
    if (quad_covers_target && have_uv && uv_full)
        return 1;
    if (have_uv)
        return 2;
    return 0;
}

/* True when the quad's own corners cover the whole target the flip presents. */
int p2_compose_quad_covers(const float *x, const float *y, unsigned n, unsigned w, unsigned h)
{
    if (!x || !y || n < 3u || !w || !h)
        return 0;
    float x0 = 1.0e30f, y0 = 1.0e30f, x1 = -1.0e30f, y1 = -1.0e30f;
    for (unsigned i = 0; i < n; i++) {
        if (x[i] < x0)
            x0 = x[i];
        if (x[i] > x1)
            x1 = x[i];
        if (y[i] < y0)
            y0 = y[i];
        if (y[i] > y1)
            y1 = y[i];
    }
    const float eps = 1.5f;
    return x0 <= eps && y0 <= eps && x1 >= (float)w - eps && y1 >= (float)h - eps;
}

/* How a draw's vertices divide into quads. A UI batch is one triangle strip carrying many quads
 * (measured (ni): the title screen's atlas draws carry 6 and 12 vertices, and the union of their
 * rectangles covers the target while the union of their UVs spans the whole atlas, so drawing only
 * the first four vertices stretched the whole atlas page over the screen). `prim` is
 * VGT_PRIMITIVE_TYPE: 2 triangle list, 3 triangle strip, 4 triangle fan. A strip or fan of n
 * vertices holds (n-2)/2 quads at a stride of two vertices; a list holds n/4 quads at a stride of
 * four. */
/* A UI batch of more than this is not a batch: the count came from a packet this port misread. */
#define P2_BATCH_MAX_VERTICES 4096u

/* Set while the extra quads of a batched strip are drawn: the per-draw trace lines describe the
 * draw, not each of its quads, so they are printed for the first quad only (2026-12-11 (eq)). */
static int g_quad_sub_quiet;

unsigned p2_prim_quad_count(unsigned prim, unsigned nverts)
{
    if (nverts < 4u)
        return 0;
    if (prim == 2u)
        return nverts / 4u;
    return (nverts - 2u) / 2u;
}

unsigned p2_prim_quad_start(unsigned prim, unsigned k)
{
    return prim == 2u ? k * 4u : k * 2u;
}

/* A six-record triangle list that names only four positions is one quad, and the guest's
 * front-end composite writes it that way: records 0..3 are the corners (TL, TR, BL, BR) at
 * z = 0, and records 4 and 5 are the first two corners of the next quad at z = 0.5 (measured
 * 2026-12-11 (de): draw #17958 of a 20 s run, `[draw-state] attr 0: (0,0,0,1) (1920,0,0,1)
 * (0,1080,0,1) (1920,1080,0,1) (0,0,0.50,1) (1920,0,0.50,1)`). Painted as a plain list the
 * second triangle is (3,4,5), which mixes quad A's bottom-right corner with quad B's first
 * two, so every such draw left a black diagonal over more than half of the target
 * (frame `out/frames/flip-0500.png`). The four distinct positions are the quad the guest
 * declared, so the caller paints (0,1,2) and (1,3,2) instead. Kept as a function of its
 * inputs so the rule is testable without a GPU (tests/test_compose_quad.c). */
int p2_prim_quad_from_six(const float *x, const float *y, unsigned n)
{
    if (!x || !y || n != 6u)
        return 0;
    for (unsigned i = 0; i < 4u; i++)
        for (unsigned k = 0; k < i; k++)
            if (x[k] == x[i] && y[k] == y[i])
                return 0; /* records 0..3 are not four distinct corners */
    for (unsigned i = 4u; i < 6u; i++) {
        int seen = 0;
        for (unsigned k = 0; k < 4u; k++)
            if (x[k] == x[i] && y[k] == y[i])
                seen = 1;
        if (!seen)
            return 0; /* records 4,5 are not a repeat of a corner */
        for (unsigned k = 4u; k < i; k++)
            if (x[k] == x[i] && y[k] == y[i])
                return 0; /* the two repeats name the same corner */
    }
    return 1;
}

/* The first vertex a draw fetches. GCN's `VGT_INDX_OFFSET` (context register 0x102) is the base vertex
 * index the draw adds to every vertex ID of the draw, so a draw's own records are
 * `[voff, voff + nverts)`. Measured (cx): the word advances by exactly one draw's vertex count (6 for
 * each draw of the front-end batch) and the records at the offset are that draw's own quad - draw
 * #18184's window `328..333` is a full-height sprite, position (0,0)-(1781,1080) through UV
 * (0.208,0.423)-(0.373,0.323), while record 0 of the same buffer holds an earlier full-target
 * scaffold with UV 0..1. Reading from record 0 draws that scaffold, which is the whole atlas page
 * painted over the screen (the (cw) frame). A value outside the sane range is treated as "not
 * written" and the buffer head is read, which is what every draw did before this rule. */
unsigned p2_vertex_window_first(uint32_t indx_offset);
int p2_texel_writes(int textured, int blend, float texel_alpha);
unsigned p2_watch_write_range(uintptr_t addr, uint64_t len, const char *tag);
unsigned p2_watch_write_repeat(uintptr_t addr, uint64_t len, const char *tag);

/* Whether a draw writes the pixel whose texel this is, from the draw's own state: a blend is the
 * guest asking for the whole texel including its alpha, so it always writes; an unblended textured
 * draw writes only what the texture marks as covered. Kept as a function of its inputs so ctest
 * pins it without a GPU (`tests/test_compose_quad.c`, `test_texel_alpha`).
 * Measured 2026-12-12 (jc): making an unblended draw write its alpha-0 texels as well (the hardware
 * rule) turns the title frame's black fraction 0.11 % -> 0.00 %, but costs 3x the flip rate
 * (57 -> 20 flips/s in `scripts/headless_probe.sh`), because every full-target texture quad then
 * writes all 2,073,600 pixels instead of the covered part. The black corners are fixed by the head
 * placement instead (`quad_draw_first()`, (jc)), so this rule stays as (dg) set it. */
int p2_texel_writes(int textured, int blend, float texel_alpha)
{
    if (!textured || blend)
        return 1;
    return texel_alpha > 0.0f;
}

/* The one predicate that licenses skipping a second identical write: the write is idempotent, so the
 * bytes after it are the bytes after the first one. Unblended writes replace the destination whatever
 * the source holds; `SrcAlpha`/`OneMinusSrcAlpha` over a fully opaque source writes `src*1 + dst*0`,
 * i.e. the source bytes as well. A partly transparent blended write is not idempotent, because its
 * second write composites over its own first result (measured 2026-12-12 (hc)/(hd)). Kept as a
 * function of its inputs so ctest pins it without a GPU (`tests/test_compose_quad.c`). */
int p2_write_is_idempotent(int blend, int source_opaque)
{
    return !blend || source_opaque;
}

/* The rule that turns the guest's `VGT_INDX_OFFSET` word into a vertex index. It is a separate
 * function so ctest pins it without a GPU (`tests/test_compose_quad.c`, `test_vertex_window`), and
 * because the draw path and the route classification below must agree on it: if one reads the
 * draw's own window and the other reads the buffer head, a sprite draw is classified as a
 * whole-surface copy and the page is stretched over the target again (2026-12-11 (df)).
 * `shadPS4/src/video_core/renderer_vulkan/vk_rasterizer.cpp:151` reads `regs.index_offset` into
 * `vertex_offset` and passes it as the unindexed `vkCmdDraw` firstVertex, so this is the reference
 * behaviour for an auto-index draw, not a heuristic. */
unsigned p2_vertex_window_first(uint32_t indx_offset)
{
    return indx_offset < P2_BATCH_MAX_VERTICES ? indx_offset : 0u;
}

static unsigned quad_first_vertex(void)
{
    return p2_vertex_window_first(g_xf.ctx[0x102u]);
}

/* The window this draw's geometry really lives at, decided from the draw's own attributes. The
 * guest's `VGT_INDX_OFFSET` is the base vertex index (see `p2_vertex_window_first()`), and for the
 * front-end batch it names the draw's own sprite quad. But this guest does not reset it for the
 * draws that bind a vertex buffer already offset - the present-chain draws - so their window holds
 * no UV attribute at all and reading them there painted every flip with the draw's vertex colour:
 * measured 2026-12-11 (df), 22.6 flips/s and a frame of 255 colours (the (de) frame that reads the
 * head has 42,642). A window is therefore used only when the draw's own UV attribute resolves in it;
 * otherwise the head is, which is what the guest left for a draw whose buffer already carries the
 * offset. Both the route classification and `quad_exec()` call this, so they cannot disagree. */
static unsigned quad_draw_first(unsigned nverts);

/* (jh) Which surfaces have been written since a given copy, so a repeated full-target copy can be
 * skipped when nothing has changed either side of it. The repeat licence used to require the copy to
 * be the *immediately* previous draw, because "any other draw in between can write either surface";
 * measured (jh) that left **765 of 869** row writes copying a pair that had already been copied with
 * 0 skipped (`[compose-stats]`, `out/logs/jh2.log`, 6,873 MB of full-target writes in 2,000 draws).
 * A per-surface generation makes the same test exact instead of consecutive: a copy is redundant when
 * neither its source nor its target has been written since the earlier copy of that same pair. */
#define P2_SURF_GEN_MAX 16
#define P2_PAIR_MAX 8
static uint32_t g_surf_addr[P2_SURF_GEN_MAX];
static unsigned g_surf_gen[P2_SURF_GEN_MAX];
static unsigned g_surf_n;
static uint32_t g_pair_src[P2_PAIR_MAX], g_pair_dst[P2_PAIR_MAX];
static unsigned g_pair_sgen[P2_PAIR_MAX], g_pair_dgen[P2_PAIR_MAX];
static unsigned g_pair_n;

static unsigned surf_gen_of(uint32_t addr)
{
    for (unsigned i = 0; i < g_surf_n; i++)
        if (g_surf_addr[i] == addr)
            return g_surf_gen[i];
    return 0u;
}

/* Every draw this runtime composes into a surface makes its previous bytes stale, whatever the copy
 * pair, so one bump invalidates every pair that names it. */
static void surf_gen_bump(uint32_t addr)
{
    for (unsigned i = 0; i < g_surf_n; i++)
        if (g_surf_addr[i] == addr) {
            g_surf_gen[i]++;
            return;
        }
    if (g_surf_n < P2_SURF_GEN_MAX) {
        g_surf_addr[g_surf_n] = addr;
        g_surf_gen[g_surf_n] = 1u;
        g_surf_n++;
    } else {
        /* The table is full: forget every pair, so the licence fails closed. */
        g_pair_n = 0;
    }
}

static int pair_repeat_is_exact(uint32_t src, uint32_t dst)
{
    for (unsigned i = 0; i < g_pair_n; i++)
        if (g_pair_src[i] == src && g_pair_dst[i] == dst)
            return g_pair_sgen[i] == surf_gen_of(src) && g_pair_dgen[i] == surf_gen_of(dst);
    return 0;
}

static void pair_repeat_note(uint32_t src, uint32_t dst)
{
    for (unsigned i = 0; i < g_pair_n; i++)
        if (g_pair_src[i] == src && g_pair_dst[i] == dst) {
            g_pair_sgen[i] = surf_gen_of(src);
            g_pair_dgen[i] = surf_gen_of(dst);
            return;
        }
    if (g_pair_n < P2_PAIR_MAX) {
        g_pair_src[g_pair_n] = src;
        g_pair_dst[g_pair_n] = dst;
        g_pair_sgen[g_pair_n] = surf_gen_of(src);
        g_pair_dgen[g_pair_n] = surf_gen_of(dst);
        g_pair_n++;
    }
}

/* (jd) The margin a layer's own window misses, in pixels on the presented-chain target, set by
 * `quad_draw_first()` and painted from the scaffold by `paint_head_margin()` when the draw runs. */
static unsigned g_head_ml, g_head_mt, g_head_mr, g_head_mb;
static int g_head_margin_set;
static unsigned long g_head_margin_pixels;

static unsigned quad_draw_first(unsigned nverts)
{
    const unsigned w = quad_first_vertex();
    if (!w || nverts < 3u)
        return 0u;
    /* A window whose vertices are all at the origin carries no geometry for this draw: the guest's
     * base-vertex offset points at records it never wrote. Read it there and let the draw cover
     * nothing. Substituting the buffer head is what covered the frame with the atlas page: the head
     * is this engine's shared full-target scaffold (positions (0,0)/(1920,0)/(0,1080)/(1920,1080)
     * with UV 0..1), so a draw that covers no pixel became an opaque copy of a whole 2048x2048 page
     * over the presented surface (measured 2026-12-11 (fj): draw #18006 has `VGT_INDX_OFFSET 0x304`
     * and all six vertices at `(0.0,0.0|0.0000,0.0000)` while its neighbour #17971 has 0x232 and a
     * real 17x35 quad there). */
    {
        int placed = 0;
        for (unsigned v = 0; v < 6u && v < nverts && !placed; v++) {
            float pw[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            if (xf_fetch(g_xf_attr_tab, 0u, w + v, pw) && (pw[0] != 0.0f || pw[1] != 0.0f))
                placed = 1;
        }
        /* A window the guest never wrote places nothing; reading it there and covering nothing is
         * what the record says, and substituting the head for *this* class was measured worse - the
         * title frame's black fraction rose 0.11 % -> 0.43 % and 67 % of its pixels changed
         * (measured 2026-12-12 (jc)). The head is the answer for the class below, whose window holds
         * real geometry but no UV rect this port can read. */
        if (!placed)
            return w;
    }
    float u0 = 0.0f, v0 = 0.0f, u1 = 0.0f, v1 = 0.0f;
    if (compose_uv_rect_from(w, nverts, &u0, &v0, &u1, &v1) < 0) {
        /* The head scaffold is a *copy's* geometry - a full-target quad over the whole extent of a
         * surface. Measured 2026-12-12 (im): draw `#19579` has `VGT_INDX_OFFSET 0x4` and
         * samples the 4096x4096 atlas (`T# 0x01e61380`); its window's UV rect is rejected, the head
         * was substituted, and record 0 of this engine's shared scaffold (positions
         * `(0,0)/(1920,0)/(0,1080)/(1920,1080)`, UV `0..1`) painted the **whole atlas page** over the
         * presented composite - the frame's one visible draw (`[place] draw #19579: cb 0x01f9bf80
         * quad (0.0,0.0)-(1920.0,1080.0) uv (0.0000,0.0000)-(1.0000,1.0000) src 4096x4096`) and the
         * source of the sheet, the pale oversized wordmark and the sheared PLAY button, all of which
         * are cells of that page seen at 0.47x - so (im) kept such a draw's own window.
         * **(jc) supersedes that conclusion**, measured at the same flip: keeping the window leaves
         * the title's left corners and much of the background unpainted, and the head paints them with
         * the draw's own texel and tint (`out/jc2` vs `out/jc1`, quoted below). The page of (im) does
         * not appear in the (jc) frame, which is the check that would bring the old rule back. */
        const uint32_t ts = (uint32_t)g_xf.sh[0x10u];
        /* (jc): the head is the **default** placement for a window that holds geometry but no UV
         * rect this port can read. (fj) kept the draw's own window here because substituting the
         * head painted a whole atlas page over the presented composite; re-measured at flip 430 that
         * rule leaves the title's left corners and much of the background unpainted (0.11 % of the
         * frame pure black, colour ratio 0.874), while the head paints all of it (0.00 % black, lit
         * 100.0 %, colour ratio 0.944, `out/jc2/frame-0000.png`). The head is a placement, not a
         * source: the draw keeps its own sampled texel and its own tint, which is what keeps the
         * page's own art out of the frame. `P2_GPU_HEAD_KEEP_WINDOW=1` restores (fj)'s rule for an
         * A/B at the same flip. */
        static int keep_window = -1;
        if (keep_window < 0) {
            const char *e = getenv("P2_GPU_HEAD_KEEP_WINDOW");
            keep_window = e && e[0] && e[0] != '0';
        }
        /* A picture only changes where the draw's target is a surface the flip shows, so only those
         * draws take the head. Measured 2026-12-12 (jc): the head for *every* rejected window paints
         * the same title frame (0.00 % black) but costs 4x the flip rate, 57 -> 13 flips/s in
         * `scripts/headless_probe.sh`, because each full-target page stretch runs the per-pixel
         * sampler; the draws into an offscreen target keep their own window, which is what (fj)
         * measured and what costs nothing. */
        const uint32_t head_target = (uint32_t)g_xf.ctx[0x318u];
        const int on_chain = xform_scanout_of(head_target) >= 0 || xf_present_paints(head_target);
        /* The head is a **layer** placement: it is used only when the draw's own window already
         * spans (nearly) the whole target, so substituting the scaffold changes the covered area by
         * the strip the guest's quad misses, which is exactly the title background's left corners.
         * Measured 2026-12-12 (jc): the head for *every* rejected window also stretches small quads,
         * and it paints the menu screen as fragmented glyph runs over black with white wedges
         * (`out/jc10/frame-0000.png`) at 4x the flip rate's cost. A sprite, a glyph cell and a UI
         * badge keep their own window, which is (fj)'s rule and is unchanged. */
        struct p2_quad wq_head;
        float wm_head[16];
        unsigned sw_head = 0, sh_head = 0, sp_head = 0;
        memset(&wq_head, 0, sizeof(wq_head));
        (void)p2_vo_surface(&sw_head, &sh_head, &sp_head);
        const int head_layer = sw_head && sh_head &&
                               quad_prepare_from(w, sane_nverts(nverts), &wq_head, wm_head, sw_head,
                                                 sh_head) &&
                               (wq_head.x1 - wq_head.x0) >= 0.9f * (float)sw_head &&
                               (wq_head.y1 - wq_head.y0) >= 0.9f * (float)sh_head;
        const int allowed = p2_head_window_allowed(ts);
        if (getenv("P2_GPU_MARGIN_TRACE")) {
            static unsigned told_cls;
            if (told_cls++ < 24u)
                fprintf(stderr,
                        "[margin] draw #%lu window %u: title-clause %d (on_chain %d layer %d) quad"
                        " %.1f,%.1f - %.1f,%.1f target %ux%u\n",
                        g_xf.draws + 1u, w, allowed, on_chain, head_layer, (double)wq_head.x0,
                        (double)wq_head.y0, (double)wq_head.x1, (double)wq_head.y1, sw_head,
                        sh_head);
        }
        /* (jd) The layer class keeps its own quad and has only its margin painted from the scaffold
         * (`P2_GPU_HEAD_MARGIN=1`, `paint_head_margin()`): measured 2026-12-12 (jd) at the title, the
         * window kept alone leaves the left corner bands black again (0.32-0.80 %, `out/jd6`), and
         * the margin branch did not fire there, so the head below stays the default and the margin is
         * off until its trace shows the class. */
        static int head_margin_on = -1;
        if (head_margin_on < 0) {
            const char *e = getenv("P2_GPU_HEAD_MARGIN");
            head_margin_on = e && e[0] && e[0] != '0';
        }
        if (allowed || (on_chain && head_layer && !keep_window && !head_margin_on)) {
            /* Once per draw: the function is asked up to four times for one draw on a traced path. */
            static unsigned long told_draw;
            static unsigned told_keep;
            if (told_draw != g_xf.draws + 1u && told_keep < 8u) {
                told_draw = g_xf.draws + 1u;
                told_keep++;
                fprintf(stderr, "[window] draw #%lu: window %u has no UV rect -> head (%s, T# 0x%08x)\n",
                        g_xf.draws + 1u, w, "it copies a surface the frame reads", ts);
            }
            return 0u;
        }
        /* (jd): a layer whose own window spans the target keeps its own window and paints only the
         * **margin the window misses** from the scaffold. (jc) substituted the scaffold for the
         * whole layer, which paints the same picture but runs the full-target sampler over 2,073,600
         * pixels for each of about ten layers per flip: the loading phase fell 24.1 -> 14.5 flips/s
         * (`out/logs/jd3-jb.log` against `out/logs/jd4.log`). The margin is the strip the guest's own
         * rectangle does not reach - the title's two left-edge corner triangles - so the pixels are
         * the same and only the work differs. */
        if (head_margin_on && on_chain && head_layer && !keep_window) {
            const float fx0 = wq_head.x0 < 0.0f ? 0.0f : wq_head.x0;
            const float fy0 = wq_head.y0 < 0.0f ? 0.0f : wq_head.y0;
            const float fx1 = wq_head.x1 > (float)sw_head ? (float)sw_head : wq_head.x1;
            const float fy1 = wq_head.y1 > (float)sh_head ? (float)sh_head : wq_head.y1;
            const unsigned ml = (unsigned)(fx0 < 0.5f ? 0.0f : fx0 + 0.5f);
            const unsigned mt = (unsigned)(fy0 < 0.5f ? 0.0f : fy0 + 0.5f);
            const unsigned mr = sw_head - (unsigned)(fx1 + 0.5f);
            const unsigned mb = sh_head - (unsigned)(fy1 + 0.5f);
            /* A margin wider than half the target is not a layer's edge but a small quad, so it is
             * left to its own window (which (fj) measured as painting nothing to lose). */
            /* `P2_GPU_MARGIN_TRACE=1`: every draw of this class with the numbers the decision used,
             * so a class that exists but paints nothing is visible (added 2026-12-12 (jd)). */
            if (getenv("P2_GPU_MARGIN_TRACE")) {
                static unsigned told_trace;
                if (told_trace++ < 24u)
                    fprintf(stderr,
                            "[margin] draw #%lu flip %lu window %ux%u quad %.1f,%.1f - %.1f,%.1f"
                            " margins l/t/r/b %u/%u/%u/%u target %ux%u chain %d\n",
                            g_xf.draws + 1u, p2_vo_flips(), w, nverts, (double)wq_head.x0,
                            (double)wq_head.y0, (double)wq_head.x1, (double)wq_head.y1, ml, mt, mr,
                            mb, sw_head, sh_head, on_chain);
            }
            if ((ml || mt || mr || mb) && ml <= sw_head / 2u && mt <= sh_head / 2u &&
                mr <= sw_head / 2u && mb <= sh_head / 2u) {
                g_head_ml = ml;
                g_head_mt = mt;
                g_head_mr = mr;
                g_head_mb = mb;
                g_head_margin_set = 1;
                static unsigned long told_layer;
                static unsigned told_layer_n;
                if (told_layer != g_xf.draws + 1u && told_layer_n++ < 8u) {
                    told_layer = g_xf.draws + 1u;
                    fprintf(stderr,
                            "[window] draw #%lu: window %u keeps its quad, margin l/t/r/b %u/%u/%u/%u"
                            " of %ux%u is painted from the scaffold (T# 0x%08x)\n",
                            g_xf.draws + 1u, w, ml, mt, mr, mb, sw_head, sh_head, ts);
                }
            }
        }
        /* Reading *every* such window was tried and reverted (measured 2026-12-11 (fj): 1 colour,
         * 0.0 % lit) because the present-chain copies were in that set with a 2x2 patch. They are
         * separated out above, by the surface they sample, which is the state (fj) was looking for;
         * what is left is a draw that samples an image, whose geometry the guest placed at its own
         * window. It keeps that window and covers exactly what its records place. */
        return w;
    }
    /* A window whose quad covers the whole target is the composite/present chain, and there the
     * guest already means the head: those draws copy or stretch a surface over the target, and
     * reading them at the window replaced them with full-screen zooms of the sub-rect while the
     * chain's own copies stopped (measured 2026-12-11 (df): every flip from 430 to 600 black, the
     * median frame 1 colour). The draws whose window places a sprite somewhere on the target are
     * the ones this rule is for - `#17765` is 13x19 px at (800,1034) with UV
     * (0.9087,0.1636)-(0.9150,0.1729) - so a window that still covers the target leaves the draw on
     * the head, which is where the guest left it. */
    unsigned tw = 0, th = 0, tp = 0;
    struct p2_quad wq;
    float wm[16];
    memset(&wq, 0, sizeof(wq));
    /* The window is the draw's own `VGT_INDX_OFFSET`, which shadPS4 passes as the unindexed
     * `vkCmdDraw` firstVertex (`third_party/refs/shadPS4/src/video_core/renderer_vulkan/vk_rasterizer.cpp:151`,
     * GPL-2.0, read for behaviour). The earlier rule returned the buffer head for every window whose
     * quad covered the target, and that is what kept the atlas page on screen: draw #8 has window
     * `0x20` and draw #47 `0xe6`, and both were replaced by record 0, the full-target scaffold with
     * UV 0..1 (measured 2026-12-11 (ex): `[dd] draw #8 ... first 0 indxoff 0x20`,
     * `[dd] draw #47 ... first 0 indxoff 0xe6`). (void) keeps the previous scaffold read available to
     * the no-window case below. */
    (void)tw;
    (void)th;
    (void)tp;
    (void)wq;
    (void)wm;
    return w;
}

/* Samples one texel of the decoded atlas at normalised (u,v), nearest, clamped. */
/* `(float)p / 255.0f` for every byte value, computed once. There are only 256 inputs, so the table holds
 * the very floats the division produces (checked for all 256), and it removes four of the six divides
 * a textured pixel used to run. */
static const float *quad_255_tab(void)
{
    static float t[256];
    static int ready;
    if (!ready) {
        for (int i = 0; i < 256; i++)
            t[i] = (float)i / 255.0f;
        ready = 1;
    }
    return t;
}

/* ---- the sampler's own filter ---------------------------------------------------------------
 *
 * The guest's sampler descriptor (S#) says how a texel is read, and the hardware obeys it. The fields
 * are the vendored reference's, word for word (third_party/refs/shadPS4/src/video_core/amdgpu/resource.h,
 * union Sampler: `xy_mag_filter` at bit 20, `xy_min_filter` at bit 22, two bits each, `Filter`
 * Point = 0, Bilinear = 1, AnisoPoint = 2, AnisoLinear = 3), so a value of 1 or 3 means the sample is a
 * bilinear one.
 *
 * Measured 2026-12-14 (od) over 68,578 sampled draws of a whole run: this title binds exactly two S#
 * words, `{00000000 00fff000 01500000 00000000}` (58,859 draws) and
 * `{00007012 00fff000 05500000 00000000}` (9,719), and both read mag 1 / min 1, i.e. **bilinear**. The
 * port point-sampled, which is why the title's magnified cloud layer came out in blocks where the
 * reference is smooth. Anisotropic modes are sampled bilinearly here: the port has no anisotropy, and a
 * bilinear sample is the closer of the two it can produce. */
static int g_tex_linear;

static void quad_tex_filter_from_draw(void)
{
    uint32_t s[4] = {0u, 0u, 0u, 0u};
    int have = 0;
    uint64_t ps_addr = 0;
    const uint8_t *code = xform_program(0x08u, &ps_addr);
    if (code) {
        struct xf_psinfo ps;
        xf_ps_decode(code, 0x400u, &ps);
        if (ps.nmimg) {
            /* The SGPR file after the program's own scalar loads: the sampler the IMAGE_SAMPLE
             * instruction names, read the way the rest of this file reads it. */
            uint32_t sg[P2_PS_SGPRS];
            char note[256];
            xf_ps_sgprs(&ps, sg, note, sizeof(note));
            memcpy(s, &sg[ps.mimg[0].ssamp * 4u], sizeof(s));
            have = 1;
        }
    }
    if (!have) {
        /* A bound word that is a trampoline has no IMAGE_SAMPLE to read; this title's UI sample names
         * s12..s15 (SH 0x18), measured as `ssamp 3` in the same dump. */
        memcpy(s, &g_xf.sh[0x18], sizeof(s));
    }
    const unsigned mag = (s[2] >> 20) & 3u, min = (s[2] >> 22) & 3u;
    g_tex_linear = (mag == 1u || mag == 3u || min == 1u || min == 3u);
    /* `P2_GPU_FILTER=0` forces the point sample back, so the filter can be graded A/B on one
     * machine: it is the only switch in this path, and the default is the guest's own answer. */
    static int forced = -1;
    if (forced < 0) {
        const char *v = getenv("P2_GPU_FILTER");
        forced = (v && v[0] == '0') ? 0 : 1;
    }
    if (!forced)
        g_tex_linear = 0;
}

/* One bilinear sample of the decoded texture at normalised (u,v), clamped to the edge: the sample point
 * of texel x is its centre, so the coordinate is `u*aw - 0.5` and the neighbours are weighted by the
 * fraction between them. The four channels filter independently, which is what GCN does for this BC3
 * surface (alpha is its coverage, not a premultiply). */
static inline void quad_texel_linear(const uint8_t *atlas, unsigned aw, unsigned ah, float u,
                                     float v, float out[4])
{
    const float fx = u * (float)aw - 0.5f;
    const float fy = v * (float)ah - 0.5f;
    int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
    const float tx = fx - (float)x0;
    const float ty = fy - (float)y0;
    const int xmax = (int)aw - 1, ymax = (int)ah - 1;
    const float *t = quad_255_tab();
    /* A sample that lands on a texel centre is that texel: the weights are zero, so filtering a 1:1
     * copy (the full-target fades, whose source is the target's own size) costs what the point sample
     * always cost. Measured 2026-12-14 (od): without this, a 1920x1080 fade draw cost 116 ms against
     * the ~90-250 ms the point path recorded (lz), because it paid four texels for a 1:1 sample. */
    if (tx < 0.001f && ty < 0.001f) {
        int px = x0, py = y0;
        if (px < 0)
            px = 0;
        if (py < 0)
            py = 0;
        if (px > xmax)
            px = xmax;
        if (py > ymax)
            py = ymax;
        const uint8_t *p = atlas + ((size_t)py * aw + (size_t)px) * 4u;
        for (unsigned k = 0; k < 4u; k++)
            out[k] = t[p[k]];
        return;
    }
    /* Interior fast path (2026-12-14 (oe)): when the sample and all four of its neighbours lie inside
     * the surface, no clamp can move an index, so the two row bases are computed once and the three
     * remaining texel addresses are offsets from them. Every address here is the one the clamped path
     * computes - `(y0*aw + x0)*4`, `+4` for the neighbour - so the bytes are unchanged; the multiplies
     * and the eight clamps are not. Prefetches name the same rows 256 bytes on, which is the region the
     * next few samples of a magnified or minified full-target draw read. */
    if (x0 >= 0 && y0 >= 0 && x0 < xmax && y0 < ymax) {
        const uint8_t *r0 = atlas + (size_t)y0 * (size_t)aw * 4u;
        const uint8_t *r1 = r0 + (size_t)aw * 4u;
        const uint8_t *p00 = r0 + (size_t)x0 * 4u;
        const uint8_t *p01 = r1 + (size_t)x0 * 4u;
        __builtin_prefetch(p00 + 256, 0, 1);
        __builtin_prefetch(p01 + 256, 0, 1);
        const int wx = (int)(tx * 256.0f + 0.5f), wy = (int)(ty * 256.0f + 0.5f);
        const int ix = 256 - wx, iy = 256 - wy;
        for (unsigned k = 0; k < 4u; k++) {
            const int c = ((int)p00[k] * ix * iy + (int)p00[4u + k] * wx * iy +
                           (int)p01[k] * ix * wy + (int)p01[4u + k] * wx * wy + 32768) >> 16;
            out[k] = t[c];
        }
        return;
    }
    int x1 = x0 + 1, y1 = y0 + 1;
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 < 0)
        x1 = 0;
    if (y1 < 0)
        y1 = 0;
    if (x0 > xmax)
        x0 = xmax;
    if (y0 > ymax)
        y0 = ymax;
    if (x1 > xmax)
        x1 = xmax;
    if (y1 > ymax)
        y1 = ymax;
    const uint8_t *p00 = atlas + ((size_t)y0 * aw + (size_t)x0) * 4u;
    const uint8_t *p10 = atlas + ((size_t)y0 * aw + (size_t)x1) * 4u;
    const uint8_t *p01 = atlas + ((size_t)y1 * aw + (size_t)x0) * 4u;
    const uint8_t *p11 = atlas + ((size_t)y1 * aw + (size_t)x1) * 4u;
    /* The weights are 8-bit fixed point: the filter runs on the texel bytes themselves, so one channel
     * costs four integer products and a shift instead of four conversions to float and three lerps. */
    const int wx = (int)(tx * 256.0f + 0.5f), wy = (int)(ty * 256.0f + 0.5f);
    const int ix = 256 - wx, iy = 256 - wy;
    for (unsigned k = 0; k < 4u; k++) {
        const int c = ((int)p00[k] * ix * iy + (int)p10[k] * wx * iy + (int)p01[k] * ix * wy +
                       (int)p11[k] * wx * wy + 32768) >> 16;
        out[k] = t[c];
    }
}

static inline void quad_texel(const uint8_t *atlas, unsigned aw, unsigned ah, float u, float v,
                              float out[4])
{
    if (g_tex_linear) {
        quad_texel_linear(atlas, aw, ah, u, v, out);
        return;
    }
    int tx = (int)(u * (float)aw);
    int ty = (int)(v * (float)ah);
    if (tx < 0)
        tx = 0;
    if (ty < 0)
        ty = 0;
    if ((unsigned)tx >= aw)
        tx = (int)aw - 1;
    if ((unsigned)ty >= ah)
        ty = (int)ah - 1;
    const uint8_t *p = atlas + ((size_t)ty * aw + (size_t)tx) * 4u;
    const float *t = quad_255_tab();
    out[0] = t[p[0]];
    out[1] = t[p[1]];
    out[2] = t[p[2]];
    out[3] = t[p[3]];
}

/* ---- the full-target sampler's index table (measured (bs)) --------------------------------
 *
 * One full-target 1920x1080 textured quad of this frame samples a 4096x4096 surface over the whole 0..1
 * UV range, unit tint, no blend, and costs 83-89 ms of every flip it appears in: the largest single
 * item the port has. Its texel index per pixel is a function of the draw's geometry alone, so the first
 * pass over a geometry records the index every kept pixel used and later passes replay it: the same
 * texel, the same unit-tint multiply, the same clamp and the same conversion on the same values, so the
 * bytes are the recording pass's. A geometry change (a hash of the positions, the UVs and the source and
 * target sizes) discards the table, and a pass that meets an interpolated tint other than exactly 1.0
 * keeps no table at all.
 */
#define P2_FT_MAX_PIXELS 4000000u
static uint64_t g_ft_key = 1u;
static unsigned long g_ft_replays, g_ft_records;
static uint64_t g_ft_prev;
/* The replay's table is the recording pass's own **output bytes**: one 32-bit pixel for every pixel of
 * the quad, plus one "this pass wrote it" flag per pixel (measured 2026-12-14 (od), replacing (bt)'s
 * per-tint byte table). The recording pass writes each kept pixel with the same arithmetic the draw
 * itself uses - now including the sampler's bilinear filter, which no byte permutation of a single texel
 * can express - and the replay copies those bytes back. Exactness is therefore structural: the replay
 * cannot disagree with the pass that recorded it, whatever arithmetic that pass used. */
static uint32_t *g_ft_out;
static size_t g_ft_out_cap;
static uint8_t *g_ft_mask; /* per pixel: 1 when the recording pass wrote it */
static size_t g_ft_mask_cap;

static uint64_t quad_ft_hash(const struct p2_quad *q, unsigned aw, unsigned ah, unsigned dw,
                             unsigned dh)
{
    uint64_t h = 1469598103934665603ull;
    const float *parts[4] = {q->x, q->y, q->u, q->v};
    for (unsigned p = 0; p < 4u; p++)
        for (unsigned i = 0; i < q->n; i++) {
            uint32_t bits;
            memcpy(&bits, &parts[p][i], sizeof bits);
            h = (h ^ bits) * 1099511628211ull;
        }
    /* The sampler's filter is part of the geometry's identity: the same quad sampled bilinearly and
     * point-sampled produces different bytes, so a table recorded under one filter cannot be replayed
     * under the other. */
    const unsigned extra[5] = {aw, ah, dw, dh, (unsigned)g_tex_linear};
    for (unsigned i = 0; i < 5u; i++)
        h = (h ^ extra[i]) * 1099511628211ull;
    return h ? h : 1u;
}

/* The draw's whole vertex layout, read from the table it named: every descriptor with its element
 * format, stride and base, and the first vertex's components as decoded. This is what names where
 * the position really lives for a draw whose slot-0 read collapses (measured (mr): the 38 UI draws
 * read as a 4-pixel strip from slot 0 while their own descriptors say otherwise). */
static void quad_dump_attrs(unsigned long draw_no)
{
    for (unsigned slot = 0; slot < 4u; slot++) {
        xf_vsharp vs;
        if (!xf_vsharp_at(g_xf_attr_tab, slot, &vs))
            continue;
        float f[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        const int got = xf_fetch(g_xf_attr_tab, slot, 0u, f);
        /* The raw record bytes beside the decoded value: whether the colour is black is decided by
         * the guest's own bytes and dfmt word, not by the value this file prints (measured (mv)). */
        const uint8_t *rec = xf_fetch_record(&vs, 0u);
        fprintf(stderr,
                "[quad] draw #%lu: attr %u dfmt %u nfmt %u stride %u base 0x%llx sel %u %u %u %u "
                "bytes %02x %02x %02x %02x %02x %02x %02x %02x -> %s (%g %g %g %g)\n",
                draw_no, slot, vs.dfmt, vs.nfmt, vs.stride, (unsigned long long)vs.base, vs.sel[0],
                vs.sel[1], vs.sel[2], vs.sel[3], rec ? rec[0] : 0u, rec ? rec[1] : 0u,
                rec ? rec[2] : 0u, rec ? rec[3] : 0u, rec ? rec[4] : 0u, rec ? rec[5] : 0u,
                rec ? rec[6] : 0u, rec ? rec[7] : 0u, got ? "resolves" : "no record",
                (double)f[0], (double)f[1], (double)f[2], (double)f[3]);
    }
}

/* `P2_GPU_CONST_DUMP=1`: the draw's own constant data, read rather than assumed. The three VS
 * user-data windows this engine writes (`g_xf_windows`, SH 0x4c/0x50/0x54) are GCN buffer
 * resources, and the pixel program's user data (s0..s15 at SH 0x0c..0x1b) can name one too. For
 * the draws the frame is built from, each descriptor is printed with its base, its record count,
 * its format and its first records as dwords and as floats, so a per-sprite rectangle is looked
 * for in the bytes the guest wrote rather than in a constant the port invents. Bounded: eight
 * full-target draws and eight sprite draws per run (2026-12-11 (fa)). */
static void quad_dump_window(const char *who, unsigned w0, unsigned long draw_no)
{
    xf_sharp s = xf_read_sharp(&g_xf.sh[w0]);
    fprintf(stderr, "[const] draw #%lu: %s %02x {%08x %08x %08x %08x}: base 0x%llx rec %u fmt %08x\n",
            draw_no, who, w0, g_xf.sh[w0], g_xf.sh[w0 + 1u], g_xf.sh[w0 + 2u],
            g_xf.sh[w0 + 3u], (unsigned long long)s.base, s.num_records, s.format);
    if (!s.base)
        return;
    unsigned n = s.num_records ? s.num_records : 4u;
    if (n > 8u)
        n = 8u;
    const uint8_t *p = xf_resolve(s.base, (uint64_t)n * 16u);
    if (!p) {
        fprintf(stderr, "[const]   does not resolve in guest memory\n");
        return;
    }
    for (unsigned r = 0; r < n; r++) {
        const uint8_t *rec = p + (size_t)r * 16u;
        uint32_t d[4];
        float f[4];
        memcpy(d, rec, sizeof d);
        memcpy(f, rec, sizeof f);
        fprintf(stderr, "[const]   rec %u dwords %08x %08x %08x %08x floats %g %g %g %g\n", r,
                d[0], d[1], d[2], d[3], (double)f[0], (double)f[1], (double)f[2],
                (double)f[3]);
    }
    /* A window whose records are not data but a descriptor table is read one level deeper: a
     * 16-byte group whose stride and record count look like a buffer resource names a buffer the
     * engine keeps in guest memory, and that buffer is dumped the same way. Measured (fa): draw
     * #1686's window base holds a table of descriptors and no matrix, while the composite draws'
     * window base holds the 4x4 matrix itself. */
    {
        uint32_t all[16];
        const uint8_t *q = xf_resolve(s.base, 64u);
        unsigned shown = 0;
        if (q)
            memcpy(all, q, sizeof all);
        for (unsigned o = 0; q && o + 3u < 16u && shown < 4u; o++) {
            const unsigned stride = (all[o + 1u] >> 16) & 0x3FFFu;
            const unsigned recs = all[o + 2u];
            if (stride < 8u || stride > 64u || recs < 1u || recs > 64u)
                continue;
            if (all[o] == s.base)
                continue; /* the window itself */
            const uint8_t *inner = xf_resolve(all[o], 64u);
            if (!inner)
                continue;
            float f[16];
            uint32_t d[16];
            memcpy(f, inner, sizeof f);
            memcpy(d, inner, sizeof d);
            shown++;
            fprintf(stderr,
                    "[const]     nested at dword %u: base 0x%08x stride %u rec %u fmt %08x\n", o,
                    all[o], stride, recs, all[o + 3u]);
            fprintf(stderr, "[const]       floats %g %g %g %g %g %g %g %g %g %g %g %g %g %g %g "
                            "%g\n",
                    (double)f[0], (double)f[1], (double)f[2], (double)f[3], (double)f[4],
                    (double)f[5], (double)f[6], (double)f[7], (double)f[8], (double)f[9],
                    (double)f[10], (double)f[11], (double)f[12], (double)f[13],
                    (double)f[14], (double)f[15]);
            (void)d;
        }
    }
}

/* The window the last dumped draw named, and how many draws still report what it holds. A pool the
 * guest rewrites a draw or two later is a ring the port reads at the wrong moment; one that keeps
 * its bytes is the data the guest submitted (2026-12-11 (fb)). */
static uint64_t g_const_watch;
static unsigned g_const_watch_left;

static void quad_dump_const(unsigned long draw_no, int full_target, int page)
{
    static unsigned told_full, told_sprite, told_page;
    unsigned *told = page ? &told_page : (full_target ? &told_full : &told_sprite);
    if (*told >= 8u)
        return;
    (*told)++;
    fprintf(stderr, "[const] draw #%lu %s at flip %lu: the draw's constant data\n", draw_no,
            page ? "page (full target, larger source)" : (full_target ? "full-target" : "sprite"),
            p2_vo_flips());
    for (unsigned k = 0; k < 3u; k++)
        quad_dump_window("VS", g_xf_windows[k], draw_no);
    /* The window the previous dumped draw named, read again now. If the same address holds the 4x4
     * later, the guest rewrites the pool after the draw that reads it, and the port executing the
     * draw at submission reads the wrong bytes (2026-12-11 (fb)). */
    {
        static uint64_t prev;
        const xf_sharp now = xf_read_sharp(&g_xf.sh[0x54]);
        if (prev) {
            const uint8_t *p = xf_resolve(prev, 64u);
            if (p) {
                float f[8];
                memcpy(f, p, sizeof f);
                fprintf(stderr,
                        "[const]   the previous window 0x%llx now holds %g %g %g %g %g %g %g %g\n",
                        (unsigned long long)prev, (double)f[0], (double)f[1], (double)f[2],
                        (double)f[3], (double)f[4], (double)f[5], (double)f[6], (double)f[7]);
            } else {
                fprintf(stderr, "[const]   the previous window 0x%llx no longer resolves\n",
                        (unsigned long long)prev);
            }
        }
        prev = now.base;
        g_const_watch = now.base;
        g_const_watch_left = 6u;
    }
    /* The buffer the draw's own vertex program names, read through the program's own SMRD loads
     * (`xf_vs_constants`): that is the address the shader takes its constants from, so it is where
     * a per-sprite constant has to be if one exists at all. */
    {
        uint64_t body = 0, caddr = 0;
        unsigned cbase = 0, coff = 0;
        char what[96];
        fprintf(stderr, "[const]   attr table 0x%llx\n", (unsigned long long)g_xf_attr_tab_addr);
        if (xf_vs_constants(&body, &cbase, &coff, what, sizeof(what), &caddr)) {
            fprintf(stderr, "[const]   program constants: %s, dword %u -> 0x%llx (body 0x%llx)\n",
                    what, coff, (unsigned long long)caddr, (unsigned long long)body);
            const uint8_t *p = caddr ? xf_resolve(caddr & 0xffffffffu, 64u) : NULL;
            if (!p && caddr)
                p = xf_resolve(caddr, 64u);
            if (p) {
                uint32_t d[16];
                float f[16];
                memcpy(d, p, sizeof d);
                memcpy(f, p, sizeof f);
                fprintf(stderr, "[const]     dwords %08x %08x %08x %08x %08x %08x %08x %08x "
                                "%08x %08x %08x %08x %08x %08x %08x %08x\n",
                        d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[8], d[9], d[10],
                        d[11], d[12], d[13], d[14], d[15]);
                fprintf(stderr, "[const]     floats %g %g %g %g %g %g %g %g %g %g %g %g %g %g %g "
                                "%g\n",
                        (double)f[0], (double)f[1], (double)f[2], (double)f[3], (double)f[4],
                        (double)f[5], (double)f[6], (double)f[7], (double)f[8], (double)f[9],
                        (double)f[10], (double)f[11], (double)f[12], (double)f[13],
                        (double)f[14], (double)f[15]);
            } else {
                fprintf(stderr, "[const]     does not resolve\n");
            }
        } else {
            fprintf(stderr, "[const]   the program names no constant load\n");
        }
    }
    fprintf(stderr, "[const]   PS s0..s15:");
    for (unsigned r = 0x0cu; r < 0x1cu; r++)
        fprintf(stderr, " %08x", g_xf.sh[r]);
    fprintf(stderr, "\n");
    fprintf(stderr, "[const]   SH non-zero:");
    for (unsigned r = 0; r < 0x80u; r++)
        if (g_xf.sh[r])
            fprintf(stderr, " %02x=%08x", r, g_xf.sh[r]);
    fprintf(stderr, "\n");
    for (unsigned r = 0x0cu; r + 3u < 0x2cu; r += 4u) {
        xf_sharp s = xf_read_sharp(&g_xf.sh[r]);
        if (!s.base || !s.num_records || s.num_records > 64u)
            continue;
        if (!xf_resolve(s.base, (uint64_t)s.num_records * 16u))
            continue;
        quad_dump_window("PS", r, draw_no);
    }
}

/* The colour coefficient the guest's own pixel program multiplies the sampled texel by. The
 * program's colour multiply names a source field; read that field through the program's own scalar
 * loads (xf_ps_scalars) and hand back the four floats it yields. Returns 0 when the program names no
 * multiply or the field is not a scalar, in which case the caller keeps the attribute tint.
 *
 * Evidence (pass na, P2_GPU_SHADE on the front-end writer): "pixel arithmetic from the program:
 * 4 colour multiply(ies) read the sampled texel (the SGPR reading of the same field would multiply
 * by 1 1 1 1, ...)" while the same draw's PARAM0 attribute is (0 0 0 1). The shader multiplies the
 * texel by the program's own scalar, not by the vertex colour, so the black vertex colour our stage
 * was using is not the declaration the shader consumes. */
static int p2_program_tint(float out[4], char *how, size_t howlen)
{
    static const uint8_t *cached;
    static int cached_ok;
    static float cached_v[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    static unsigned cached_muls;
    static unsigned cached_replaced;
    static uint32_t cached_user[16];
    static int cached_user_valid;
    const uint8_t *code = xform_program(0x08u, NULL);
    if (!code)
        return 0;
    /* The coefficient is read out of the draw's **pixel user data** (s0..s15 = SH 0x0c..0x1b),
     * which the guest rewrites per draw, so the program pointer alone is not a key: a cached
     * value from the first draw of a program would be handed to every later draw that uses the
     * same program with different constants (measured 2026-12-12 (ii): the front end issues one
     * program for every sprite of the burst and changes the user block between draws). */
    uint32_t user[16];
    for (unsigned r = 0; r < 16u; r++)
        user[r] = g_xf.sh[0x0cu + r];
    const int user_same = cached_user_valid && memcmp(user, cached_user, sizeof(user)) == 0;
    if (code != cached || !user_same) {
        struct xf_psinfo ps;
        uint32_t sg[P2_PS_SGPRS];
        float v[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        unsigned replaced = 0;
        int ok = 0;
        xf_ps_decode(code, 0x400u, &ps);
        {
            /* A program with no colour multiply does not modulate its export at all, so the
             * coefficient is 1 by the program's own instruction list (no choose-by-us here). */
            xf_ps_scalars(code, 0x100u, sg);
            ok = 1;
            /* Measured 2026-12-11 (gd): the programs that build the frame's composite multiply the
             * interpolated colour by s2..s5 (`V_MUL_F32 v1, s2, v6` at program offset 0x50), and
             * carry **no** scalar load (nsmem 0). The four SGPRs are therefore raw PS user data,
             * which this draw writes as 00000000 00000000 <V# base> <V# size> - the register a
             * pointer or a zero, not a coefficient. A coefficient this port can trust is one the
             * program itself fetched (an S_LOAD* the scalar pass executed); with no such load the
             * texel passes through unmodulated, the same rule the shade path states at (eq). */
            const int have_scalar = ps.nsmem > 0u;
            for (unsigned c = 0; c < 4u; c++) {
                if (!have_scalar || c >= ps.muls || ps.mul_sgpr[c] == ~0u ||
                    ps.mul_sgpr[c] >= P2_PS_SGPRS) {
                    v[c] = 1.0f;
                    continue;
                }
                /* Measured (eq) above: in these programs this operand field is not an SGPR
                 * index, so what the SGPR file holds at it is a user-data descriptor word
                 * (-2.4e-34, 4.6e-41) or zero - not a colour scale. Composing with it wrote
                 * ff000000 for every draw of the frame (measured (gb)). A scale is finite and
                 * small; anything else is a misread, so the texel passes through unmodulated. */
                float f = 0.0f;
                memcpy(&f, &sg[ps.mul_sgpr[c]], 4u);
                if (f == f && f >= -8.0f && f <= 8.0f) {
                    v[c] = f;
                } else {
                    v[c] = 1.0f;
                    replaced++;
                }
                (void)replaced;
            }
        }
        if (getenv("P2_GPU_TINT_TRACE")) {
            fprintf(stderr, "[tint] program %p: muls %u, scalar loads %u, alu %u\n", (const void *)code,
                    ps.muls, ps.nsmem, ps.nalu);
            for (unsigned c = 0; c < ps.muls && c < 4u; c++) {
                const unsigned s0 = ps.mul_src0[c];
                fprintf(stderr,
                        "[tint]   mul %u: src0 0x%03x kind %d, sgpr %u, vsrc1 v%u -> v%u, sg %.9g\n",
                        c, s0, (int)xf_src_kind(s0),
                        ps.mul_sgpr[c] == ~0u ? 999u : ps.mul_sgpr[c], ps.mul_vgpr[c],
                        ps.mul_vdst[c],
                        ps.mul_sgpr[c] == ~0u ? 0.0 : (double)((const float *)sg)[ps.mul_sgpr[c] % 128u]);
            }
            for (unsigned i = 0; i < ps.nalu && i < 64u; i++)
                fprintf(stderr, "[tint]   alu %u: op %u v%u <- 0x%03x, v%u (raw %08x)\n", i,
                        ps.alu[i].op, ps.alu[i].vdst, ps.alu[i].src0, ps.alu[i].vsrc1,
                        ps.alu[i].raw);
            {
                uint32_t len = 0;
                memcpy(&len, code + 4u, 4u);
                const size_t bytes = (size_t)len * 8u;
                static unsigned dumps;
                if (dumps < 8u) {
                    char name[128];
                    snprintf(name, sizeof(name), "work/shaders/tint-%04x.bin", dumps * 16u);
                    FILE *fp = fopen(name, "wb");
                    if (fp) {
                        fwrite(code, 1, bytes, fp);
                        fclose(fp);
                    }
                    dumps++;
                }
            }
            for (unsigned i = 0; i < ps.nsmem; i++)
                fprintf(stderr, "[tint]   smem %u: op %u s%u <- s[%u:%u] off %u (dst sg %.9g)\n", i,
                        ps.smem[i].op, ps.smem[i].sdst, ps.smem[i].sbase,
                        ps.smem[i].sbase + 4u, ps.smem[i].off,
                        (double)((const float *)sg)[ps.smem[i].sdst % 128u]);
            fprintf(stderr,
                    "[tint]   user s0..s15 = %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x "
                    "%08x %08x %08x %08x %08x %08x\n",
                    g_xf.sh[0x0c], g_xf.sh[0x0d], g_xf.sh[0x0e], g_xf.sh[0x0f], g_xf.sh[0x10],
                    g_xf.sh[0x11], g_xf.sh[0x12], g_xf.sh[0x13], g_xf.sh[0x14], g_xf.sh[0x15],
                    g_xf.sh[0x16], g_xf.sh[0x17], g_xf.sh[0x18], g_xf.sh[0x19], g_xf.sh[0x1a],
                    g_xf.sh[0x1b]);
            {
                /* Where in the shader's register window does a 1.0 live? A colour scale of 1 is
                 * encoded as 0x3f800000, and finding one names the real base of the coefficients. */
                unsigned found = 0;
                fprintf(stderr, "[tint]   1.0 words:");
                for (unsigned i = 0; i < P2_XF_SHREGS; i++)
                    if (g_xf.sh[i] == 0x3f800000u && found < 12u) {
                        fprintf(stderr, " sh[0x%02x]=s%d", i, (int)i - 0x0c);
                        found++;
                    }
                fprintf(stderr, "\n");
            }
        }
        cached = code;
        cached_ok = ok;
        cached_muls = ps.muls;
        cached_replaced = replaced;
        memcpy(cached_v, v, sizeof(v));
        memcpy(cached_user, user, sizeof(user));
        cached_user_valid = 1;
    }
    if (!cached_ok)
        return 0;
    memcpy(out, cached_v, sizeof(cached_v));
    if (how && howlen)
        snprintf(how, howlen, "%u colour multiply(ies), %u misread -> %g %g %g %g", cached_muls,
                 cached_replaced, (double)out[0], (double)out[1], (double)out[2], (double)out[3]);
    return 1;
}

/* Whether a textured draw's own vertex colour is the coefficient the paint should use.
 *
 * The guest declares the draw's colour in attribute 2 and the front end uses it as a fade: the echo
 * the engine emits beside every glyph and every title cell carries white for the crisp copy and a
 * lower alpha for the echo. The port used to overwrite that colour with the pixel program's scalar
 * (`1 1 1 1`), which painted every echo opaque - the pale duplicate logo and the spare ray wedges.
 * The one case the substitution exists for is the shared head scaffold's opaque black `(0,0,0,1)`:
 * that draw declares no colour of its own, and forcing it painted the frame black (measured (hb)).
 * Exported and pinned by tests/test_vert_colour.c. */
int p2_vertex_colour_wins(const float c[4]);
int p2_vertex_colour_wins(const float c[4])
{
    if (!c)
        return 0;
    const int black = c[0] == 0.0f && c[1] == 0.0f && c[2] == 0.0f;
    return !(black && c[3] >= 1.0f);
}

/* Executes one quad into its own target: textured when the draw samples an image, a solid fill of
 * the draw's own vertex colour when it does not (the fill layer this frame starts from is exactly
 * that - draws with no T# and a vertex-colour gradient). Returns 1 when it wrote pixels. */
/* The vertex count a draw can really carry: a packet this port misread reports 3,221,321,984
 * (0xc0017900 - the next packet's own header word). A count that cannot be believed is one quad:
 * that is what the window behind such a draw holds, and reading 32 records from it mixed the next
 * draws' data into the UV rect (measured (ff): the surface copies then took the rect
 * 0..0.991947 x 0..0.610107 instead of 0..1 and scaled a crop of the source over the target). */
static unsigned sane_nverts(unsigned nverts)
{
    return nverts <= P2_BATCH_MAX_VERTICES ? nverts : 4u;
}

static int quad_exec_one(unsigned long draw_no, uint8_t *dst, unsigned dw, unsigned dh,
                         unsigned dpitch, const struct xf_image *im, unsigned first,
                         unsigned nverts);

/* A full-target quad that samples a same-size surface at UV 0..1 is that surface, one texel per
 * pixel, with a constant tint: the barycentric loop computes the same value for every pixel with
 * more arithmetic. Measured (bl): the loop spent 181.8 of one submission's 182.3 ms over 124 drawn
 * quads of 2,073,600 pixels each. `src` NULL is the solid fill the frame starts from, whose colour
 * is the draw's own constant tint. */
/* A full-target copy is bandwidth bound: 8.3 MB read and 8.3 MB written, twice per presented flip, was
 * the whole step from 58.4 to 37.3 flips/s (measured (bo)). A normal store first reads the destination
 * line it is about to overwrite, so a plain memcpy moves 24.9 MB through the memory system for 16.6 MB of
 * useful bytes. Non-temporal stores write straight to memory and skip that read, and the destination is
 * not read again until the next frame, so nothing is lost by not keeping it in the cache. The bytes are
 * the same either way; only the traffic is lower. */
static void p2_copy_bytes(uint8_t *dst, const uint8_t *src, size_t n)
{
    static int nt = -1;
    if (nt < 0) {
        const char *v = getenv("P2_GPU_COPY_NT");
        nt = !(v && v[0] == '0');
    }
#if defined(__SSE2__)
    if (nt && n >= 4096u && (((uintptr_t)dst | (uintptr_t)src) & 15u) == 0u) {
        const __m128i *s = (const __m128i *)(const void *)src;
        __m128i *d = (__m128i *)(void *)dst;
        /* Four 16-byte streams per iteration, with the next 256 bytes prefetched: one
         * `_mm_stream_si128` per loop turn left the store buffer with a single outstanding line and
         * measured 2,700-3,600 MB/s on the 8.3 MB full-target copies (`out/logs/jd5.log`,
         * `[copy] slow: row-tex ... 2.4 ms`). The bytes written are the same. */
        size_t i = 0;
        const size_t k = n / 16u;
        for (; i + 4u <= k; i += 4u) {
            _mm_prefetch((const char *)(s + i + 16u), _MM_HINT_T0);
            _mm_stream_si128(d + i, _mm_load_si128(s + i));
            _mm_stream_si128(d + i + 1u, _mm_load_si128(s + i + 1u));
            _mm_stream_si128(d + i + 2u, _mm_load_si128(s + i + 2u));
            _mm_stream_si128(d + i + 3u, _mm_load_si128(s + i + 3u));
        }
        for (; i < k; i++)
            _mm_stream_si128(d + i, _mm_load_si128(s + i));
        _mm_sfence();
        const size_t done = k * 16u;
        if (done < n)
            memcpy(dst + done, src + done, n - done);
        return;
    }
#endif
    memcpy(dst, src, n);
}

/* The draw the row path is writing for, so its lines name a draw and not only a pointer. Set by
 * `compose_try_inner()` and `quad_exec_one()` before the call (2026-12-10 (dc)). */
static unsigned long g_row_draw_no;

/* The path the last executed draw took, for the `P2_GPU_DRAW_COST` line (2026-12-14 (oe)). */
static const char *g_exec_class = "not executed";

/* Probe pixels of the bottom-left corner of a target, used to name what makes that corner white:
 * whether a full-target fill/copy writes it, the triangle loop never did (2026-12-10 (dc)). */
static unsigned long p2_corner_probe(const uint8_t *dst, unsigned dw, unsigned dh, unsigned dpitch)
{
    (void)dw;
    unsigned long n = 0;
    for (int yy = 760; yy < (int)dh; yy += 40) {
        const uint8_t *row = dst + (size_t)yy * dpitch;
        for (int xx = 40; xx < 640 && xx < (int)dw; xx += 40)
            if (row[(size_t)xx * 4u] | row[(size_t)xx * 4u + 1u] | row[(size_t)xx * 4u + 2u])
                n++;
    }
    return n;
}

static void p2_fill_row(uint8_t *row, unsigned n, uint32_t c)
{
    /* One row of one constant colour. A full-target fill issued as 4-byte copies costs more than the
     * copy it replaces: the first attempt at painting these draws ran 15 flips in 45 s through the
     * per-pixel path (measured (ha)). Two pixels per store is the same bytes at half the stores, and
     * the row is 16-byte aligned for every target this port writes. 2026-12-12 (hb). */
    uint32_t *p = (uint32_t *)(void *)row;
    const uint64_t c2 = ((uint64_t)c << 32) | (uint64_t)c;
    unsigned i = 0;
    for (; i + 2u <= n; i += 2u)
        memcpy(p + i, &c2, 8u);
    if (i < n)
        memcpy(p + i, &c, 4u);
}

static void quad_full_target_rows_impl(uint8_t *dst, unsigned dw, unsigned dh, unsigned dpitch,
                                       const uint8_t *src, const float tint[4], int blend,
                                       unsigned reps);

static void quad_full_target_rows(uint8_t *dst, unsigned dw, unsigned dh, unsigned dpitch,
                                  const uint8_t *src, const float tint[4], int blend,
                                  unsigned reps)
{
    /* `P2_GPU_PROBE_REGION=<first draw>`: name the full-target row write that makes the bottom-left
     * corner of its target white, and the state of that corner before and after it. Reported only
     * when the write is the first to leave the corner non-black, so a run prints the one draw that
     * matters instead of every copy (2026-12-10 (dc)). */
    static long probe_from = -1;
    if (probe_from < 0) {
        const char *v = getenv("P2_GPU_PROBE_REGION");
        probe_from = v ? strtol(v, NULL, 10) : 0;
    }
    if (probe_from <= 0 || g_row_draw_no < (unsigned long)probe_from) {
        quad_full_target_rows_impl(dst, dw, dh, dpitch, src, tint, blend, reps);
        return;
    }
    const unsigned long before = p2_corner_probe(dst, dw, dh, dpitch);
    quad_full_target_rows_impl(dst, dw, dh, dpitch, src, tint, blend, reps);
    const unsigned long after = p2_corner_probe(dst, dw, dh, dpitch);
    static unsigned told;
    if (before == 0 && after != 0 && told++ < 8u)
        fprintf(stderr,
                "[rowpath] draw #%lu %s tint %.2f %.2f %.2f %.2f blend %d: corner 0 -> %lu of 128\n",
                g_row_draw_no, src ? "copy" : "fill", (double)tint[0], (double)tint[1],
                (double)tint[2], (double)tint[3], blend, after);
}


static void blend_row(uint8_t *row, const uint8_t *s, unsigned dw, const uint8_t col[4]);

/* ---- (jj) the fused full-target blend group ------------------------------------------
 *
 * The title flip blends one 8.1 MB source into one accumulation surface 16 times: `[copy] flip 20:
 * 01f9bf80 -> 01f88900 row-tex 15x ... rect 0,0-1920,1080` plus one unblended copy, then the present copy
 * (`out/logs/ji3.log`). Each of those draws re-read the source row and the destination row. Consecutive
 * draws with the same destination, dimensions, pitch, source, tint and blend state are therefore held as
 * one group and executed as a single row pass: the source row is read once, `blend_row()` runs the same
 * number of times in the same order, and the destination row is written by the same code it always was,
 * so the result is byte-identical by construction rather than by argument.
 *
 * The group owns its flush. It is flushed by, in order of file:
 *   - `p2_gnm_present_alias()`      `:4989`  the flip is about to read a surface
 *   - `p2_gnm_flip_cost_report()`   `:4772`  the flip ended
 *   - `quad_exec_one()`             `:8043`  any draw into a different target, or after a present
 *   - `quad_exec_one()`             `:8407`  a draw that is not full-target (its pixel loop writes)
 *   - `quad_exec_one()`             `:8424`  before the head margin paints the same target
 *   - the row path itself           `:8622`  the next draw does not match the group
 *   - `compose_identity()`          `:12364` a surface copy outside the draw path writes its target
 * There is no epoch, no key cache and no invalidation: a group exists only between the draw that opened
 * it and the next event that could observe its target, and every such event is one of those calls.
 */
struct p2_blend_group {
    int active;
    uint8_t *dst;
    unsigned dw, dh, dpitch;
    const uint8_t *src;
    float tint[4];
    int blend;
    unsigned reps;
    unsigned long first_draw;
    unsigned long flip;
};
static struct p2_blend_group g_bg;
static unsigned long g_bg_diff_bytes;

/* `P2_GPU_BLEND_FUSE_CHECK=1`: prove the fused row pass equals the unfused one. The destination is
 * snapshotted before the fused write, and a sample of rows is recomputed from that snapshot by calling
 * `blend_row()` `reps` times directly in memory, then compared byte for byte. It prints the differing
 * byte count, so a non-zero result is visible instead of assumed away. */
static unsigned long blend_group_crosscheck(const uint8_t *snap, unsigned dw, unsigned dh, unsigned dpitch,
                                            const uint8_t *src, unsigned reps, const uint8_t col[4])
{
    unsigned long diff = 0;
    unsigned long rows = 0;
    static uint8_t *scratch;
    static unsigned scratch_w;
    if (!snap || !src || !reps)
        return 0;
    if (scratch_w != dw) {
        free(scratch);
        scratch = (uint8_t *)malloc((size_t)dw * 4u);
        scratch_w = scratch ? dw : 0u;
    }
    if (!scratch)
        return 0;
    for (unsigned y = 0; y < dh; y += 89u) {
        memcpy(scratch, snap + (size_t)y * dpitch, (size_t)dw * 4u);
        for (unsigned r = 0; r < reps; r++)
            blend_row(scratch, src + (size_t)y * (size_t)dw * 4u, dw, col);
        const uint8_t *fused = snap + (size_t)y * dpitch;
        for (unsigned i = 0; i < dw * 4u; i++)
            if (fused[i] != scratch[i])
                diff++;
        rows++;
    }
    (void)rows;
    return diff;
}

static void blend_group_flush(void)
{
    if (!g_bg.active)
        return;
    g_bg.active = 0;
    uint8_t col[4] = {(uint8_t)(g_bg.tint[0] * 255.0f), (uint8_t)(g_bg.tint[1] * 255.0f),
                      (uint8_t)(g_bg.tint[2] * 255.0f), (uint8_t)(g_bg.tint[3] * 255.0f)};
    uint8_t *snap = NULL;
    static int check = -1;
    if (check < 0) {
        const char *v = getenv("P2_GPU_BLEND_FUSE_CHECK");
        check = v && v[0] && !(v[0] == '0' && !v[1]);
    }
    if (check && g_bg.reps > 1u) {
        const size_t bytes = (size_t)g_bg.dh * (size_t)g_bg.dpitch;
        snap = (uint8_t *)malloc(bytes);
        if (snap)
            memcpy(snap, g_bg.dst, bytes);
    }
    if (getenv("P2_GPU_COPY_TRACE") && g_bg.reps > 1u)
        fprintf(stderr, "[fuse] draw %lu: %u identical full-target blend(s) applied in one row pass\n",
                g_bg.first_draw, g_bg.reps);
    const double t0 = xform_now_ms();
    quad_full_target_rows(g_bg.dst, g_bg.dw, g_bg.dh, g_bg.dpitch, g_bg.src, g_bg.tint, g_bg.blend,
                          g_bg.reps);
    /* The fused pass runs here, which can be outside `compose_try()`'s own timing region, so it
     * charges the composition clock itself instead of going uncounted (audit finding, (jj)). The
     * per-flip allowance is charged `reps` times, exactly as the unfused draws charged it. */
    g_all_compose_ms += xform_now_ms() - t0;
    g_compose_pixels += (unsigned long)g_bg.dw * (unsigned long)g_bg.dh * (unsigned long)g_bg.reps;
    if (snap) {
        const unsigned long diff = blend_group_crosscheck(snap, g_bg.dw, g_bg.dh, g_bg.dpitch, g_bg.src,
                                                          g_bg.reps, col);
        g_bg_diff_bytes += diff;
        fprintf(stderr,
                "[fusecheck] %u repetition(s), sampled rows: %lu differing byte(s), first flip examined %lu\n",
                g_bg.reps, diff, g_bg.flip);
        free(snap);
    }
}

static int blend_group_matches(uint8_t *dst, unsigned dw, unsigned dh, unsigned dpitch, const uint8_t *src,
                               const float tint[4], int blend)
{
    if (!g_bg.active)
        return 0;
    if (g_bg.dst != dst || g_bg.dw != dw || g_bg.dh != dh || g_bg.dpitch != dpitch ||
        g_bg.src != src || g_bg.blend != blend)
        return 0;
    for (unsigned i = 0; i < 4u; i++)
        if (g_bg.tint[i] != tint[i])
            return 0;
    return 1;
}

static void blend_group_open(uint8_t *dst, unsigned dw, unsigned dh, unsigned dpitch, const uint8_t *src,
                             const float tint[4], int blend, unsigned long draw)
{
    g_bg.active = 1;
    g_bg.dst = dst;
    g_bg.dw = dw;
    g_bg.dh = dh;
    g_bg.dpitch = dpitch;
    g_bg.src = src;
    g_bg.blend = blend;
    for (unsigned i = 0; i < 4u; i++)
        g_bg.tint[i] = tint[i];
    g_bg.reps = 1u;
    g_bg.first_draw = draw;
    g_bg.flip = p2_vo_flips();
}

static void blend_group_extend(void)
{
    g_bg.reps++;
}

/* (jj) One blend of one row: the exact expression the pixel loop has always written, kept as its own
 * routine so the fused pass can call it once per repetition, in order, on the same row. Bit-exactness is
 * structural: the fused path is not a new arithmetic, it is this function called `reps` times with the
 * source row already in cache. */
static void blend_row(uint8_t *row, const uint8_t *s, unsigned dw, const uint8_t col[4])
{
    for (unsigned x = 0; x < dw; x++) {
        uint8_t *o = row + (size_t)x * 4u;
        const uint8_t *t = s ? s + (size_t)x * 4u : col;
        if (t[3] == 255u) {
            memcpy(o, t, 4u);
            continue;
        }
        if (t[3] == 0u)
            continue;
        const float a = (float)t[3] / 255.0f;
        o[0] = (uint8_t)((float)t[0] * a + (float)o[0] * (1.0f - a));
        o[1] = (uint8_t)((float)t[1] * a + (float)o[1] * (1.0f - a));
        o[2] = (uint8_t)((float)t[2] * a + (float)o[2] * (1.0f - a));
        o[3] = (uint8_t)(a * 255.0f + (float)o[3] * (1.0f - a));
    }
}

/* (oe) One row of a constant-tint pass whose tint is not unit: the texel read straight from the 1:1
 * source, multiplied by the tint, clamped, and then written or blended with **the pixel loop's own two
 * expressions** (`combined[k] = tex * cint`, clamped at 1; `combined[3]` is the alpha the blend and the
 * transparent-cut test use). Nothing here is new arithmetic: it is the same expression per pixel with the
 * barycentric interpolation and the edge tests removed, which is what a full-target 1:1 quad makes
 * redundant. `blend` 0 writes `texel * tint` (skipping a texel whose own alpha is not positive, the rule
 * the loop applies to an unblended textured draw); `blend` 1 applies `blend_row()`'s blend to the tinted
 * colour, so a translated fade writes the bytes the loop writes. */
static void row_tint(uint8_t *row, const uint8_t *s, unsigned dw, const float tint[4], int blend)
{
    const float *t = quad_255_tab();
    for (unsigned x = 0; x < dw; x++) {
        const uint8_t *tp = s + (size_t)x * 4u;
        uint8_t *o = row + (size_t)x * 4u;
        float c[4];
        for (unsigned k = 0; k < 4u; k++) {
            c[k] = t[tp[k]] * tint[k];
            if (c[k] > 1.0f)
                c[k] = 1.0f;
        }
        if (!blend) {
            if (!(c[3] > 0.0f))
                continue;
            o[0] = (uint8_t)(c[0] * 255.0f);
            o[1] = (uint8_t)(c[1] * 255.0f);
            o[2] = (uint8_t)(c[2] * 255.0f);
            o[3] = (uint8_t)(c[3] * 255.0f);
            continue;
        }
        const float a = c[3];
        o[0] = (uint8_t)(c[0] * a * 255.0f + (float)o[0] * (1.0f - a));
        o[1] = (uint8_t)(c[1] * a * 255.0f + (float)o[1] * (1.0f - a));
        o[2] = (uint8_t)(c[2] * a * 255.0f + (float)o[2] * (1.0f - a));
        o[3] = (uint8_t)(a * 255.0f + (float)o[3] * (1.0f - a));
    }
}

static void quad_full_target_rows_impl(uint8_t *dst, unsigned dw, unsigned dh, unsigned dpitch,
                                       const uint8_t *src, const float tint[4], int blend,
                                       unsigned reps)
{
    uint8_t col[4] = {(uint8_t)(tint[0] * 255.0f), (uint8_t)(tint[1] * 255.0f),
                      (uint8_t)(tint[2] * 255.0f), (uint8_t)(tint[3] * 255.0f)};
    /* A tint that is not 1 1 1 1 changes what a copy writes, so every shortcut below that copies or
     * elides, and the whole-row `all_opaque` scan, is the unit tint's alone (2026-12-14 (oe)). */
    int unit = 1;
    for (unsigned k = 0; k < 4u && unit; k++)
        if (tint[k] < 0.999999f || tint[k] > 1.000001f)
            unit = 0;

    /* A target whose pitch is its row width is the whole surface in one block: one 8.3 MB memcpy
     * instead of 1080 row calls, which is the same bytes for a target the row loop copies one row
     * at a time anyway. */
    if (unit && src && !blend && dpitch == dw * 4u) {
        p2_copy_bytes(dst, src, (size_t)dw * (size_t)dh * 4u);
        return;
    }
    /* The same for a fill: a target whose pitch is its row width is one block of one colour. */
    if (!src && !blend && dpitch == dw * 4u) {
        const uint32_t c32 = (uint32_t)col[0] | ((uint32_t)col[1] << 8) | ((uint32_t)col[2] << 16) |
                             ((uint32_t)col[3] << 24);
        p2_fill_row(dst, dw * dh, c32);
        return;
    }
    for (unsigned y = 0; y < dh; y++) {
        uint8_t *row = dst + (size_t)y * dpitch;
        const uint8_t *s = src ? src + (size_t)y * (size_t)dw * 4u : NULL;
        if (!blend) {
            if (s) {
                if (unit)
                    p2_copy_bytes(row, s, (size_t)dw * 4u);
                else
                    row_tint(row, s, dw, tint, 0);
            } else {
                /* A fill whose own tint alpha is zero covers nothing: the guest's untextured draws
                 * carry PARAM0 (0,0,0,0) (measured 2026-12-11 (et): draw #2's records read
                 * `tint (0.00,0.00,0.00,0.00)`), and writing that as an opaque black rectangle is
                 * the black box around every front-end sprite. The blended branch already skips
                 * alpha 0 per texel; this is the same rule for the unblended fill.
                 * One store per two pixels, because a full-target fill of 2,073,600 pixels is the
                 * whole page and it runs for every untextured full-target draw (hb). */
                const uint32_t c32 = (uint32_t)col[0] | ((uint32_t)col[1] << 8) |
                                     ((uint32_t)col[2] << 16) | ((uint32_t)col[3] << 24);
                p2_fill_row(row, dw, c32);
            }
            continue;
        }
        /* A row whose texels are all fully opaque is that row, and a row of fully clear texels leaves
         * the target as it is: both are exact, and a UI composite is mostly one or the other with only
         * an antialiased edge row in the loop (measured (bp): the blended full-target copies cost
         * 3.1 ms each, and one of them is the whole step between 47 and 55 flips/s). */
        static int row_scan = -1;
        if (row_scan < 0) {
            const char *v = getenv("P2_GPU_ROW_SCAN");
            row_scan = !(v && v[0] == '0');
        }
        if (!unit) {
            /* A tinted row is not the source row, so neither shortcut above applies. */
            for (unsigned r = 0; r < (reps ? reps : 1u); r++)
                row_tint(row, s, dw, tint, 1);
            continue;
        }
        if (s && row_scan) {
            int all_opaque = 1, all_clear = 1;
            for (unsigned x = 0; x < dw; x++) {
                const uint8_t a = s[(size_t)x * 4u + 3u];
                if (a != 255u)
                    all_opaque = 0;
                if (a != 0u)
                    all_clear = 0;
                if (!all_opaque && !all_clear)
                    break;
            }
            if (all_opaque) {
                p2_copy_bytes(row, s, (size_t)dw * 4u);
                continue;
            }
            if (all_clear)
                continue;
        }
        /* The blend is `blend_row()` called once per repetition, in order, on this row: the source row
         * is read once here and stays in cache across the repetitions, and the target row is read and
         * written by the same code it always was (2026-12-12 (jj)). */
        const unsigned n = reps ? reps : 1u;
        for (unsigned r = 0; r < n; r++)
            blend_row(row, s, dw, col);
    }
}

/* Draws every quad of the draw: a UI batch is one strip carrying many quads (measured (ni)), and
 * drawing only its first four vertices draws one quad across the union of all of them. */
static int quad_exec(unsigned long draw_no, uint8_t *dst, unsigned dw, unsigned dh,
                     unsigned dpitch, const struct xf_image *im, unsigned nverts)
{
    /* One quad per draw, as this port has always drawn. Drawing every quad of a batched strip was
     * tried twice now: (measured (ni)) gave a black frame with one diagonal wedge, and (measured
     * 2026-12-10 (cw)) with `p2_prim_quad_start()`'s two-vertex stride gave **no** content at all —
     * 454 of 454 sampled flips black, 149 flips in 45 s (3.3/s) against 980 before the change — so
     * the strip's own vertex order and stride are still not understood. What that comparison did
     * establish is the shape of the defect: the port's title frame is one quad spanning the union of
     * the batch's rectangles with the union of its UVs, so the atlas page is painted instead of the
     * scene (6,715 distinct colours against the reference title screen's 33,047, logo split, white
     * diagonal across the lower half). `p2_prim_quad_count()` stays pinned by ctest for the pass that
     * works out the order from the vertices themselves. */
    (void)P2_BATCH_MAX_VERTICES;
    /* The draw's own window, from its `VGT_INDX_OFFSET` (2026-12-11 (df)): record 0 of the shared
     * staging buffer holds a full-target quad with UV 0..1, so reading from the head paints the
     * whole page for every draw. */
    const unsigned first0 = quad_draw_first(nverts);
    /* A textured quad that covers the whole target while sampling a surface larger than the target is
     * the atlas page over the screen, not a sprite: UV 0..1 maps the sprite sheet over the target, and
     * the frame is then the sheet's tiles with black gaps. This port does not decode the draw's
     * constant data, which is where the guest keeps the per-sprite rect, so the draw as issued by the
     * guest carries UV 0..1 for all four of its records (measured 2026-12-11 (ez): every such draw is
     * `prim 6 verts 4` with UV `(0,0) (1,0) (0,1) (1,1)`, so it is one quad and there is no batched
     * sub-quad to read either - `p2_prim_quad_count(6,4)` is 1). The draw that can be honoured is the
     * composite, which samples a target-sized surface, and it still paints the frame. Measured
     * 2026-12-11 (ey)/(ez): lit fraction 47.9 % -> 66.1 %, median colours 2,332 -> 2,213, ratio 0.584 ->
     * 0.615, i.e. closer to the reference on both axes. */
    /* Skipping those draws is NOT shipped: it measured lit 47.9 % -> 66.1 % and colours 2,332 -> 2,213 on
     * one 40 s run (2026-12-11 (ey)), but the repeat run at the same commit state presented cleared
     * frames (2026-12-11 (ez): `A frames=120 coloured=46 best=2385 median=1 median_lit=0.0 %`, ratio
     * 0.001). A variant that can clear the frame is not a variant. The draws it would drop are the only
     * writer of the front-end's content, so the frame depends on them until their rect is decoded. */
    (void)0;
    /* Draws 1..48 of a flip: the render target, the sampled surface and the vertex window, which is
     * the set the presented frame is built from (2026-12-11 (ex)). */
    {
        static unsigned told;
        if (draw_no <= 48u && told < 48u) {
            told++;
            fprintf(stderr,
                    "[dd] draw #%lu target %ux%u pitch %u tex %d src %ux%u dfmt %u prim %u verts %u "
                    "first %u indxoff 0x%x\n",
                    draw_no, dw, dh, dpitch, im != NULL, im ? im->width : 0u, im ? im->height : 0u,
                    im ? im->dfmt : 0u, g_xf.uc[0x242u], nverts, first0, g_xf.ctx[0x102u]);
        }
    }
    /* A strip that carries more than one quad is drawn quad by quad. Drawing only the first four
     * records of a batch paints one quad spanning the union of every rectangle in it with the union
     * of their UVs, which is the atlas page over the target instead of the scene (the defect the
     * comment above records). `p2_prim_quad_count`/`p2_prim_quad_start` are the guest's own
     * primitive rule: a triangle list holds `n/4` quads at a stride of four records, a strip or fan
     * `(n-2)/2` quads at a stride of two with four records each. Each quad is drawn with its own
     * four records, so its UVs are its own (2026-12-11 (eq)). */
    /* The union quad is drawn first and kept: it is what covers the target, and a run that drew
     * only the per-quad rectangles presented cleared frames (measured 2026-12-11 (eq): 121 frames,
     * `frame_compare` "A presented only cleared frames"). The per-quad pass then paints each
     * rectangle of the batch over it, so a sprite lands where its own four records say instead of
     * the atlas page's union (2026-12-11 (eq)). */
    int wrote = quad_exec_one(draw_no, dst, dw, dh, dpitch, im, first0, nverts);
    /* The per-quad pass is removed (2026-12-11 (eu)). It was measured twice to present cleared
     * frames -- "A presented only cleared frames", ratio 0.001, 15.1 flips/s -- with both the strip
     * rule and the list rule, and every textured front-end draw measured in (es) is a full-target
     * quad with UV 0..1, so there is no sub-quad to draw. The union quad is the delivered path and
     * nothing depends on a toggle. Re-tried once in (hc) behind `P2_GPU_STRIP_QUADS` with the
     * sub-quads drawn *over* the union: 2,021,848 non-black / 2.50 % black against 2,021,952 / 2.49 %
     * without, because a sub-quad's four records decode to the same 0..1 union. Removed again. */
    return wrote;
}

/* Why the last quad attempt declined, so the route dispatch can name the executor and the predicate
 * instead of printing `refused` with no cause (2026-12-11 (gf)). */
static const char *g_quad_why = "not called";

/* (jd) Paint the margin a layer's own window misses, from the head scaffold's own placement: a
 * full-target quad with UV `0..1` reads texel `(u*aw, v*ah)` at `u = (x+0.5)/dw`, `v = (y+0.5)/dh`,
 * which is the interpolation `quad_texel()` gets for that quad's corners. The four bands are written
 * with the same texel, tint, alpha rule and blend expression as the per-pixel loop, so a pixel here
 * is the byte the whole-target scaffold would have written. Cost is the bands only: the title's
 * left margin is 25 of 1920 columns (measured 2026-12-12 (jc): 0.44 % of the frame, two corner
 * triangles). */
static void paint_head_margin(uint8_t *dst, unsigned dw, unsigned dh, unsigned dpitch,
                              const struct xf_image *im, const float tint[4], int blend)
{
    if (!dst || !im || !dw || !dh)
        return;
    const int idx = compose_atlas_prepare(im);
    if (idx < 0)
        return;
    const uint8_t *atlas = g_atlas[idx].rgba;
    const unsigned aw = g_atlas[idx].w, ah = g_atlas[idx].h;
    if (!atlas || !aw || !ah)
        return;
    unsigned long painted = 0;
    for (unsigned band = 0; band < 4u; band++) {
        int x0 = 0, x1 = (int)dw, y0 = 0, y1 = (int)dh;
        if (band == 0u) {
            x1 = (int)g_head_ml;
        } else if (band == 1u) {
            x0 = (int)(dw - g_head_mr);
        } else if (band == 2u) {
            y1 = (int)g_head_mt;
        } else {
            y0 = (int)(dh - g_head_mb);
        }
        if (x1 <= x0 || y1 <= y0)
            continue;
        for (int y = y0; y < y1; y++) {
            uint8_t *row = dst + (size_t)y * dpitch;
            const float v = ((float)y + 0.5f) / (float)dh;
            for (int x = x0; x < x1; x++) {
                const float u = ((float)x + 0.5f) / (float)dw;
                float tex[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                quad_texel(atlas, aw, ah, u, v, tex);
                if (!p2_texel_writes(1, blend, tex[3]))
                    continue;
                float combined[4];
                p2_tint_times_sample(combined, tex, tint);
                float r = combined[0], g = combined[1], b = combined[2], a = combined[3];
                if (r > 1.0f)
                    r = 1.0f;
                if (g > 1.0f)
                    g = 1.0f;
                if (b > 1.0f)
                    b = 1.0f;
                if (a > 1.0f)
                    a = 1.0f;
                uint8_t *o = row + (size_t)x * 4u;
                if (blend) {
                    o[0] = (uint8_t)(r * a * 255.0f + (float)o[0] * (1.0f - a));
                    o[1] = (uint8_t)(g * a * 255.0f + (float)o[1] * (1.0f - a));
                    o[2] = (uint8_t)(b * a * 255.0f + (float)o[2] * (1.0f - a));
                    o[3] = (uint8_t)(a * 255.0f + (float)o[3] * (1.0f - a));
                } else {
                    o[0] = (uint8_t)(r * 255.0f);
                    o[1] = (uint8_t)(g * 255.0f);
                    o[2] = (uint8_t)(b * 255.0f);
                    o[3] = (uint8_t)(a * 255.0f);
                }
                painted++;
            }
        }
    }
    g_head_margin_pixels += painted;
}

/* ---- row-range parallelism of the per-pixel loop (measured 2026-12-14 (oe2)) ----------------
 *
 * The per-pixel loop is 99.9 % of a title submission and it runs on one thread. Every destination row
 * is a pure function of the same read-only state (the draw's own quad, atlas and tint) and writes only
 * its own pixels, so the target's rows are split into two disjoint contiguous halves: the half that
 * starts at row 0 stays on the thread that reached the loop, the other runs on one persistent worker
 * created once and reused for the life of the process. There is no lock inside the row body and no
 * reduction across rows, and a pixel written by two triangles of the same quad is still written by one
 * thread in its original order, so the split is byte-identical by construction.
 *
 * The re-entered half re-enters the same executor with `t_rows_clip` set, which is what suppresses the
 * row path and the recording/replay gates there: the clipped call may only run the pixel loop. The
 * split is refused while a deferred blend group is open (`g_bg.active`), because the re-entry would
 * flush it and paint into rows the other thread owns.
 */
#define P2_ROW_SPLIT_MIN_PIXELS 131072ull
#define P2_ROWS_WORKERS 2
static _Thread_local int t_rows_clip;
static _Thread_local int t_rows_lo;
static _Thread_local int t_rows_hi;
struct p2_rows_job {
    unsigned long draw_no;
    uint8_t *dst;
    unsigned dw, dh, dpitch, first, nverts;
    const struct xf_image *im;
    int lo, hi;
};
static struct {
    pthread_t th;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int started, want, done, rc;
    struct p2_rows_job job;
} g_rw[P2_ROWS_WORKERS];
static unsigned long g_rows_splits, g_rows_jobs;

static void *p2_rows_worker(void *arg)
{
    const unsigned id = (unsigned)(uintptr_t)arg;
    for (;;) {
        pthread_mutex_lock(&g_rw[id].mu);
        while (!g_rw[id].want)
            pthread_cond_wait(&g_rw[id].cv, &g_rw[id].mu);
        g_rw[id].want = 0;
        const struct p2_rows_job job = g_rw[id].job;
        pthread_mutex_unlock(&g_rw[id].mu);
        t_rows_clip = 1;
        t_rows_lo = job.lo;
        t_rows_hi = job.hi;
        g_rw[id].rc = quad_exec_one(job.draw_no, job.dst, job.dw, job.dh, job.dpitch, job.im,
                                    job.first, job.nverts);
        t_rows_clip = 0;
        t_rows_lo = t_rows_hi = 0;
        pthread_mutex_lock(&g_rw[id].mu);
        g_rw[id].done = 1;
        pthread_cond_signal(&g_rw[id].cv);
        pthread_mutex_unlock(&g_rw[id].mu);
        g_rows_jobs++;
    }
    return NULL;
}

/* `P2_GPU_ROW_SPLIT=0` keeps the single-threaded loop, for the A/B this pass measures. */
static int p2_rows_split_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("P2_GPU_ROW_SPLIT");
        on = !(v && v[0] == '0');
    }
    return on;
}

static int p2_rows_start(unsigned long draw_no, uint8_t *dst, unsigned dw, unsigned dh,
                         unsigned dpitch, const struct xf_image *im, unsigned first,
                         unsigned nverts)
{
    if (!p2_rows_split_on() || dh < P2_ROWS_WORKERS + 1u)
        return 0;
    for (unsigned i = 0; i < P2_ROWS_WORKERS; i++) {
        if (g_rw[i].started)
            continue;
        pthread_mutex_init(&g_rw[i].mu, NULL);
        pthread_cond_init(&g_rw[i].cv, NULL);
        const int rc = pthread_create(&g_rw[i].th, NULL, p2_rows_worker, (void *)(uintptr_t)i);
        if (rc != 0) {
            fprintf(stderr, "[rows] worker %u did not start (%d), so the loop stays as it is\n", i,
                    rc);
            return 0; /* nothing was handed out yet */
        }
        pthread_detach(g_rw[i].th);
        g_rw[i].started = 1;
    }
    const unsigned parts = P2_ROWS_WORKERS + 1u;
    for (unsigned i = 0; i < P2_ROWS_WORKERS; i++) {
        pthread_mutex_lock(&g_rw[i].mu);
        g_rw[i].job.draw_no = draw_no;
        g_rw[i].job.dst = dst;
        g_rw[i].job.dw = dw;
        g_rw[i].job.dh = dh;
        g_rw[i].job.dpitch = dpitch;
        g_rw[i].job.im = im;
        g_rw[i].job.first = first;
        g_rw[i].job.nverts = nverts;
        g_rw[i].job.lo = (int)((unsigned long long)dh * (i + 1u) / parts);
        g_rw[i].job.hi = (int)((unsigned long long)dh * (i + 2u) / parts);
        g_rw[i].done = 0;
        g_rw[i].want = 1;
        pthread_cond_signal(&g_rw[i].cv);
        pthread_mutex_unlock(&g_rw[i].mu);
    }
    t_rows_clip = 1;
    t_rows_lo = 0;
    t_rows_hi = (int)((unsigned long long)dh / parts);
    g_rows_splits++;
    return 1;
}

/* Waits for every worker's range and clears this thread's clip: no row is written once this
 * returns. */
static void p2_rows_join(void)
{
    for (unsigned i = 0; i < P2_ROWS_WORKERS; i++) {
        pthread_mutex_lock(&g_rw[i].mu);
        while (!g_rw[i].done)
            pthread_cond_wait(&g_rw[i].cv, &g_rw[i].mu);
        g_rw[i].done = 0;
        pthread_mutex_unlock(&g_rw[i].mu);
    }
    t_rows_clip = 0;
    t_rows_lo = t_rows_hi = 0;
}

static int quad_exec_one(unsigned long draw_no, uint8_t *dst, unsigned dw, unsigned dh,
                         unsigned dpitch, const struct xf_image *im, unsigned first,
                         unsigned nverts)
{
    /* (jj) Any draw into a different target, or after the flip has moved on, settles the group first:
     * nothing may be deferred past a writer that could touch its target. */
    if (g_bg.active && (dst != g_bg.dst || p2_vo_flips() != g_bg.flip))
        blend_group_flush();
    const int head_margin_pending = g_head_margin_set;
    g_head_margin_set = 0;
    const double ex_t0 = xform_now_ms();
    g_exec_class = "no quad";
    struct p2_quad q;
    float mat[16];
    float uv0 = 0.0f;
    const int textured = im != NULL;
    /* The sampler this draw binds decides whether its texel is a point sample or a bilinear one.
     * Measured (od): every S# of this title reads bilinear, so the port filters (`quad_texel()`). */
    if (textured)
        quad_tex_filter_from_draw();
    /* The UV attribute slot is a property of the draw's attribute table, not of the vertex range, so
     * it is read once and used for every quad of the strip. */
    const int slot = compose_uv_rect_from(first, 4u, &uv0, &uv0, &uv0, &uv0);
    /* A dropped draw has to be visible: the port refuses a draw whose own vertex window does not
     * resolve, and a silent refusal reads as a black frame with no explanation (2026-12-10 (cx)). */
    const int dbg_trace = getenv("P2_GPU_UI_TRACE") != NULL;
    /* The draw's own vertices, not the first four: a triangle list of six records is one quad made of
     * triangles (0,1,2) and (3,4,5), and reading only 0..3 painted a quad the guest never drew. A
     * window whose later records do not resolve falls back to the first four, so a draw that painted
     * before still paints. */
    unsigned nv = sane_nverts(nverts);
    if (nv > 4u && !quad_prepare_from(first, nv, &q, mat, dw, dh)) {
        nv = 4u;
        (void)quad_prepare_from(first, nv, &q, mat, dw, dh);
    } else if (nv <= 4u) {
        (void)quad_prepare_from(first, nv, &q, mat, dw, dh);
    }
    if (!q.ok) {
        g_exec_one_ms = xform_now_ms() - ex_t0;
        static unsigned told;
        if (dbg_trace && told++ < 6u) {
            float m0[16];
            float pv[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            const int have_m = quad_matrix(m0) != 0;
            const int have_v = g_xf_attr_tab != NULL && xf_fetch(g_xf_attr_tab, 0u, first, pv) != 0;
            fprintf(stderr, "[quad] draw #%lu: matrix %s (SH 0x50 %08x %08x, SH 0x54 %08x %08x), vertex"
                            " %s, tab %p\n",
                    draw_no, have_m ? "resolves" : "MISSING", g_xf.sh[0x50], g_xf.sh[0x51],
                    g_xf.sh[0x54], g_xf.sh[0x55], have_v ? "resolves" : "MISSING",
                    (const void *)g_xf_attr_tab);
        }
        if (dbg_trace && told <= 6u)
            fprintf(stderr,
                    "[quad] draw #%lu: no quad from own window [%u,%u) (verts %u, target %ux%u) vport"
                    " 0x10F %g %g %g %g written %d%d%d%d, 0x210F %g %g %g %g written %d%d%d%d\n",
                    draw_no, first, first + nv, nverts, dw, dh, (double)xf_ctx_float(0x10Fu),
                    (double)xf_ctx_float(0x110u), (double)xf_ctx_float(0x111u),
                    (double)xf_ctx_float(0x112u), xf_ctx_written(0x10Fu), xf_ctx_written(0x110u),
                    xf_ctx_written(0x111u), xf_ctx_written(0x112u),
                    (double)xf_ctx_float(0x210Fu), (double)xf_ctx_float(0x2110u),
                    (double)xf_ctx_float(0x2111u), (double)xf_ctx_float(0x2112u),
                    xf_ctx_written(0x210Fu), xf_ctx_written(0x2110u), xf_ctx_written(0x2111u),
                    xf_ctx_written(0x2112u));
        g_quad_why = "no quad from the draw's own vertex window";
        return 0;
    }
    if (textured && !quad_attributes_from(&q, first, q.n, slot)) {
        g_quad_why = "no UV/tint attribute in the draw's own window";
        static unsigned told_uv;
        if (dbg_trace && told_uv++ < 6u)
            fprintf(stderr, "[quad] draw #%lu: no UV/tint in own window [%u,%u) (uv slot %d)\n",
                    draw_no, first, first + q.n, slot);
        return 0;
    }
    /* `P2_GPU_NVERTS_MAX=1`: the widest window the run executes, printed when it grows, so
     * `P2_QUAD_MAX` is chosen from the guest's own lists instead of the first draw traced
     * (2026-12-12 (ja)). Non-acting: it prints and decides nothing. */
    {
        static int census = -1;
        static unsigned widest;
        if (census < 0)
            census = getenv("P2_GPU_NVERTS_MAX") != NULL;
        if (census && q.n > widest) {
            widest = q.n;
            fprintf(stderr,
                    "[nverts] flip %lu draw #%lu: window holds %u record(s) (guest said %u)\n",
                    p2_vo_flips(), draw_no, q.n, nverts);
        }
        /* A window longer than the quad can hold is painted only in part, so say so once per run
         * instead of letting a future wedge be blamed on a route node. */
        static unsigned told_cap;
        if (nverts > q.n && nverts <= P2_BATCH_MAX_VERTICES && told_cap++ < 8u)
            fprintf(stderr,
                    "[nverts] flip %lu draw #%lu: window names %u record(s), the quad holds %u;"
                    " the rest are not painted\n",
                    p2_vo_flips(), draw_no, nverts, q.n);
    }
    /* `P2_GPU_DUMP_DRAW=<n>`: every byte that decides where this one draw lands - its records before
     * and after the transform, their UVs and tints, the viewport and scissor it is drawn with, its
     * blend bit, its target and its source. Added 2026-12-10 (dd) to settle draw #18300. */
    {
        static long dump_draw = -1;
        if (dump_draw < 0) {
            const char *v = getenv("P2_GPU_DUMP_DRAW");
            dump_draw = v ? strtol(v, NULL, 10) : 0;
        }
        if (dump_draw > 0 && draw_no == (unsigned long)dump_draw) {
            fprintf(stderr, "[dump] draw #%lu target %ux%u pitch %u textured %d dfmt %u %ux%u\n",
                    draw_no, dw, dh, dpitch, textured, im ? im->dfmt : 0u, im ? im->width : 0u,
                    im ? im->height : 0u);
            fprintf(stderr, "[dump]   quad %p first %u n %u nv %u\n", (const void *)&q, first, q.n,
                    nv);
            fprintf(stderr, "[dump]   vport 0x10F %g %g %g %g written %d%d%d%d  screen scissor"
                            " 0x00C %08x 0x00D %08x  blend %08x  prim %u verts %u nv %u uvslot %d\n",
                    (double)xf_ctx_float(0x10Fu), (double)xf_ctx_float(0x110u),
                    (double)xf_ctx_float(0x111u), (double)xf_ctx_float(0x112u),
                    xf_ctx_written(0x10Fu), xf_ctx_written(0x110u), xf_ctx_written(0x111u),
                    xf_ctx_written(0x112u), g_xf.ctx[0x00Cu], g_xf.ctx[0x00Du], g_xf.ctx[0x1E0u],
                    g_xf.uc[0x242u], nverts, nv, slot);
            for (unsigned i = 0; i < q.n; i++)
                fprintf(stderr,
                        "[dump]   rec %u raw (%g,%g,%g,%g) px (%.2f,%.2f) uv (%.4f,%.4f) tint"
                        " (%.2f,%.2f,%.2f,%.2f)\n",
                        i, (double)q.raw[i][0], (double)q.raw[i][1], (double)q.raw[i][2],
                        (double)q.raw[i][3], (double)q.x[i], (double)q.y[i], (double)q.u[i],
                        (double)q.v[i], (double)q.c[i][0], (double)q.c[i][1], (double)q.c[i][2],
                        (double)q.c[i][3]);
            fprintf(stderr, "[dump]   bbox (%.1f,%.1f)-(%.1f,%.1f)\n", (double)q.x0, (double)q.y0,
                    (double)q.x1, (double)q.y1);
        }
    }
    if (dbg_trace && im && im->dfmt == 37u) {
        static unsigned told_win;
        if (told_win++ < 8u)
            fprintf(stderr, "[quad] draw #%lu own window [%u,%u): (%.1f,%.1f)-(%.1f,%.1f) uv first"
                            " (%.3f,%.3f)\n",
                    draw_no, first, first + q.n, (double)q.x0, (double)q.y0, (double)q.x1,
                    (double)q.y1, (double)q.u[0], (double)q.v[0]);
    }
    if (textured) {
        /* The coefficient comes from the draw's own pixel program when that program names one
         * (measured (na): the front-end writer multiplies the texel by the program's scalar
         * 1 1 1 1 while its PARAM0 vertex colour is black). */
        float pt[4];
        char how[96];
        if (p2_program_tint(pt, how, sizeof(how))) {
            /* The guest's own vertex colour is the draw's declaration and is now honoured end to
             * end: a front-end sprite carries white (nothing changes), while a *faint* draw - the
             * echo the engine emits beside every glyph and every title cell - carries a lower alpha
             * and finally composites at that strength instead of being forced to 1. The program
             * coefficient still wins where the attribute is the shared head scaffold's opaque
             * black `(0,0,0,1)`, which is the reading the substitution was written for; that draw
             * declares no colour of its own and forcing it would paint the frame black
             * (measured 2026-12-12 (hb)). */
            static int vert_colour_on = -1;
            if (vert_colour_on < 0) {
                const char *e = getenv("P2_GPU_VERT_COLOUR");
                vert_colour_on = !(e && *e == '0');
            }
            for (unsigned i = 0; i < q.n; i++) {
                if (!vert_colour_on || !p2_vertex_colour_wins(q.c[i]))
                    for (unsigned k = 0; k < 4u; k++)
                        q.c[i][k] = pt[k];
            }
            if (!g_quad_sub_quiet)
                fprintf(stderr, "[quad] draw #%lu: tint from the draw's own pixel program: %s\n",
                        draw_no, how);
        }
    }
    if (!textured) {
        /* No UV to read: the tint is the whole colour, so fetch only the colour attribute. */
        for (unsigned i = 0; i < q.n; i++) {
            float c[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            if (xf_fetch(g_xf_attr_tab, 2u, i, c)) {
                for (unsigned k = 0; k < 4u; k++)
                    q.c[i][k] = c[k];
            } else {
                for (unsigned k = 0; k < 4u; k++)
                    q.c[i][k] = 1.0f;
            }
        }
    }
    unsigned aw = 0, ah = 0;
    const uint8_t *atlas = NULL;
    int dbg_same_uv = 0;
    float dbg_u[2] = {0.0f, 0.0f}, dbg_v[2] = {0.0f, 0.0f};
    /* `P2_GPU_SAMPLE_DUMP=1`: the bytes the draw samples, written at the moment of the draw in the
     * same run (measured (nb): the standing mem dump is a fixed-time snapshot taken before the
     * guest uploads, so it read 8 MiB of zeros on a surface the sampler reads colour from). */
    if (textured && getenv("P2_GPU_SAMPLE_DUMP")) {
        static unsigned dumped_atlas;
        if (im->dfmt == 37u && dumped_atlas++ < 3u) {
            const uint8_t *surf = xf_resolve_gcn(
                (uint32_t)im->base_field, xf_texel_bytes(im->dfmt, im->width, im->height));
            if (surf) {
                uint64_t len = 0;
                const uint64_t total = xf_texel_bytes(im->dfmt, im->width, im->height);
                len = total < 4194304ull ? total : 4194304ull;
                char name[128];
                snprintf(name, sizeof(name), "work/memdump/sampled-%llx.bin",
                         (unsigned long long)(uint32_t)im->base_field);
                FILE *fp = fopen(name, "wb");
                if (fp) {
                    fwrite(surf, 1, (size_t)len, fp);
                    fclose(fp);
                }
                unsigned nz = 0;
                for (uint64_t k = 0; k < len; k++)
                    if (surf[k])
                        nz++;
                fprintf(stderr,
                        "[sample-dump] draw #%lu: T# 0x%08x %ux%u dfmt %u tile %u -> host %p, "
                        "first %llu byte(s): %u non-zero, wrote %s\n",
                        draw_no, (unsigned)(uint32_t)im->base_field, im->width, im->height,
                        im->dfmt, im->tile, (const void *)surf,
                        (unsigned long long)len, nz, name);
            }
        }
    }
    if (textured) {
        /* A 10-format source is a colour surface, and every write this port makes into one uses its
         * own linear pitch (the composition writes rows of width*4). Sampling it in that same layout
         * is the consistent reading, and it costs one row stride instead of a whole-surface decode:
         * the decode allocates and walks 8.3 MB per draw, which put the presented frame at 9.3 flips/s
         * when the present copies first ran (measured (nf)). Block-compressed sources (dfmt 37) still
         * go through the decoded atlas. */
        if (im->dfmt == 10u) {
            const uint64_t need = (uint64_t)im->width * (uint64_t)im->height * 4u;
            const uint8_t *surf = xf_resolve_gcn((uint32_t)im->base_field, need);
            if (!surf)
                surf = xf_resolve_gcn((uint32_t)im->base_field, 0x1000u);
            if (surf) {
                aw = im->width;
                ah = im->height;
                atlas = surf;
            }
        }
    }
    if (textured && !atlas) {
        if (getenv("P2_GPU_UI_TRACE") && im->dfmt == 37u) {
            static unsigned told;
            if (told++ < 6u)
                fprintf(stderr, "[ui] quad_exec draw #%lu samples atlas T# %08x %08x %08x %08x\n",
                        draw_no, im->raw[0], im->raw[1], im->raw[2], im->raw[3]);
        }
        const int idx = compose_atlas_prepare(im);
        if (idx < 0) {
            static unsigned told;
            if (idx == -2) {
                if (told++ < 4u)
                    fprintf(stderr,
                            "[quad] draw #%lu: source 0x%llx %ux%u is still being decoded over "
                            "frames; the draw is refused this frame\n",
                            draw_no, (unsigned long long)im->addr, im->width, im->height);
                return 0;
            }
            if (told++ < 4u)
                fprintf(stderr,
                        "[quad] draw #%lu: source 0x%llx %ux%u data_format %u cannot be "
                        "decoded\n",
                        draw_no, (unsigned long long)im->addr, im->width, im->height, im->dfmt);
            return 0;
        }
        aw = g_atlas[idx].w;
        ah = g_atlas[idx].h;
        atlas = g_atlas[idx].rgba;
        /* The decoded atlas as this stage sees it, so a stripe in the picture can be traced to the
         * decode or ruled out of it from the image itself. P2_GPU_SURFACE_DUMP=1, first two atlases. */
        if (getenv("P2_GPU_SURFACE_DUMP") && atlas) {
            /* One dump per distinct texture, not per draw: the counter used to be charged on every
             * draw that sampled a page, so four dumps were four copies of the same 4096 surface and a
             * different page drawn later was never written (measured (fv)). */
            static uint32_t dumped_addr[8];
            static unsigned dumped_atlas;
            int seen = 0;
            const uint32_t this_addr = (uint32_t)im->base_field;
            for (unsigned d = 0; d < dumped_atlas; d++)
                if (dumped_addr[d] == this_addr)
                    seen = 1;
            if (!seen && dumped_atlas < 8u) {
                dumped_addr[dumped_atlas] = this_addr;
                mkdir("work", 0777);
                char path[128];
                snprintf(path, sizeof(path), "work/atlas-%08x-%ux%u.rgba",
                         (unsigned)(uint32_t)im->base_field, aw, ah);
                FILE *fp = fopen(path, "wb");
                if (fp) {
                    fwrite(atlas, 1, (size_t)aw * (size_t)ah * 4u, fp);
                    fclose(fp);
                }
                fprintf(stderr, "[surfacedump] atlas decode 0x%08x %ux%u -> %s\n",
                        (unsigned)(uint32_t)im->base_field, aw, ah, path);
                /* The guest's own bytes for the same texture, so a block layout can be tried on
                 * them offline without a second run. */
                const uint64_t raw_need = xf_texel_bytes(im->dfmt, im->width, im->height);
                const uint8_t *raw = xf_resolve_gcn((uint32_t)im->base_field, raw_need);
                if (raw) {
                    snprintf(path, sizeof(path), "work/atlas-raw-%08x.bin",
                             (unsigned)(uint32_t)im->base_field);
                    FILE *rf = fopen(path, "wb");
                    if (rf) {
                        fwrite(raw, 1, (size_t)raw_need, rf);
                        fclose(rf);
                        fprintf(stderr, "[surfacedump] atlas bytes 0x%08x %llu -> %s\n",
                                (unsigned)(uint32_t)im->base_field,
                                (unsigned long long)raw_need, path);
                    }
                }
                dumped_atlas++;
            }
        }
    }
    int bx0 = (int)floorf(q.x0), by0 = (int)floorf(q.y0);
    int bx1 = (int)ceilf(q.x1), by1 = (int)ceilf(q.y1);
    if (bx0 < 0)
        bx0 = 0;
    if (by0 < 0)
        by0 = 0;
    if (bx1 > (int)dw)
        bx1 = (int)dw;
    if (by1 > (int)dh)
        by1 = (int)dh;
    /* The guest's own clip rectangles, at the addresses the GCN map gives them (see `p2_clip_fold()`):
     * the screen scissor at 0x00C/0x00D, the generic scissor at 0x090/0x091 and the viewport scissor
     * at 0x094/0x095 when 0x2D5 enables it. The draw fans carry triangles outside the sprite they
     * belong to, and the console's clip rectangle is what removes them (measured (nj)). A rectangle
     * the guest never wrote still clips nothing. */
    {
        struct p2_rect clip;
        const int have_clip = p2_draw_clip(&clip);
        if (have_clip == P2_CLIP_EMPTY)
            return 0;
        if (have_clip == P2_CLIP_APPLY) {
            if (bx0 < clip.x0)
                bx0 = clip.x0;
            if (by0 < clip.y0)
                by0 = clip.y0;
            if (bx1 > clip.x1)
                bx1 = clip.x1;
            if (by1 > clip.y1)
                by1 = clip.y1;
        }
    }
    if (bx1 <= bx0 || by1 <= by0)
        return 0;
    /* `P2_GPU_COVER_MAP=<cb>`: record this executed draw's own triangles over that surface before the
     * pixel loop decides whether they paint. The env names the surface in the same 256-byte-unit form
     * the composer resolves, and the map is allocated once its pointer is known. */
    if (cov_active()) {
        cov_tick();
    if (!g_cov) {
        static int cov_cb_read;
        static uint32_t cov_cb;
        static int cov_off;
        if (!cov_cb_read) {
            const char *e = getenv("P2_GPU_COVER_MAP");
            cov_cb = (e && e[0] && !(e[0] == '0' && !e[1])) ? (uint32_t)strtoul(e, NULL, 16) : 0u;
            cov_off = cov_cb == 0u;
            cov_cb_read = 1;
        }
        if (!cov_off) {
            const uint8_t *want = xf_resolve_gcn(cov_cb, (uint64_t)dw * (uint64_t)dh * 4u);
            if (want && want == dst) {
                if (!g_cov) {
                    g_cov = (uint32_t *)calloc((size_t)dw * (size_t)dh, sizeof(*g_cov));
                    g_cov_w = dw;
                    g_cov_h = dh;
                }
                /* The page alternates between two surfaces, and the word resolves to whichever one is
                 * current: a map pinned to the first pointer recorded every other flip, which is the
                 * 1,555,200/0 alternation (measured 2026-12-12 (ie): flips 366 and 367, both fully black,
                 * one "all covered" and one "none covered"). Follow the word. */
                if (g_cov && g_cov_dst != dst) {
                    memset(g_cov, 0, (size_t)g_cov_w * (size_t)g_cov_h * sizeof(*g_cov));
                    g_cov_dst = dst;
                    g_cov_pitch = dpitch;
                    g_cov_flip = p2_vo_flips();
                }
            }
        }
    }
    if (g_cov && dst == g_cov_dst && dw == g_cov_w && dh == g_cov_h) {
        g_cov_draw = (uint32_t)draw_no;
        cov_add(&q, dw, dh);
    }
    }
    /* `P2_GPU_PROBE_REGION=<first draw>`: name the draw whose own triangles take the bottom-left
     * corner of its target from black to painted, i.e. the first writer of what every later copy
     * carries forward (2026-12-10 (dc)). */
    long probe_min = -1;
    if (probe_min < 0) {
        const char *v = getenv("P2_GPU_PROBE_REGION");
        probe_min = v ? strtol(v, NULL, 10) : 0;
    }
    const unsigned long corner_before =
        (probe_min > 0 && draw_no >= (unsigned long)probe_min) ? p2_corner_probe(dst, dw, dh, dpitch)
                                                              : 1ul;
    const int blend = xf_blend_enable(); /* CB_BLEND0_CONTROL bit 30 (shadPS4 regs_color.h) */
    /* A quad that covers the whole target and samples a same-size surface at UV 0..1 without blend
     * is that surface: copy the rows. The barycentric loop costs about 20 ms for 2,073,600 pixels and
     * the composite chain issues several of these per frame (measured (nf): the presented frame at
     * 9.3 flips/s with the decode and the loop on every copy). */
    const int full_target = bx0 == 0 && by0 == 0 && bx1 == (int)dw && by1 == (int)dh;
    /* (jj) A draw that takes the pixel loop writes the same target, so it settles the group first. */
    if (g_bg.active && !full_target)
        blend_group_flush();
    if (textured) {
        static int dump_const = -1;
        if (dump_const < 0)
            dump_const = getenv("P2_GPU_CONST_DUMP") != NULL;
        if (dump_const) {
            if (g_const_watch_left) {
                g_const_watch_left--;
                const uint8_t *p = xf_resolve(g_const_watch, 64u);
                if (p) {
                    float f[4];
                    memcpy(f, p, sizeof f);
                    fprintf(stderr, "[const]   watch 0x%llx at draw #%lu: %g %g %g %g\n",
                            (unsigned long long)g_const_watch, draw_no, (double)f[0],
                            (double)f[1], (double)f[2], (double)f[3]);
                }
            }
            quad_dump_const(draw_no, full_target, full_target && im && im->width > dw);
        }
    }
    /* (jd) The margin this layer's own window misses, painted from the scaffold before the layer's
     * own quad. The bands lie outside the window's geometry, so the two never write the same pixel. */
    if (head_margin_pending && textured) {
        blend_group_flush();
        paint_head_margin(dst, dw, dh, dpitch, im, q.c[0], blend);
    }
    if (full_target) {
        /* A constant tint is what makes the row path exact: the interpolated tint is then the
         * same float on every pixel of the quad. The solid fill's colour is its tint, so it takes
         * the same path with no source. */
        int constant_tint = 1;
        for (unsigned i = 1; i < q.n && constant_tint; i++)
            for (unsigned k = 0; k < 4u; k++)
                if (fabsf(q.c[i][k] - q.c[0][k]) > 1.0e-3f)
                    constant_tint = 0;
        int unit_tint = constant_tint;
        for (unsigned k = 0; k < 4u && unit_tint; k++)
            if (q.c[0][k] < 0.999f || q.c[0][k] > 1.001f)
                unit_tint = 0;
        int same_size_uv = 1;
        if (textured) {
            float umin = 1.0e30f, umax = -1.0e30f, vmin = 1.0e30f, vmax = -1.0e30f;
            for (unsigned i = 0; i < q.n; i++) {
                if (q.u[i] < umin)
                    umin = q.u[i];
                if (q.u[i] > umax)
                    umax = q.u[i];
                if (q.v[i] < vmin)
                    vmin = q.v[i];
                if (q.v[i] > vmax)
                    vmax = q.v[i];
            }
            const float ueps = 1.0f / 1024.0f;
            /* The nearest sample of a full 0..1 UV range over a same-size source is the pixel's
             * own texel, so the row path reads what quad_texel() would. */
            same_size_uv = atlas && aw == dw && ah == dh && umin <= ueps && vmin <= ueps &&
                           umax >= 1.0f - ueps && vmax >= 1.0f - ueps;
            dbg_same_uv = same_size_uv;
            dbg_u[0] = umin, dbg_u[1] = umax, dbg_v[0] = vmin, dbg_v[1] = vmax;
        }
        /* A textured draw with a non-unit tint still needs the multiply per pixel, so it keeps
         * the loop; its tint is the draw's pixel program's, which this frame never sets to
         * anything but 1 (measured (bl): every [quad] line reads 1 1 1 1). */
        /* (jg) Tried and **reverted**: letting a blended constant non-unit tint take the row path (with
         * the tint applied per pixel in the row loop, `quad_full_target_rows_impl()`) measured no gain
         * on the loading phase - 18.6 / 10.7 / 16.8 flips/s against (jf)'s 23-26 - and the run with it
         * presented 54 % black frames and one SIGSEGV (`out/logs/jg4.log`), so it was discarded and the
         * rule is (jf)'s. The three 115-124 ms draws it was written for do not carry the flag set this
         * path decides on: at draw numbers with a `[rowgate]` line every full-target textured draw is
         * already `const 1 same 1 unit 1`, and the expensive ones have no line (added 2026-12-12 (jg)). */
        /* (oe) A full-target 1:1 draw whose tint is constant but **not** unit - the title's fade steps -
         * now takes the row path too. The pixel loop is what refuses it today, and that loop is where
         * this frame's time goes (measured (oe): the per-pixel loop is 99.9 % of the title submission's
         * composition). The tint cannot be dropped from the row pass: `blend_row()` writes the source
         * bytes, while the loop writes `texel * tint` blended with that product's own alpha, so the row
         * pass applies the tint per channel with the loop's own expressions (`blend_row_tint()`), and
         * every elision below (dedupe, present alias, the all-opaque row shortcut) stays restricted to
         * the unit tint it was written for. The non-blended non-unit case is left in the loop: this
         * guest's fades are all blended.
         */
        const int unit_row = !textured || unit_tint;
        const int row_path = constant_tint && same_size_uv && (unit_row || blend) && !t_rows_clip;
        /* `P2_GPU_DRAW_COST` prints which path this draw took, so a flip's cost is attributed to a class
         * of draw instead of to a draw number (2026-12-14 (oe)). */
        g_exec_class = row_path ? (unit_row ? "row" : "row-tint")
                                : (!constant_tint ? "loop(non-const tint)"
                                                  : (!same_size_uv ? "loop(uv)" : "loop(tint, unblended)"));
        /* `P2_GPU_ROW_GATE=1`: the four flags the row path decides on, for every full-target textured
         * draw, so a draw that misses it says which condition refused (added 2026-12-12 (jg)). */
        if (getenv("P2_GPU_ROW_GATE") && textured && full_target && !row_path) {
            static unsigned told_gate;
            if (told_gate++ < 400u)
                fprintf(stderr,
                        "[rowgate] draw #%lu n %u full %d const %d same %d unit %d blend %d tint %.4f"
                        " %.4f %.4f %.4f atlas %ux%u target %ux%u uv %.6f..%.6f x %.6f..%.6f\n",
                        draw_no, q.n, full_target, constant_tint, same_size_uv, unit_tint, blend,
                        (double)q.c[0][0], (double)q.c[0][1], (double)q.c[0][2], (double)q.c[0][3],
                        aw, ah, dw, dh, (double)dbg_u[0], (double)dbg_u[1], (double)dbg_v[0], (double)dbg_v[1]);
            /* Every vertex's tint, so a refusal can be read as "which channel moved" instead of
             * "the tint is not constant": a fade that moves only alpha is a different repair from
             * one that moves a colour channel (added 2026-12-13 (kk)). */
            if (getenv("P2_GPU_ROW_GATE") && textured && full_target && !constant_tint) {
                static unsigned told_tints;
                if (told_tints++ < 40u) {
                    fprintf(stderr, "[rowtint] draw #%lu:", draw_no);
                    for (unsigned i = 0; i < q.n && i < 6u; i++)
                        fprintf(stderr, " %u(%.3f,%.3f,%.3f,%.3f)", i, (double)q.c[i][0],
                                (double)q.c[i][1], (double)q.c[i][2], (double)q.c[i][3]);
                    fprintf(stderr, "\n");
                }
            }
        }
        if (row_path) {
            if (textured && atlas == g_row_last_src && dst == g_row_last_dst)
                g_row_repeats++;
            /* Two consecutive draws that copy the same full-target source into the same target
             * with no blend write the same bytes into every pixel, so the second one is the first
             * one. Only a draw immediately after (draw_no - 1) is skipped: any other draw in
             * between can write either surface, and then the copy is not redundant. Measured (bl):
             * 60 % of the row-path copies repeat the previous copy's pair, at 8.3 MB each. */
            static int dedupe = -1;
            if (dedupe < 0) {
                const char *v = getenv("P2_GPU_COPY_DEDUPE");
                dedupe = !(v && v[0] == '0');
            }
            /* The same licence as the blit exemption below: unblended, or a blended copy of a fully
             * opaque source, writes the source bytes and a repeat of it is the same bytes. */
            const int opaque_src_row =
                textured ? present_source_opaque(atlas, (size_t)aw * (size_t)ah) : 0;
            /* (jh) A copy of the same pair is redundant when neither surface has been written since
             * the earlier copy, not only when it is the immediately previous draw. */
            const uint32_t pair_src = textured ? (uint32_t)im->base_field : 0u;
            const uint32_t pair_dst = (uint32_t)g_xf.ctx[0x318u];
            if (unit_row && dedupe && p2_write_is_idempotent(blend, opaque_src_row) && textured &&
                draw_no > 0ul &&
                ((atlas == g_row_last_src && dst == g_row_last_dst &&
                  g_row_last_draw + 1ul == draw_no) ||
                 pair_repeat_is_exact(pair_src, pair_dst))) {
                /* The draw number moves on from the copy that was kept, so a run of identical
                 * copies skips all but its first one (the first version of this rule left
                 * g_row_last_draw behind and skipped only every other draw). */
                g_row_last_draw = draw_no;
                g_row_skipped++;
                g_quad_row_path++;
                return 1;
            }
            g_row_last_src = textured ? atlas : NULL;
            g_row_last_dst = dst;
            g_row_last_draw = draw_no;
            if (textured)
                pair_repeat_note(pair_src, pair_dst);
            g_row_writes++;
            if (unit_row && textured && !blend &&
                surface_copy_is_noop((uint32_t)im->base_field, (uint32_t)g_xf.ctx[0x318])) {
                g_copy_noops++;
                g_copy_noop_bytes += (unsigned long long)dw * (unsigned long long)dh * 4ull;
                g_quad_row_path++;
                return 1;
            }
            g_row_bytes += (unsigned long)dw * (unsigned long)dh * 4ul;
            const int opaque_src = opaque_src_row;
            /* (jj) Consecutive identical blends of the same surface into the same surface are one row
             * pass: the fused pass reads the source row once and applies the same per-pass arithmetic
             * the same number of times. Absorption is only for a blended textured full-target write; a
             * draw that does not match flushes the group first, and `blend_group_flush()` is called on
             * every path that can observe the target (see the flush list beside it). */
            if (unit_row && blend && textured && atlas) {
                if (blend_group_matches(dst, dw, dh, dpitch, atlas, q.c[0], blend)) {
                    blend_group_extend();
                    g_quad_row_path++;
                    return 1;
                }
                blend_group_flush();
                blend_group_open(dst, dw, dh, dpitch, atlas, q.c[0], blend, draw_no);
                g_quad_row_path++;
                return 1;
            }
            blend_group_flush();
            compose_copy_note(textured ? "row-tex" : "row-fill",
                              textured ? (uint32_t)im->base_field : 0u, (uint32_t)g_xf.ctx[0x318],
                              (size_t)dw * (size_t)dh * 4u, draw_no, blend,
                              (int)(q.c[0][3] * 255.0f + 0.5f), opaque_src, bx0, by0, bx1, by1);
            /* The copy into a flip buffer exists only for the flip to read: when it writes exactly the
             * source bytes, hand the flip the source surface and skip the 8.3 MB write (measured (bp):
             * 3.1 ms per copy, two per flip). */
            /* The trace answers it for this guest: the copy is `blend 0, tint alpha 255`, and without a
             * blend the row path writes the source rows unchanged, so the copy is exact whatever the
             * source's alpha is. With a blend it is exact only when the source is fully opaque. */
            const int exact_copy = unit_row && (!blend || opaque_src);
            const int flip_buf = xform_scanout_of((uint64_t)g_xf.ctx[0x318]);
            if (flip_buf >= 0) {
                if (textured && atlas && exact_copy && aw == dw && ah == dh)
                    g_alias_hit++;
                else if (!textured || !atlas)
                    g_alias_size_mismatch++; /* a solid fill, not a copy of a surface */
                else if (!exact_copy)
                    g_alias_blend_not_opaque++;
                else
                    g_alias_fill++;
            }
            if (textured && atlas && exact_copy && flip_buf >= 0 && flip_buf < 8 &&
                aw == dw && ah == dh && present_alias_on()) {
                p2_gnm_present_alias_set((unsigned)flip_buf, atlas, dw, dh);
                g_copy_noops++;
                g_copy_noop_bytes += (unsigned long long)dw * (unsigned long long)dh * 4ull;
                /* Charged as written, so the allowance selects the same draws as without the alias. */
                g_compose_pixels += (unsigned long)dw * (unsigned long)dh;
                /* 2, not 1: nothing was written into `dst`, the flip reads `atlas` instead. The
                 * caller must keep the alias. Measured 2026-12-12 (gu): this branch set
                 * `g_present_alias[flip_buf]` and `compose_try_inner()` cleared it again one call
                 * later ("the buffer now holds its own bytes"), so the flip and the frame dump both
                 * read a buffer that never received a byte and the presented frame was black while
                 * the source surface held the page. */
                return 2;
            }
            const double t0c = xform_now_ms();
            g_row_draw_no = draw_no;
            quad_full_target_rows(dst, dw, dh, dpitch, textured ? atlas : NULL, q.c[0], blend, 1u);
            /* `P2_GPU_TARGET_SCAN=1`: what this copy just left in the target it wrote, counted through the
             * very pointer the copy used. A zero count here means the rasterizer produced nothing (a
             * degenerate quad, an empty scissor, a zero tint), not that the present path lost it. */
            if (getenv("P2_GPU_TARGET_SCAN")) {
                static int told, told_colour;
                {
                    const int scan = told < 4 || told_colour < 12;
                    if (scan)
                        told++;
                    unsigned long nz = 0, nb = 0;
                    uint32_t distinct_sample[4] = {0, 0, 0, 0};
                    for (unsigned y = 0; y < dh; y += 7u) {
                        const uint8_t *row = dst + (size_t)y * dpitch;
                        for (unsigned x = 0; x < dw; x += 7u) {
                            const uint32_t v = *(const uint32_t *)(const void *)(row + (size_t)x * 4u);
                            if (v)
                                nz++;
                            if (v & 0x00ffffffu)
                                nb++;
                            if (distinct_sample[0] == 0u && v)
                                distinct_sample[0] = v;
                            else if (distinct_sample[0] && distinct_sample[1] == 0u && v != distinct_sample[0])
                                distinct_sample[1] = v;
                        }
                    }
                    if (nb > 0)
                        told_colour++;
                    if (scan)
                    fprintf(stderr,
                            "[tscan] draw %lu %dx%d obj 0x%llx %s: %lu non-zero, %lu non-black of the "
                            "sampled grid, first %08x %08x, src 0x%llx [%08x], tint %.2f %.2f %.2f %.2f, "
                            "blended %d, flip %d\n",
                            draw_no, dw, dh, (unsigned long long)(uintptr_t)dst,
                            textured ? "tex" : "fill", nz, nb, distinct_sample[0],
                            distinct_sample[1],
                            (unsigned long long)(uintptr_t)atlas,
                            atlas ? *(const uint32_t *)(const void *)atlas : 0u,
                            (double)q.c[0][0], (double)q.c[0][1],
                            (double)q.c[0][2], (double)q.c[0][3], blend, flip_buf);
                }
            }
            compose_copy_slow(textured ? "row-tex" : "row-fill", (size_t)dw * (size_t)dh * 4u,
                              xform_now_ms() - t0c, draw_no);
            surface_note((uint32_t)g_xf.ctx[0x318], textured ? (uint32_t)im->base_field : 0u);
            g_compose_ms_in_sec += xform_now_ms() - t0c;
            g_compose_calls++;
            g_compose_pixels += (unsigned long)dw * (unsigned long)dh;
            g_quad_row_path++;
            return 1;
        }
    }
    /* Replay the recorded sampling of a geometry already seen (see the table's note): the texel, the
     * unit-tint multiply, the clamp and the conversion are the recording pass's operations on the same
     * values, so every byte is the one that pass wrote. */
    int ft_record = 0;
    /* Any triangle count takes the replay: the recorded table is per pixel and already hashes
     * `q->n` vertices, and the old `q.n == 4` gate sent the scene's six-vertex triangle lists down
     * the per-pixel barycentric loop on every frame (measured 2026-12-10 (cz): 49.5 flips/s against
     * the 56.8-59.4 band). */
    if (!t_rows_clip && q.n >= 3u && textured && atlas && !blend && full_target &&
        dw * dh <= P2_FT_MAX_PIXELS) {
        int exact_unit = 1;
        for (unsigned i = 0; i < q.n && exact_unit; i++)
            for (unsigned k = 0; k < 4u; k++)
                if (q.c[i][k] != 1.0f)
                    exact_unit = 0;
        if (exact_unit) {
            const uint64_t key = quad_ft_hash(&q, aw, ah, dw, dh);
            const size_t need = (size_t)dw * (size_t)dh;
            if (g_ft_out && g_ft_mask && g_ft_key == key && g_ft_out_cap >= need &&
                g_ft_mask_cap >= need) {
                const double t0f = xform_now_ms();
                for (unsigned y = 0; y < dh; y++) {
                    uint8_t *row = dst + (size_t)y * dpitch;
                    const uint32_t *rec = g_ft_out + (size_t)y * (size_t)dw;
                    const uint8_t *kept = g_ft_mask + (size_t)y * (size_t)dw;
                    unsigned x = 0;
                    while (x < dw && kept[x])
                        x++;
                    if (x == dw) {
                        /* A row the recording pass wrote on every pixel is that row, one copy. */
                        p2_copy_bytes(row, (const uint8_t *)(const void *)rec, (size_t)dw * 4u);
                        continue;
                    }
                    for (; x < dw; x++) {
                        if (!kept[x])
                            continue;
                        memcpy(row + (size_t)x * 4u, rec + x, 4u);
                    }
                }
                g_compose_ms_in_sec += xform_now_ms() - t0f;
                g_compose_calls++;
                g_compose_pixels += (unsigned long)dw * (unsigned long)dh;
                g_quad_loop_path++;
                g_ft_replays++;
                if (getenv("P2_GPU_COPY_TRACE") && g_ft_replays <= 6u)
                    fprintf(stderr,
                            "[copy] replay: draw #%lu copied the recorded pixel table, "
                            "%ux%u in %.2f ms (recorded once)\n",
                            draw_no, dw, dh, xform_now_ms() - t0f);
                return 1;
            }
            if (g_ft_out_cap < need) {
                uint32_t *grown = (uint32_t *)realloc(g_ft_out, need * sizeof *grown);
                if (grown) {
                    g_ft_out = grown;
                    g_ft_out_cap = need;
                } else {
                    g_ft_out_cap = 0;
                }
            }
            if (g_ft_mask_cap < need) {
                uint8_t *grown_m = (uint8_t *)realloc(g_ft_mask, need);
                if (grown_m) {
                    g_ft_mask = grown_m;
                    g_ft_mask_cap = need;
                } else {
                    g_ft_mask_cap = 0;
                }
            }
            if (g_ft_out_cap >= need && g_ft_mask_cap >= need) {
                memset(g_ft_mask, 0, need);
                g_ft_key = key;
                ft_record = 1;
                g_ft_records++;
                if (getenv("P2_GPU_COPY_TRACE"))
                    fprintf(stderr,
                            "[copy] record: draw #%lu n=%u %ux%u key %llx (previous key %llx)\n",
                            draw_no, q.n, dw, dh, (unsigned long long)key,
                            (unsigned long long)g_ft_prev);
                g_ft_prev = key;
            }
        }
    }
    /* Row-range split (see the note beside `t_rows_clip`): only a draw that is about to run the
     * per-pixel loop, never a recording pass, and never while a deferred blend group is open. */
    int rows_split = 0;
    if (!t_rows_clip && !ft_record && !g_bg.active && dw && dh >= 64u &&
        (unsigned long long)dw * (unsigned long long)dh >= P2_ROW_SPLIT_MIN_PIXELS)
        rows_split = p2_rows_start(draw_no, dst, dw, dh, dpitch, im, first, nverts);
    unsigned long written = 0;
    const double t0 = xform_now_ms();
    g_quad_loop_path++;
    /* The draw's triangles, from the primitive type the guest declared for it
     * (`VGT_PRIMITIVE_TYPE`, uconfig 0x242). The values are shadPS4's `AmdGpu::PrimitiveType`
     * (`third_party/refs/shadPS4/src/video_core/amdgpu/regs_vertex.h:11`): 4 triangle list,
     * 5 triangle fan, 6 triangle strip. This used to fan from vertex 0 over the first four records
     * whatever the draw said, which turns a six-vertex triangle list into one quad built from the
     * wrong four vertices - the white wedge across the lower right of the scene frame (2026-12-10
     * (cz)). A strip's odd triangle winds the other way, and the edge test below divides by the
     * triangle's own signed area, so `(i, i+1, i+2)` covers the same pixels whichever way it winds. */
    const unsigned prim = g_xf.uc[0x242u];
    /* A six-record list that names four positions is one quad; see `p2_prim_quad_from_six()`. */
    const int quad_from_six = prim == 4u && p2_prim_quad_from_six(q.x, q.y, q.n);
    for (unsigned tri = 0;; tri++) {
        unsigned ia, ib, ic;
        if (quad_from_six) { /* the quad's own four corners, as two triangles */
            static const unsigned quad_tri[2][3] = {{0u, 1u, 2u}, {1u, 3u, 2u}};
            if (tri >= 2u)
                break;
            ia = quad_tri[tri][0];
            ib = quad_tri[tri][1];
            ic = quad_tri[tri][2];
        } else if (prim == 4u) { /* triangle list: three vertices per triangle */
            ia = tri * 3u;
            ib = ia + 1u;
            ic = ia + 2u;
        } else if (prim == 5u) { /* triangle fan: every triangle shares vertex 0 */
            ia = 0u;
            ib = tri + 1u;
            ic = tri + 2u;
        } else { /* triangle strip, and the default this port has always drawn */
            ia = tri;
            ib = ia + 1u;
            ic = ia + 2u;
        }
        if (ic >= q.n)
            break;
        const unsigned idx[3] = {ia, ib, ic};
        const unsigned long written_at_tri = written;
        const float ax = q.x[ia], ay = q.y[ia], bx = q.x[ib], by = q.y[ib];
        const float cx = q.x[ic], cy = q.y[ic];
        /* `P2_GPU_GEOM=<first draw>`: the guest's fetched corner values beside the corner values the
         * pixel loop indexes, for the named draw and the eight that follow, so the "no transform of
         * its own" claim is a printed pair and not an assertion. Both sides are read from the same
         * `q.x`/`q.y` arrays the loop indexes, and the record itself is printed byte for byte from
         * the vertex window the draw names, so a reader can check all three agree. */
        static long geom_at = -2;
        static int geom_big;
        static unsigned long geom_flip;
        if (geom_at == -2) {
            const char *v = getenv("P2_GPU_GEOM");
            geom_big = v && v[0] == 'b' && v[1] == 'i' && v[2] == 'g';
            geom_at = v ? (geom_big ? 0 : strtol(v, NULL, 10)) : -1;
            const char *f = getenv("P2_GPU_GEOM_FLIP");
            geom_flip = f ? strtoul(f, NULL, 0) : 0ul;
        }
        /* A numeric value names the first draw of a range; the word `size` selects by the quad the
         * guest declared, so the instrument lands on the wordmark draw without a draw-number guess.
         * The word `big` selects every quad with a large own-window bbox from `P2_GPU_GEOM_FLIP`
         * on, so the background layer's geometry can be graded instead of the wordmark's
         * (2026-12-12 (ja)). */
        static long geom_size_draw = -1;
        int geom_here = 0;
        float geom_gw = 0.0f, geom_gh = 0.0f;
        if (geom_at > 0)
            geom_here = (long)draw_no >= geom_at && (long)draw_no < geom_at + 8;
        else if (geom_at == 0 && (long)draw_no == geom_size_draw)
            geom_here = 1; /* the draw selected below, on every one of its triangles */
        else if (geom_at == 0 && tri == 0u) {
            float xlo = q.x[0], xhi = q.x[0], ylo = q.y[0], yhi = q.y[0];
            for (unsigned g = 1; g < q.n; g++) {
                if (q.x[g] < xlo) xlo = q.x[g];
                if (q.x[g] > xhi) xhi = q.x[g];
                if (q.y[g] < ylo) ylo = q.y[g];
                if (q.y[g] > yhi) yhi = q.y[g];
            }
            geom_gw = xhi - xlo;
            geom_gh = yhi - ylo;
            static unsigned geom_printed;
            if (geom_big) {
                geom_here = geom_printed < 8u && p2_vo_flips() >= geom_flip &&
                            geom_gw * geom_gh >= 700000.0f;
            } else {
                geom_here = geom_printed < 8u && geom_gw > 880.0f && geom_gw < 980.0f &&
                            geom_gh > 690.0f && geom_gh < 760.0f;
            }
            if (geom_here) {
                geom_printed++;
                geom_size_draw = (long)draw_no;
            }
        }
        if (geom_here) {
            fprintf(stderr, "[geom] draw #%lu n=%u fetched:", draw_no, q.n);
            for (unsigned g = 0; g < q.n && g < 8u; g++)
                fprintf(stderr, " (%u:%.4f,%.4f)", g, (double)q.x[g], (double)q.y[g]);
            /* The comparison that can fail: the emitted corner minus the corner decoded straight from
             * the draw's own record bytes. A ratio of two reads of the same array is x/x and prints
             * 1.0 for every draw; this subtraction is zero only when the record's value reached the
             * rasteriser unchanged (measured 2026-12-12 (iv), replacing (iu)'s tautology). */
            const unsigned vg = quad_draw_first(q.n);
            xf_vsharp gv;
            float rx = 0.0f, ry = 0.0f;
            int have_rec = 0;
            if (xf_vsharp_at(g_xf_attr_tab, 0u, &gv)) {
                const uint8_t *rc = xf_fetch_record(&gv, vg + ia);
                if (rc) {
                    memcpy(&rx, rc, 4u);
                    memcpy(&ry, rc + 4u, 4u);
                    have_rec = 1;
                }
            }
            fprintf(stderr, "\n[geom] draw #%lu emitted: A(%.4f,%.4f) B(%.4f,%.4f) C(%.4f,%.4f)\n",
                    draw_no, (double)ax, (double)ay, (double)bx, (double)by, (double)cx, (double)cy);
            /* This triangle's own three positions beside its own three UVs: the quad path's second
             * triangle is what the diagonal seam was charged to, so the label is the draw's triangle
             * index, not a loop counter of the print itself (2026-12-12 (iz)). */
            fprintf(stderr,
                    "[tri] flip %lu draw #%lu tri %u: pos (%.1f,%.1f)(%.1f,%.1f)(%.1f,%.1f) uv"
                    " (%.4f,%.4f)(%.4f,%.4f)(%.4f,%.4f) rec %u,%u,%u\n",
                    p2_vo_flips(), draw_no, tri, (double)ax, (double)ay, (double)bx, (double)by,
                    (double)cx, (double)cy, (double)q.u[ia], (double)q.v[ia], (double)q.u[ib],
                    (double)q.v[ib], (double)q.u[ic], (double)q.v[ic], ia, ib, ic);
            if (have_rec)
                fprintf(stderr,
                        "[geom] draw #%lu record vertex %u decodes to (%.4f,%.4f); emitted minus record:"
                        " dx %.6f dy %.6f\n",
                        draw_no, ia, (double)rx, (double)ry, (double)(ax - rx), (double)(ay - ry));
            if (xf_vsharp_at(g_xf_attr_tab, 0u, &gv)) {
                for (unsigned g = 0; g < q.n && g < 8u; g++) {
                    const uint8_t *rec = xf_fetch_record(&gv, vg + g);
                    if (!rec)
                        continue;
                    fprintf(stderr, "[geom] draw #%lu record %u:", draw_no, g);
                    for (unsigned k = 0; k < 16u; k++)
                        fprintf(stderr, " %02x", rec[k]);
                    fprintf(stderr, "\n");
                }
            }
        }
        const float area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
        if (fabsf(area) < 1.0e-6f)
            continue;
        /* Each triangle is walked over its own bounds, not the strip's. A 6-vertex fan is four
         * triangles, and over the union rect every one of them tested all 2,073,600 pixels and threw
         * almost all of them away on the edge test (measured (bp): the per-quad loop was 2.4 s of a
         * 20 s run, and it is the whole of the step between 4 MB and 8 MB of allowance). The bounds
         * are the triangle's own box widened by two texels and clamped to the draw's scissor, so no
         * pixel that the edge test would keep is left out. */
        float tminx = fminf(fminf(ax, bx), cx), tmaxx = fmaxf(fmaxf(ax, bx), cx);
        float tminy = fminf(fminf(ay, by), cy), tmaxy = fmaxf(fmaxf(ay, by), cy);
        /* `P2_GPU_PROBE_REGION=<first draw>`: name every draw whose triangle reaches the bottom-left
         * corner of the target (x 0..700, y 700..1080), from that draw number on, where the scene
         * frame still carries a white triangle none of the sprites explain (2026-12-10 (da)). */
        static long probe_from = -1;
        if (probe_from < 0) {
            const char *v = getenv("P2_GPU_PROBE_REGION");
            probe_from = v ? strtol(v, NULL, 10) : 0;
        }
        if (probe_from > 0 && draw_no >= (unsigned long)probe_from && tmaxx > 0.0f &&
            tminx < 700.0f && tmaxy > 700.0f && tminy < 1082.0f) {
            static unsigned probed;
            if (probed++ < 24u) {
                /* The target's own corner, before and after this triangle: if the corner is already
                 * white before the first triangle that covers it paints, the white is stale content
                 * of a reused surface, not anything a draw wrote this frame. */
                unsigned long long nz0 = 0, nz1 = 0;
                for (int yy = 760; yy < 1080; yy += 40) {
                    const uint8_t *row = dst + (size_t)yy * dpitch;
                    for (int xx = 40; xx < 640; xx += 40)
                        if (row[(size_t)xx * 4u] | row[(size_t)xx * 4u + 1u] | row[(size_t)xx * 4u + 2u])
                            nz0++;
                }
                (void)nz1;
                fprintf(stderr, "[corner] before draw #%lu: %llu of 128 probe pixel(s) non-black\n",
                        draw_no, nz0);
                fprintf(stderr,
                        "[area] draw #%lu tri %u prim %u verts %u textured %d tint %.2f %.2f %.2f"
                        " %.2f tri (%.0f,%.0f) (%.0f,%.0f) (%.0f,%.0f) bbox (%.0f,%.0f)-(%.0f,%.0f)\n",
                        draw_no, tri, prim, q.n, textured, (double)q.c[0][0], (double)q.c[0][1],
                        (double)q.c[0][2], (double)q.c[0][3], (double)ax, (double)ay, (double)bx,
                        (double)by, (double)cx, (double)cy, (double)tminx, (double)tminy,
                        (double)tmaxx, (double)tmaxy);
                for (unsigned i = 0; i < q.n; i++)
                    fprintf(stderr, "[area]   record %u (%.1f,%.1f) uv (%.3f,%.3f)\n", i,
                            (double)q.x[i], (double)q.y[i], (double)q.u[i], (double)q.v[i]);
                fprintf(stderr, "[area]   mat0 %g %g %g %g | mat1 %g %g %g %g\n", (double)mat[0],
                        (double)mat[4], (double)mat[12], (double)mat[13], (double)mat[5],
                        (double)mat[9], (double)mat[14], (double)mat[15]);
            }
        }

        /* A tint all three corners of this triangle share being exactly 1.0f makes the per-pixel
         * interpolation the two adds that multiplying by one already is (`x * 1.0f == x` for every
         * finite x), which is the same value in the same order: no byte moves (2026-12-14 (og)). */
        int unit_tri = 1;
        for (unsigned k = 0; k < 4u && unit_tri; k++)
            if (q.c[ia][k] != 1.0f || q.c[ib][k] != 1.0f || q.c[ic][k] != 1.0f)
                unit_tri = 0;
        int xa = (int)floorf(tminx) - 2, xb = (int)ceilf(tmaxx) + 2;
        int ya = (int)floorf(tminy) - 2, yb = (int)ceilf(tmaxy) + 2;
        if (xa < bx0)
            xa = bx0;
        if (ya < by0)
            ya = by0;
        if (xb > bx1)
            xb = bx1;
        if (yb > by1)
            yb = by1;
        int row_begin = ya, row_end = yb;
        if (t_rows_clip) {
            if (row_begin < t_rows_lo)
                row_begin = t_rows_lo;
            if (row_end > t_rows_hi)
                row_end = t_rows_hi;
        }
        for (int y = row_begin; y < row_end; y++) {
            uint8_t *row = dst + (size_t)y * dpitch;
            const float py = (float)y + 0.5f;
            /* The row's own span, from where the triangle's edges cross this scanline, widened by two
             * texels and clamped to the scissor. A quad's two triangles each cover about half of their
             * shared box, so this halves the pixel evaluations without changing any weight: the span is
             * a superset of the pixels the edge test keeps (measured (br)). */
            float xs[3];
            unsigned nxs = 0;
            for (unsigned e = 0; e < 3u; e++) {
                const float px0 = q.x[idx[e]], py0 = q.y[idx[e]];
                const float px1 = q.x[idx[(e + 1u) % 3u]], py1 = q.y[idx[(e + 1u) % 3u]];
                const int span = (py0 <= py && py1 >= py) || (py1 <= py && py0 >= py);
                if (!span || py0 == py1)
                    continue;
                /* From py0 toward py1. The reversed denominator (`py0 - py1`) mirrored the crossing
                 * about px0, so a quad's second triangle got a row span from its own right edge to a
                 * point outside the quad: draw #15534's triangle 1 kept 2,157 pixels instead of
                 * ~333,000, and the layer beneath showed through along the shared diagonal - the
                 * straight diagonal seam across the title art, the sunburst and the PLAY pill
                 * (measured 2026-12-12 (iz)). */
                const float t = (py - py0) / (py1 - py0);
                xs[nxs++] = px0 + (px1 - px0) * t;
            }
            int row_xa = xa, row_xb = xb;
            if (nxs >= 2u) {
                float lo = xs[0], hi = xs[0];
                for (unsigned e = 1; e < nxs; e++) {
                    if (xs[e] < lo)
                        lo = xs[e];
                    if (xs[e] > hi)
                        hi = xs[e];
                }
                const int lo_i = (int)floorf(lo) - 2, hi_i = (int)ceilf(hi) + 2;
                if (lo_i > row_xa)
                    row_xa = lo_i;
                if (hi_i < row_xb)
                    row_xb = hi_i;
                if (row_xa >= row_xb)
                    continue;
            }
            for (int x = row_xa; x < row_xb; x++) {
                const float px = (float)x + 0.5f;
                /* Every value here is the one the shader's arithmetic produces, in this order. Rewriting
                 * the divides as one reciprocal is 15 % faster on this quad and changes 68 pixels, so it
                 * is not taken: the capture's bytes are the contract (measured (bp)). */
                float w0 = ((bx - px) * (cy - py) - (by - py) * (cx - px)) / area;
                float w1 = ((cx - px) * (ay - py) - (cy - py) * (ax - px)) / area;
                float w2 = 1.0f - w0 - w1;
                const float e = -1.0e-4f;
                if (w0 < e || w1 < e || w2 < e)
                    continue;
                float tex[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                if (textured) {
                    const float u = w0 * q.u[ia] + w1 * q.u[ib] + w2 * q.u[ic];
                    const float v = w0 * q.v[ia] + w1 * q.v[ib] + w2 * q.v[ic];
                    quad_texel(atlas, aw, ah, u, v, tex);
                }
                float cint[4];
                if (unit_tri) {
                    cint[0] = cint[1] = cint[2] = cint[3] = w0 + w1 + w2;
                } else {
                    for (unsigned k = 0; k < 4u; k++)
                        cint[k] = w0 * q.c[ia][k] + w1 * q.c[ib][k] + w2 * q.c[ic][k];
                }
                /* An unblended textured draw does not paint a texel the guest's own texture says
                 * is transparent: the UI draws sample a BC3 page whose alpha is their coverage
                 * (33.5 % of the page is alpha 0), and writing those texels as opaque is what
                 * turned the page's empty area into the frame's white band (2026-12-11 (dg)). */
                /* The two exported stage rules are written out here as their own expressions. They
                 * are non-static functions in this file, so each pixel of a full-target draw paid
                 * two calls that the compiler is not free to inline across the exported symbol; a
                 * full-target fade draw is 2,073,600 pixel evaluations and the calls were a
                 * measurable part of the 90-250 ms it costs (measured 2026-12-13 (lz)). The
                 * expressions are the functions' own - `(blend || !textured || texel alpha > 0)`
                 * and `sample[k] * tint[k]` - so every byte this writes is the byte it wrote before,
                 * and `tests/test_compose_quad.c` still pins the exported definitions. */
                if (textured && !blend && !(tex[3] > 0.0f))
                    continue;
                float combined[4];
                combined[0] = tex[0] * cint[0];
                combined[1] = tex[1] * cint[1];
                combined[2] = tex[2] * cint[2];
                combined[3] = tex[3] * cint[3];
                float r = combined[0], g = combined[1], b = combined[2], a = combined[3];
                if (r > 1.0f)
                    r = 1.0f;
                if (g > 1.0f)
                    g = 1.0f;
                if (b > 1.0f)
                    b = 1.0f;
                if (a > 1.0f)
                    a = 1.0f;
                uint8_t *o = row + (size_t)x * 4u;
                if (blend) {
                    /* An alpha of exactly zero leaves every channel as it stands: the blend below
                     * would store `0 + o * 1.0f` back into the same byte. The pixel is still this
                     * draw's (it is counted, so the budget and the route reports do not move), but
                     * the destination is not touched (2026-12-14 (og)). */
                    if (a == 0.0f) {
                        written++;
                        continue;
                    }
                    o[0] = (uint8_t)(r * a * 255.0f + (float)o[0] * (1.0f - a));
                    o[1] = (uint8_t)(g * a * 255.0f + (float)o[1] * (1.0f - a));
                    o[2] = (uint8_t)(b * a * 255.0f + (float)o[2] * (1.0f - a));
                    o[3] = (uint8_t)(a * 255.0f + (float)o[3] * (1.0f - a));
                } else {
                    o[0] = (uint8_t)(r * 255.0f);
                    o[1] = (uint8_t)(g * 255.0f);
                    o[2] = (uint8_t)(b * 255.0f);
                    o[3] = (uint8_t)(a * 255.0f);
                }
                if (ft_record) {
                    /* The bytes this pass wrote, so a later pass over the same geometry copies them
                     * instead of recomputing them. */
                    memcpy(g_ft_out + (size_t)y * (size_t)dw + (size_t)x, o, 4u);
                    g_ft_mask[(size_t)y * (size_t)dw + (size_t)x] = 1u;
                }
                written++;
            }
        }
        if (geom_here) {
            float wlo = q.x[0], whi = q.x[0], hlo = q.y[0], hhi = q.y[0];
            for (unsigned g = 1; g < q.n; g++) {
                if (q.x[g] < wlo) wlo = q.x[g];
                if (q.x[g] > whi) whi = q.x[g];
                if (q.y[g] < hlo) hlo = q.y[g];
                if (q.y[g] > hhi) hhi = q.y[g];
            }
            const float bw = whi - wlo, bh = hhi - hlo;
            fprintf(stderr,
                    "[wrote] flip %lu draw #%lu tri %u: %lu pixel(s) of this triangle kept"
                    " (own-window bbox %.0fx%.0f = %.0f px, half %.0f)\n",
                    p2_vo_flips(), draw_no, tri, written - written_at_tri, (double)bw, (double)bh,
                    (double)(bw * bh), (double)(bw * bh * 0.5f));
        }
    }
    /* The recording pass is over: its own bytes are what the replay copies, so nothing is built here
     * and the next pass over this geometry uses them directly. */
    {
        const double msq = xform_now_ms() - t0;
        if (getenv("P2_GPU_COPY_TRACE") && msq >= 2.0) {
            static unsigned toldq;
            if (toldq++ < 12u)
                fprintf(stderr,
                        "[copy] slow: per-quad draw #%lu, %dx%d, textured %d, blend %d, "
                        "%lu pixel(s) in %.1f ms (atlas %ux%u uv %.6f..%.6f x %.6f..%.6f, same %d)\n",
                        draw_no, bx1 - bx0, by1 - by0, textured, blend, written, msq, aw, ah,
                        dbg_u[0], dbg_u[1], dbg_v[0], dbg_v[1], dbg_same_uv);
        }
    }
    if (corner_before == 0ul) {
        static unsigned firsts;
        const unsigned long now = p2_corner_probe(dst, dw, dh, dpitch);
        if (now != 0ul && firsts++ < 8u) {
            fprintf(stderr,
                    "[corner] draw #%lu paints it: corner 0 -> %lu of 128 (target %ux%u, textured %d,"
                    " prim %u, verts %u)\n",
                    draw_no, now, dw, dh, textured, g_xf.uc[0x242u], nv);
            fprintf(stderr, "[corner]   dfmt %u %ux%u base 0x%08x  vport %g %g %g %g  screen scissor %08x"
                            " %08x (written %d%d) generic %08x %08x (written %d%d) blend %08x  uvslot %d\n",
                    im ? im->dfmt : 0u, im ? im->width : 0u, im ? im->height : 0u,
                    im ? (unsigned)(uint32_t)im->base_field : 0u, (double)xf_ctx_float(0x10Fu),
                    (double)xf_ctx_float(0x110u), (double)xf_ctx_float(0x111u),
                    (double)xf_ctx_float(0x112u), g_xf.ctx[0x00Cu], g_xf.ctx[0x00Du],
                    xf_ctx_written(0x00Cu), xf_ctx_written(0x00Du), g_xf.ctx[0x090u],
                    g_xf.ctx[0x091u], xf_ctx_written(0x090u), xf_ctx_written(0x091u),
                    g_xf.ctx[0x1E0u], slot);
            for (unsigned i = 0; i < q.n; i++)
                fprintf(stderr,
                        "[corner]   rec %u raw (%g,%g,%g,%g) px (%.2f,%.2f) uv (%.4f,%.4f) tint"
                        " (%.2f,%.2f,%.2f,%.2f)\n",
                        i, (double)q.raw[i][0], (double)q.raw[i][1], (double)q.raw[i][2],
                        (double)q.raw[i][3], (double)q.x[i], (double)q.y[i], (double)q.u[i],
                        (double)q.v[i], (double)q.c[i][0], (double)q.c[i][1], (double)q.c[i][2],
                        (double)q.c[i][3]);
        }
    }
    if (rows_split) {
        p2_rows_join();
        if (!written)
            written = 1ul; /* every kept pixel may sit in the worker's half */
    }
    /* A statistics double, written by both row threads: a lost update changes a printed figure,
     * never a pixel (g_compose_pixels below is the counter the budget reads, and it is atomic). */
    g_compose_ms_in_sec += xform_now_ms() - t0;
    if (getenv("P2_GPU_UI_TRACE") && (uint32_t)g_xf.ctx[0x318] == 0x01fc7680u) {
        static unsigned told_flip;
        if (told_flip++ < 6u) {
            unsigned long nz = 0;
            for (int y = by0; y < by1; y += 16) {
                const uint8_t *row = dst + (size_t)y * dpitch;
                for (int x = bx0; x < bx1; x++)
                    if (row[(size_t)x * 4u] | row[(size_t)x * 4u + 1u] | row[(size_t)x * 4u + 2u])
                        nz++;
            }
            fprintf(stderr,
                    "[ui] flip-target draw #%lu: cb 0x%08x dst %p %ux%u written %lu, %lu non-black "
                    "on every 16th row, source T# 0x%08x\n",
                    draw_no, (unsigned)g_xf.ctx[0x318], (const void *)dst, dw, dh, written, nz,
                    im ? (unsigned)(uint32_t)im->base_field : 0u);
        }
    }
    if (getenv("P2_GPU_UI_TRACE") && textured && im->dfmt == 37u) {
        static unsigned told_atlas;
        if (told_atlas++ < 6u) {
            unsigned long nz = 0;
            for (int y = by0; y < by1; y += 16) {
                const uint8_t *row = dst + (size_t)y * dpitch;
                for (int x = bx0; x < bx1; x++)
                    if (row[(size_t)x * 4u] | row[(size_t)x * 4u + 1u] | row[(size_t)x * 4u + 2u])
                        nz++;
            }
            fprintf(stderr,
                    "[ui] quad_exec draw #%lu wrote %lu pixel(s) into a %ux%u target, %lu non-black "
                    "on every 16th row (tint %g %g %g %g)\n",
                    draw_no, written, dw, dh, nz, (double)q.c[0][0], (double)q.c[0][1],
                    (double)q.c[0][2], (double)q.c[0][3]);
        }
    }
    static unsigned told, told_tex;
    if (told++ < 8u)
        fprintf(stderr,
                "[quad] draw #%lu: quad (%.1f,%.1f)-(%.1f,%.1f) uv slot %d, tint %.3f %.3f %.3f "
                "%.3f, blend %d, source 0x%llx %ux%u, %lu pixel(s) written\n",
                draw_no, (double)q.x0, (double)q.y0, (double)q.x1, (double)q.y1, slot,
                (double)q.c[0][0], (double)q.c[0][1], (double)q.c[0][2], (double)q.c[0][3], blend,
                textured ? (unsigned long long)im->addr : 0ull, aw, ah, written);
    /* The detail dump also runs for the first two textured draws, which is where the picture would
     * be: the fills were already understood and used the earlier budget (measured (mt): draws #1..#3
     * took the detail block and the first textured draw got none). */
    /* The first draws that sample the uploaded texture, which is where the picture's colour can
     * come from (measured (mv): 49,154 of 150,000 draws sample 0x01e61380). */
    static unsigned told_pic;
    const int pic = textured && ((uint32_t)im->base_field == 0x01e61380u ||
                               (uint32_t)im->base_field == 0x01e71380u) && told_pic++ < 4u;
    if (told <= 2u || (textured && told_tex++ < 2u) || pic) {
        fprintf(stderr, "[quad] draw #%lu: matrix", draw_no);
        for (unsigned k = 0; k < 16u; k++)
            fprintf(stderr, " %g", (double)mat[k]);
        fprintf(stderr, "\n[quad] draw #%lu: vertex 0 = %g %g %g %g, uv %g %g\n", draw_no,
                (double)q.raw[0][0], (double)q.raw[0][1], (double)q.raw[0][2],
                (double)q.raw[0][3], (double)q.u[0], (double)q.v[0]);
        /* The viewport the corners went through, with the raw register words beside it, so the
         * transform can be checked against what the guest actually wrote (measured (mt): the
         * vertices at 0x1fb9f8000 are a full 1920x1080 quad with UV 0..1, so a 4-pixel bbox can only
         * come from here). */
        if (textured) {
            /* The guest reuses one staging vertex buffer, so the bytes read at flip 100 are the last
             * frame's. They are dumped here, at the draw, to see what this draw's own vertices are. */
            xf_vsharp vs;
            if (xf_vsharp_at(g_xf_attr_tab, 0u, &vs) && vs.base) {
                const uint8_t *b = xf_resolve(vs.base, 512u);
                if (b) {
                    char path[128];
                    mkdir("work", 0777);
                    mkdir("work/memdump", 0777);
                    snprintf(path, sizeof(path), "work/memdump/draw%lu.bin", draw_no);
                    FILE *f = fopen(path, "wb");
                    if (f) {
                        fwrite(b, 1, 512u, f);
                        fclose(f);
                        fprintf(stderr, "[quad] draw #%lu: vertices -> %s, uv corners", draw_no,
                                path);
                        for (unsigned i = 0; i < q.n && i < 4u; i++)
                            fprintf(stderr, " (%g,%g)", (double)q.u[i], (double)q.v[i]);
                        fprintf(stderr, "\n");
                    }
                }
            }
        }
        fprintf(stderr, "[quad] draw #%lu: vport x %g %g y %g %g (ctx %08x %08x %08x %08x)\n",
                draw_no, (double)xf_ctx_float(0x10Fu), (double)xf_ctx_float(0x110u),
                (double)xf_ctx_float(0x111u), (double)xf_ctx_float(0x112u), g_xf.ctx[0x10F],
                g_xf.ctx[0x110], g_xf.ctx[0x111], g_xf.ctx[0x112]);
        quad_dump_attrs(draw_no);
    }
    if (written)
        __atomic_fetch_add(&g_compose_calls, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_compose_pixels, written, __ATOMIC_RELAXED);
    return written != 0ul || rows_split != 0;
}

/* ---- the atlas watch: when does the atlas stop being filler? ------------- *
 * Pass mw proved the two BC3 atlases the UI draws sample hold only repeating filler (0xaaaaaaaa
 * groups) and that our decode is not the cause. The question left is *when* the guest writes real
 * content, so the range is sampled every 200 draws and the count of dwords outside the filler set is
 * printed whenever it changes, with the draw number and flip. Off unless P2_GPU_ATLAS_WATCH is set. */
static void atlas_watch(void)
{
    static const char *gate;
    static int inited;
    static unsigned long last[6] = {~0ul, ~0ul, ~0ul, ~0ul, ~0ul, ~0ul};
    if (!inited) {
        gate = getenv("P2_GPU_ATLAS_WATCH");
        inited = 1;
    }
    if (!gate || gate[0] != '1')
        return;
    static const uint32_t bases[2] = {0x1e61380u, 0x1e71380u};
    static const uint32_t offs[3] = {0u, 0x10000u, 0x40000u};
    for (unsigned i = 0; i < 2u; i++)
    for (unsigned k = 0; k < 3u; k++) {
        const uint8_t *b = xf_resolve_gcn(bases[i] + offs[k] / 256u, 0x10000u);
        if (!b)
            continue;
        unsigned long odd = 0;
        for (unsigned d = 0; d < 0x4000u; d++) {
            uint32_t w;
            memcpy(&w, b + (size_t)d * 4u, 4u);
            if (w != 0u && w != 0xFFFFFFFFu && w != 0xAAAAAAAAu)
                odd++;
        }
        if (odd != last[i * 3u + k]) {
            last[i * 3u + k] = odd;
            fprintf(stderr, "[atlas] draw %lu flip %lu: 0x%08x+0x%x structured dwords %lu of 16384,"
                            " first %08x %08x %08x %08x\n",
                    g_xf.draws, p2_vo_flips(), (uint32_t)bases[i] << 8, offs[k], odd,
                    b[0] | (b[1] << 8) | (b[2] << 16) | ((uint32_t)b[3] << 24),
                    b[4] | (b[5] << 8) | (b[6] << 16) | ((uint32_t)b[7] << 24),
                    b[8] | (b[9] << 8) | (b[10] << 16) | ((uint32_t)b[11] << 24),
                    b[12] | (b[13] << 8) | (b[14] << 16) | ((uint32_t)b[15] << 24));
        }
    }
}

/* The guest's own rule for a whole-surface draw: it is an identity copy only when the surface the
 * draw samples is the surface it renders into. Read from the draw's own T# base and CB_COLOR0_BASE
 * words, never assumed (pass na). */
int p2_tint_times_sample(float out[4], const float sample[4], const float tint[4]);
/* The stage's colour rule, in one place so a test can pin it: the sampled texel times the draw's
 * own tint, channel by channel. Pass na. */
int p2_tint_times_sample(float out[4], const float sample[4], const float tint[4])
{
    for (unsigned k = 0; k < 4u; k++)
        out[k] = sample[k] * tint[k];
    return 1;
}

int p2_same_surface(uint32_t tex_base, uint32_t color_base);
int p2_same_surface(uint32_t tex_base, uint32_t color_base)
{
    return tex_base == color_base;
}

/* The route a whole-surface draw takes, in one place so a test pins it: 1 is the identity copy, 2 is
 * the sampler, 0 is a fill. It is an identity copy only when the draw samples the surface it renders
 * into (T# base against CB_COLOR0_BASE, the guest's own words); every other full-coverage draw is a
 * blit through the sampler with its own tint (measured (my)/(mz)/(nd): the composite chain is exactly
 * these full-surface blits, 0x1f88900 <- 0x1f9bf80 and back). */
int p2_compose_route(uint32_t tex_base, uint32_t color_base, int covers, int have_uv, float u0,
                     float v0, float u1, float v1)
{
    const int kind = p2_compose_copy_kind(covers, have_uv, u0, v0, u1, v1);
    if (kind == 1 && !p2_same_surface(tex_base, color_base))
        return 2;
    return kind;
}

/* The surfaces this stage has executed a draw into, by host address. The guest's own clears write
 * (0,0,0), which is indistinguishable from untouched memory by a byte probe, so the only honest
 * record that a surface was written is the write itself. */
static uintptr_t g_written[64];
static unsigned g_written_n;

/* Counts every paint this stage completes, in any route. A full-target fill of one colour is
 * redundant when nothing has painted since the last one of the same colour into the same target, and
 * that is what this counter answers: the target-name ring below cannot, because it stops recording
 * a surface after the first write (measured 2026-12-12 (hb): the band family issues the same white
 * full-target fill many times in one flip, 8.3 MB each). */
static unsigned long g_paint_seq;

void p2_target_note(const void *p);
void p2_target_note(const void *p)
{
    g_paint_seq++;
    if (!p)
        return;
    for (unsigned i = 0; i < g_written_n; i++)
        if (g_written[i] == (uintptr_t)p)
            return;
    if (g_written_n < 64u)
        g_written[g_written_n++] = (uintptr_t)p;
}

int p2_target_was_written(const void *p);
int p2_target_was_written(const void *p)
{
    if (!p)
        return 0;
    for (unsigned i = 0; i < g_written_n; i++)
        if (g_written[i] == (uintptr_t)p)
            return 1;
    return 0;
}

/* Every write this stage makes into a registered flip buffer, in draw order. The question the
 * present chain left open (ne): the present copy samples colour (measured: 3,914 non-black on the
 * sampled rows) yet the flip dumps 0, so some later write into the same buffer erases it. The ring
 * answers that with the guest's own draw numbers instead of a guess, and it prints in the same
 * stream as the flip line, so the order is the log's order. Behind P2_GPU_UI_TRACE. */
void p2_flip_write_note(unsigned long draw_no, int kind, const uint8_t *dst, unsigned w,
                        unsigned h, unsigned pitch);
void p2_flip_write_note(unsigned long draw_no, int kind, const uint8_t *dst, unsigned w,
                        unsigned h, unsigned pitch)
{
    if (!getenv("P2_GPU_UI_TRACE") || !dst || !w || !h)
        return;
    unsigned long non_black = 0;
    for (unsigned y = 0; y < h; y += 16u) {
        const uint8_t *row = dst + (size_t)y * pitch;
        for (unsigned x = 0; x < w; x += 1u)
            if (row[(size_t)x * 4u] | row[(size_t)x * 4u + 1u] | row[(size_t)x * 4u + 2u])
                non_black++;
    }
    static unsigned told;
    if (told++ < 120u)
        fprintf(stderr,
                "[flipw] draw #%lu: kind %d wrote the flip buffer, %lu non-black on every 16th "
                "row\n",
                draw_no, kind, non_black);
}

/* The two forms a colour-target word is resolved in.
 *
 * `CB_COLOR0_BASE` on this hardware is a 256-byte unit: the guest's word 0x1f9bf80 names
 * 0x1f9bf8000. This runtime stores the memory mapping tag (the high bits of a GPU address) apart
 * from the descriptor word, so the correct address is the word shifted left by 8 with the tag
 * restored. The raw word also resolves, but to a different, still-mapped address, which is why a
 * surface written through the wrong form stays zero while the draw reports a target: measured
 * 2026-12-10 (cc), the fill layer at 0xf9bf8000 held 262,144 non-zero bytes through the restored
 * form while the composite at 0xf8890000 held 0 of 1 MiB through the raw form.
 *
 * `form` 0 is the 256-byte unit with the tag restored (tried first), `form` 1 is the word as given
 * (kept as a fallback, because a descriptor that really is a full 32-bit address would otherwise
 * stop resolving). The shift is done in 64 bits, so a word whose shifted value passes 4 GiB keeps
 * its high bits instead of wrapping. */
uint64_t p2_compose_target_addr(uint32_t cb, uint32_t map_tag, int form);
uint64_t p2_compose_target_addr(uint32_t cb, uint32_t map_tag, int form)
{
    if (form == 1)
        return (uint64_t)cb;
    return ((uint64_t)cb << 8) | (uint64_t)map_tag;
}

/* The (target, texture) pair inventory behind `P2_GPU_COMPOSE_STATS`.
 *
 * Returns 1 when the pair is new and records it; 0 when it was already recorded; 1 (recorded or
 * not) when the table is full, so a caller never reports the same pair twice and never writes past
 * the end. Keys are packed into 64 bits so two words compare as one. Exported and covered by
 * tests/test_compose_quad.c: the inventory is what says whether any draw samples an atlas, so the
 * rule must not be able to hide a pair.
 */
int p2_compose_pair_new(uint32_t *pairs, unsigned *count, unsigned cap, uint32_t cb, uint32_t src);
int p2_compose_pair_new(uint32_t *pairs, unsigned *count, unsigned cap, uint32_t cb, uint32_t src)
{
    if (!pairs || !count || cap == 0u)
        return 0;
    for (unsigned i = 0; i < *count; i++)
        if (pairs[i * 2u] == cb && pairs[i * 2u + 1u] == src)
            return 0;
    if (*count >= cap)
        return 0;
    pairs[*count * 2u] = cb;
    pairs[*count * 2u + 1u] = src;
    (*count)++;
    return 1;
}

/* `P2_SURF_TRACE=<ms>`: the stream-order record of one presented frame's writers.
 *
 * The question this answers is which draw writes the surface the present samples, and in what
 * order, so a covering relationship is read from the guest's own stream instead of inferred from a
 * handful of probe lines. Every draw this runtime composes is recorded (its index, target, source,
 * UV rect, quad in surface pixels and the guest's blend enable bit); when the draw that copies into
 * a flip buffer runs, the recorded draws that name *its source word* are printed in stream order,
 * beside the last texture draw and the last whole-source draw of the same frame. Nothing here
 * assumes a surface address, a draw index or a layer: the writer set is whatever the present copy's
 * own T# word names (2026-12-11 (fh)). */
struct surf_rec {
    unsigned long draw_no;
    uint32_t cb;
    uint32_t ts;
    unsigned nverts;
    int wrote; /* 0 when the runtime did not compose this draw, which is itself a writer question */
    uint32_t blend;
    int have_uv;
    float u0, v0, u1, v1;
    int have_quad;
    float x0, y0, x1, y1;
    uint32_t ps[16]; /* the pixel stage's SGPR window, s0..s15, as the draw saw it */
    unsigned long submit; /* which submission the draw was decoded in, so a frame's order is visible */
    float pos[6][4];     /* the first six vertex positions, as the guest's attribute table holds them */
    int npos;
    int vport_subst;     /* 1 when quad_prepare_from() replaced the guest's viewport with the target's */
    unsigned vwin;       /* which register window the viewport came from (0x10f or 0x210f) */
    int route;           /* p2_compose_route(): 1 identity copy, 2 sampler, 0 fill */
    uint32_t vpraw[4];   /* the four viewport words the decode read, before any substitution */
    uint32_t vs[16];     /* the vertex stage's SGPR window, SH 0x4c..0x5b, as the draw saw it */
    uint32_t mraw[16];   /* the 64 bytes at the descriptor SH 0x54 binds, before any follow */
    float mat[16];       /* the transform the decode actually used */
    unsigned mrecords, mformat; /* SH 0x54's own record count and data format */
    uint64_t mbase;      /* SH 0x54's own base */
    uint32_t indxoff;    /* VGT_INDX_OFFSET (ctx 0x102): the guest's base vertex for this draw */
    int ps_sample;       /* the pixel program samples an image at all */
    unsigned ps_srsrc;   /* the SGPR window its IMAGE_SAMPLE names, in four-register units */
    unsigned ps_ssamp;   /* and its sampler window */
    uint32_t ps_res[4];  /* the resource descriptor at that window, as the program asks for it */
    uint32_t ps_ud[16];  /* the pixel stage's user data s0..s15 as they stand at this draw */
    uint8_t it;          /* the draw packet's own opcode, which says whether it is indexed */
    uint32_t icount;     /* the count word the packet carried */
    uint64_t vbase;      /* the position descriptor's own base, the buffer the window indexes */
    unsigned vnrec;      /* its record count, so a window outside it is readable as that */
    float posw[6][4];    /* position at the guest's own window, whatever the decode chose */
    float uvw[6][4];     /* attribute 1 at the guest's own window */
    unsigned wf;         /* the vertex the decode read geometry from */
    int mat_nested;      /* 1 when a descriptor nested in that window supplied the transform */
    int mat_implausible; /* 1 when that window does not read as a transform at all */
    uint32_t sc[2];  /* the guest's scissor words, as xform_scanout_of()/compose_state_clips() read them */
    float vp[4];     /* the guest's viewport, the same four registers */
};
#define SURF_RING 4096u
static struct surf_rec g_surf_ring[SURF_RING];
static unsigned g_surf_used;
static unsigned g_surf_next;
static int g_surf_printed;

/* `P2_TEX_PROV=<hex word>`: every draw of the whole run whose `CB_COLOR0_BASE` names that word.
 * The question a frame-local window cannot answer is whether a sampled texture is ever rendered at
 * all, so the count runs from the first decode to the timeout report (2026-12-11 (fi)). */
static uint32_t g_texprov_word;
static int g_texprov_armed;
static unsigned long g_texprov_hits, g_texprov_first_draw, g_texprov_last_draw, g_texprov_first_flip;
/* Every other colour target in the same 1 MiB region as the watched word, with its draw count: a
 * surface the write side names by a different base than the sampler reads shows up here, which is
 * what an exact-word count cannot tell apart from "nothing writes it" (2026-12-11 (fm)). */
#define TEXPROV_NEAR 16u
static uint32_t g_texprov_near[TEXPROV_NEAR];
static unsigned long g_texprov_near_n[TEXPROV_NEAR];
static unsigned g_texprov_near_used;

void p2_gnm_texprov_note(uint32_t cb, unsigned long draw_no);
void p2_gnm_texprov_note(uint32_t cb, unsigned long draw_no)
{
    if (!g_texprov_armed) {
        const char *e = getenv("P2_TEX_PROV");
        g_texprov_armed = 1;
        g_texprov_word = (e && e[0]) ? (uint32_t)strtoul(e, NULL, 16) : 0u;
    }
    if (!g_texprov_word)
        return;
    if (cb != g_texprov_word) {
        if ((cb >> 20) != (g_texprov_word >> 20))
            return;
        for (unsigned k = 0; k < g_texprov_near_used; k++)
            if (g_texprov_near[k] == cb) {
                g_texprov_near_n[k]++;
                return;
            }
        if (g_texprov_near_used < TEXPROV_NEAR) {
            g_texprov_near[g_texprov_near_used] = cb;
            g_texprov_near_n[g_texprov_near_used] = 1;
            g_texprov_near_used++;
        }
        return;
    }
    if (!g_texprov_hits) {
        g_texprov_first_draw = draw_no;
        g_texprov_first_flip = p2_vo_flips();
    }
    if (g_texprov_hits < 5ul)
        fprintf(stderr, "[texprov] draw #%lu flip %lu names 0x%08x as its target\n", draw_no,
                p2_vo_flips(), cb);
    g_texprov_hits++;
    g_texprov_last_draw = draw_no;
}

void p2_gnm_texprov_report(void);
void p2_gnm_texprov_report(void)
{
    if (!g_texprov_word)
        return;
    fprintf(stderr,
            "[texprov] 0x%08x as a colour target over the whole run: %lu draw(s), first #%lu at flip"
            " %lu%s\n",
            g_texprov_word, g_texprov_hits, g_texprov_first_draw, g_texprov_first_flip,
            g_texprov_hits ? "" : " (nothing ever renders into it)");
    if (g_texprov_hits)
        fprintf(stderr, "[texprov] last such draw #%lu\n", g_texprov_last_draw);
    /* The same read-only dump the present path offers, taken again where the run ends: a target the
     * present path has already cleared still shows what the frame's own draws left in it, and that
     * is the difference between "the composite is empty" and "the composite is full but not shown"
     * (2026-12-11 (fq)). */
    {
        const char *ppm = getenv("P2_TARGET_PPM");
        if (ppm && ppm[0])
            target_ppm_dump(ppm, 1920u, 1080u);
    }
    fprintf(stderr, "[texprov] other colour targets in the same 1 MiB region (0x%02x..):",
            g_texprov_word >> 20);
    if (!g_texprov_near_used)
        fprintf(stderr, " none");
    for (unsigned k = 0; k < g_texprov_near_used; k++)
        fprintf(stderr, " 0x%08x x%lu", g_texprov_near[k], g_texprov_near_n[k]);
    fprintf(stderr, "\n");
}

static void surf_trace_record(unsigned long draw_no, unsigned nverts, int wrote)
{
    if (!getenv("P2_SURF_TRACE") || g_surf_printed)
        return;
    struct surf_rec r;
    memset(&r, 0, sizeof(r));
    r.draw_no = draw_no;
    r.wrote = wrote;
    r.submit = g_submit_done_calls;
    r.cb = (uint32_t)g_xf.ctx[0x318];
    r.ts = (uint32_t)g_xf.sh[0x10];
    r.nverts = sane_nverts(nverts);
    r.blend = xf_blend_enable(); /* CB_BLEND0_CONTROL bit 30, the bit the fill path reads */
    for (unsigned i = 0; i < 16u; i++)
        r.ps[i] = g_xf.sh[0x0c + i];
    for (unsigned v = 0; v < 6u; v++)
        if (xf_fetch(g_xf_attr_tab, 0, v, r.pos[v]))
            r.npos = (int)v + 1;
    r.sc[0] = g_xf.ctx[0x00Cu];
    r.sc[1] = g_xf.ctx[0x00Du];
    r.vp[0] = xf_ctx_float(0x10Fu);
    r.vp[1] = xf_ctx_float(0x110u);
    r.vp[2] = xf_ctx_float(0x111u);
    r.vp[3] = xf_ctx_float(0x112u);
    const unsigned wf = quad_draw_first(nverts);
    r.have_uv = compose_uv_rect_from(wf, nverts, &r.u0, &r.v0, &r.u1, &r.v1) >= 0;
    unsigned sw = 0, sh = 0, sp = 0;
    struct p2_quad q;
    float m[16];
    memset(&q, 0, sizeof(q));
    r.indxoff = g_xf.ctx[0x102u];
    {
        uint64_t psaddr = 0;
        const uint8_t *code = xform_program(0x08u, &psaddr);
        struct xf_psinfo ps;
        if (code) {
            xf_ps_decode(code, 0x400u, &ps);
            r.ps_sample = ps.sample;
            r.ps_srsrc = ps.srsrc;
            r.ps_ssamp = ps.ssamp;
            const unsigned k = (ps.srsrc & 0x1Fu) * 4u;
            if (k + 3u < 16u)
                for (unsigned j = 0; j < 4u; j++)
                    r.ps_res[j] = g_xf.sh[0x0c + k + j];
        }
    }
    for (unsigned j = 0; j < 16u; j++)
        r.ps_ud[j] = g_xf.sh[0x0c + j];
    r.it = (uint8_t)g_xf_it;
    r.icount = g_xf_icount;
    r.wf = wf;
    {
        xf_vsharp vs0;
        if (xf_vsharp_at(g_xf_attr_tab, 0u, &vs0)) {
            r.vbase = vs0.base;
            r.vnrec = vs0.nrec;
        }
    }
    for (unsigned v = 0; v < 6u; v++) {
        const unsigned at = p2_vertex_window_first(r.indxoff) + v;
        if (!xf_fetch(g_xf_attr_tab, 0u, at, r.posw[v]))
            break;
        (void)xf_fetch(g_xf_attr_tab, 1u, at, r.uvw[v]);
    }
    r.vpraw[0] = g_xf.ctx[0x10Fu];
    r.vpraw[1] = g_xf.ctx[0x110u];
    r.vpraw[2] = g_xf.ctx[0x111u];
    r.vpraw[3] = g_xf.ctx[0x112u];
    for (unsigned i = 0; i < 16u; i++)
        r.vs[i] = g_xf.sh[0x4cu + i];
    {
        /* The transform descriptor the decode reads: `xf_read_sharp()` on SH 0x54, the register
         * (fa)/(fe) record as the one this engine writes for the draw's matrix. */
        const xf_sharp d = xf_read_sharp(&g_xf.sh[0x54]);
        r.mbase = d.base;
        r.mrecords = d.num_records;
        r.mformat = d.format;
        const uint8_t *mb = d.base ? xf_resolve(d.base, 64u) : NULL;
        if (mb)
            memcpy(r.mraw, mb, 64u);
    }
    if (p2_vo_surface(&sw, &sh, &sp) == 0 && sw && sh &&
        quad_prepare_from(wf, nverts, &q, m, sw, sh)) {
        r.have_quad = 1;
        r.mat_nested = g_prep_mat_nested;
        r.mat_implausible = g_prep_mat_implausible;
        memcpy(r.mat, m, sizeof(r.mat));
        r.x0 = q.x0; r.y0 = q.y0; r.x1 = q.x1; r.y1 = q.y1;
        r.vport_subst = g_prep_vport_subst;
        r.vwin = g_prep_vwin;
        r.route = p2_compose_route((uint32_t)g_xf.sh[0x10], (uint32_t)g_xf.ctx[0x318],
                                   p2_compose_quad_covers(q.x, q.y, q.n, sw, sh), r.have_uv, r.u0,
                                   r.v0, r.u1, r.v1);
    }
    g_surf_ring[g_surf_next] = r;
    g_surf_next = (g_surf_next + 1u) % SURF_RING;
    if (g_surf_used < SURF_RING)
        g_surf_used++;

    /* `P2_HEAD_WATCH=1`: arm a write watch on records 0..5 of the position buffer the head readers
     * index, so the guest store that fills them reports its own instruction. That is the question
     * (fk) left open: per-frame guest writes make the head per-draw data, and no write at all during
     * the rest of the run makes it a template (2026-12-11 (fl)). The watch is the same facility the
     * `P2_UI_WATCH` path uses (`p2_watch_write_range()`, boot.c). */
    {
        static int head_armed;
        if (!head_armed && getenv("P2_HEAD_WATCH") && r.wf == 0u && r.vbase) {
            xf_vsharp vs0;
            unsigned stride = 16u;
            if (xf_vsharp_at(g_xf_attr_tab, 0u, &vs0))
                stride = vs0.stride ? vs0.stride : 16u;
            const uint8_t *hp = xf_resolve(r.vbase, (uint64_t)stride * 6u);
            if (hp && p2_watch_write_range((uintptr_t)hp, (uint64_t)stride * 6u, "vertex-head"))
                head_armed = 1;
        }
    }
}

static int surf_rec_is_surface(const struct surf_rec *r)
{
    for (unsigned i = 0; i < g_surf_used; i++)
        if (g_surf_ring[i].cb == r->ts)
            return 1;
    return 0;
}

/* P2_TARGET_PPM=<hex base>[,<hex base>...] writes each named colour target, as it stands at the
 * present, to work/target-<base>.ppm. Read-only: it resolves the target in guest memory and copies
 * bytes out, and changes nothing in the run. It exists because "which buffer holds the picture"
 * cannot be answered from draw counts alone, and a PPM needs no encoder to be exact. */
static void target_ppm_dump(const char *list, unsigned w, unsigned h)
{
    const size_t bytes = (size_t)w * (size_t)h * 4u;
    const char *p = list;
    while (p && *p) {
        uint32_t base = (uint32_t)strtoul(p, (char **)&p, 16);
        if (*p == ',')
            p++;
        if (base == 0u)
            continue;
        /* The same address rule the compose path writes with: a colour-target word is in 256-byte
         * units and takes the mapping tag, and reading the raw word instead resolves somewhere else
         * and reports an all-zero surface (measured 2026-12-10 (cc)). */
        const uint64_t tagged = p2_compose_target_addr(base, xf_map_tag(), 0);
        const uint8_t *px = (const uint8_t *)(uintptr_t)xf_resolve(tagged, bytes);
        const char *how = "256-byte-unit form with the mapping tag";
        if (!px) {
            px = xf_resolve_gcn((uint32_t)tagged, bytes);
            how = "256-byte-unit form, untagged";
        }
        if (!px) {
            px = xf_resolve_gcn(base, bytes);
            how = "as given";
        }
        if (!px) {
            fprintf(stderr, "[target] 0x%08x: does not resolve to guest memory\n", base);
            continue;
        }
        char path[160];
        snprintf(path, sizeof(path), "work/target-%08x.ppm", base);
        FILE *f = fopen(path, "wb");
        if (!f) {
            fprintf(stderr, "[target] 0x%08x: cannot write %s\n", base, path);
            continue;
        }
        fprintf(f, "P6\n%u %u\n255\n", w, h);
        unsigned long lit = 0, distinct_probe = 0;
        for (size_t i = 0; i < (size_t)w * h; i++) {
            const uint8_t *q = px + i * 4u;
            fputc(q[0], f);
            fputc(q[1], f);
            fputc(q[2], f);
            if (q[0] || q[1] || q[2])
                lit++;
        }
        fclose(f);
        fprintf(stderr, "[target] 0x%08x: wrote %s (%ux%u, %lu non-black of %zu, at 0x%llx, %s)\n",
                base, path, w, h, lit, (size_t)w * h, (unsigned long long)tagged, how);
        distinct_probe++;
        (void)distinct_probe;
    }
}

static void surf_trace_present(unsigned long present_no, uint32_t src_word, unsigned src_w,
                               unsigned src_h)
{
    const char *env = getenv("P2_SURF_TRACE");
    if (!env || g_surf_printed)
        return;
    /* Armed by draw index, not by a clock: the host clock and the guest's own loading pace are not
     * the same thing, and a time arm printed the frame the guest had at 6 s, not the one after the
     * load (measured (fh): `P2_SURF_TRACE=6000` answered for draw #8, still pre-load). */
    const double arm = env[0] ? strtod(env, NULL) : 1000.0;
    if ((double)present_no < arm || !g_surf_used)
        return;
    g_surf_printed = 1;
    const char *ppm = getenv("P2_TARGET_PPM");
    if (ppm && ppm[0])
        target_ppm_dump(ppm, src_w, src_h);
    /* P2_FLIP_PPM=1: the presenting buffer's own bytes, through the same registration the flip
     * reads, with no present alias applied. This is the guest's own output for that buffer, so a
     * difference between this file and the presented PNG is the alias, not the guest. */
    if (getenv("P2_FLIP_PPM")) {
        const int buf = xform_scanout_of(src_word);
        uint64_t reg = 0;
        if (buf < 0 || p2_vo_buffer_address(buf, &reg) != 0 || !reg) {
            fprintf(stderr, "[target] present source 0x%08x is not a registered flip buffer\n",
                    src_word);
        } else {
            const uint8_t *px = (const uint8_t *)(uintptr_t)reg;
            FILE *f = fopen("work/flip-own.ppm", "wb");
            unsigned long lit = 0;
            if (f) {
                fprintf(f, "P6\n%u %u\n255\n", src_w, src_h);
                for (size_t i = 0; i < (size_t)src_w * src_h; i++) {
                    const uint8_t *q = px + i * 4u;
                    fputc(q[0], f);
                    fputc(q[1], f);
                    fputc(q[2], f);
                    if (q[0] || q[1] || q[2])
                        lit++;
                }
                fclose(f);
                fprintf(stderr, "[target] flip buffer %d own bytes: work/flip-own.ppm, %lu non-black"
                                " of %zu (present alias %s)\n",
                        buf, lit, (size_t)src_w * src_h,
                        g_present_alias[buf] ? "set" : "clear");
            }
        }
    }
    unsigned writers = 0;
    for (unsigned i = 0; i < g_surf_used; i++)
        if (g_surf_ring[i].cb == src_word)
            writers++;
    /* How many draws of the frame read the head (vertex 0) instead of their own window: the head is
     * one shared full-target scaffold, so this count is how much of the frame is that scaffold. */
    {
        unsigned at_head = 0;
        for (unsigned i = 0; i < g_surf_used; i++)
            if (g_surf_ring[i].wf == 0u)
                at_head++;
        fprintf(stderr, "[surf] of %u recorded draw(s), %u read the buffer head (vertex 0)\n",
                g_surf_used, at_head);
        /* Whether the head is per-draw geometry or one shared scaffold: print the head's own first
         * two positions for four of the draws that read it. A scaffold reads the same for all. */
        unsigned shown_head = 0;
        for (unsigned i = 0; i < g_surf_used && shown_head < 4u; i++) {
            const struct surf_rec *r = &g_surf_ring[i];
            if (r->wf != 0u)
                continue;
            shown_head++;
            fprintf(stderr, "[surf] head reader #%lu: head positions (%.1f,%.1f) (%.1f,%.1f), uv"
                            " (%.4f,%.4f) window 0x%x\n",
                    r->draw_no, (double)r->pos[0][0], (double)r->pos[0][1], (double)r->pos[3][0],
                    (double)r->pos[3][1], (double)r->uvw[0][0], (double)r->uvw[0][1], r->indxoff);
        }
    }
    if (g_surf_used) {
        const struct surf_rec *last = &g_surf_ring[g_surf_used - 1u];
        fprintf(stderr, "[surf] the draw before the present is #%lu cb 0x%08x <- 0x%08x %s\n",
                last->draw_no, last->cb, last->ts, last->wrote ? "composed" : "SKIPPED");
    }
    fprintf(stderr,
            "[surf] frame: present draw #%lu copies 0x%08x (%ux%u) into a flip buffer; %u draw(s) in"
            " this frame write 0x%08x, in stream order:\n",
            present_no, src_word, src_w, src_h, writers, src_word);
    /* Every target in the frame, with how many draws name it: the page draw's own texture has to
     * appear here if this frame rendered it, and its absence is a measurement, not a guess. */
    {
        uint32_t cbw[16];
        unsigned cbn[16], ncb = 0;
        for (unsigned i = 0; i < g_surf_used; i++) {
            unsigned k = 0;
            for (; k < ncb; k++)
                if (cbw[k] == g_surf_ring[i].cb)
                    break;
            if (k == ncb && ncb < 16u) {
                cbw[ncb] = g_surf_ring[i].cb;
                cbn[ncb] = 0;
                ncb++;
            }
            if (k < 16u && k < ncb)
                cbn[k]++;
        }
        fprintf(stderr, "[surf] targets in this frame:");
        for (unsigned k = 0; k < ncb; k++)
            fprintf(stderr, " 0x%08x x%u", cbw[k], cbn[k]);
        fprintf(stderr, "\n");
    }
    /* The last writers are the ones that decide the picture, so the record shows those in stream
     * order (up to twelve), not the first twelve. */
    unsigned idx[12], nidx = 0;
    for (unsigned i = 0; i < g_surf_used; i++)
        if (g_surf_ring[i].cb == src_word) {
            if (nidx < 12u)
                idx[nidx++] = i;
            else {
                for (unsigned k = 1; k < 12u; k++)
                    idx[k - 1u] = idx[k];
                idx[11] = i;
            }
        }
    for (unsigned j = 0; j < nidx; j++) {
        const unsigned i = idx[j];
        const struct surf_rec *r = &g_surf_ring[i];
        fprintf(stderr,
                "[surf] #%lu cb 0x%08x <- %s 0x%08x uv %s(%.4f,%.4f)-(%.4f,%.4f) quad %s(%.0f,%.0f)-"
                "(%.0f,%.0f) blend %u nverts %u it 0x%02x %s\n",
                r->draw_no, r->cb,
                r->ts == 0u ? "colour" : (surf_rec_is_surface(r) ? "surface" : "texture"), r->ts,
                r->have_uv ? "" : "MISSING ", (double)r->u0, (double)r->v0, (double)r->u1,
                (double)r->v1, r->have_quad ? "" : "MISSING ", r->have_quad ? (double)r->x0 : 0.0,
                r->have_quad ? (double)r->y0 : 0.0, r->have_quad ? (double)r->x1 : 0.0,
                r->have_quad ? (double)r->y1 : 0.0, r->blend, r->nverts, g_xf_it,
                r->wrote ? "composed" : "SKIPPED");
        fprintf(stderr,
                "[surf] #%lu submission %lu route %d viewport %s from 0x%03x (raw %08x %08x %08x"
                " %08x)%s\n",
                r->draw_no, r->submit, r->route, r->vport_subst ? "SUBSTITUTED" : "as the guest wrote",
                r->vwin, r->vpraw[0], r->vpraw[1], r->vpraw[2], r->vpraw[3],
                r->wrote ? "" : " (not composed)");
        fprintf(stderr, "[surf] #%lu scissor %08x %08x viewport %g %g %g %g\n", r->draw_no, r->sc[0],
                r->sc[1], (double)r->vp[0], (double)r->vp[1], (double)r->vp[2], (double)r->vp[3]);
    }
    /* The two comparisons the record has to carry: the last draw that samples a texture with a quad
     * smaller than the surface (a sprite), and the last draw that takes the whole source (the page
     * quad). Printed whatever their target is, so a sprite that never reaches the presented surface
     * is visible as such. */
    for (int which = 0; which < 2; which++) {
        const struct surf_rec *pick = NULL;
        for (unsigned i = 0; i < g_surf_used; i++) {
            const struct surf_rec *r = &g_surf_ring[i];
            if (!r->have_uv || !r->have_quad || !r->ts || surf_rec_is_surface(r))
                continue;
            const int whole = r->u0 == 0.0f && r->v0 == 0.0f && r->u1 >= 0.999f && r->v1 >= 0.999f;
            const int small = (r->x1 - r->x0) < 1900.0f && (r->y1 - r->y0) < 1060.0f;
            if ((which == 0 && small) || (which == 1 && whole))
                pick = r;
        }
        if (!pick)
            continue;
        fprintf(stderr,
                "[surf] %s draw #%lu: cb 0x%08x <- texture 0x%08x uv (%.4f,%.4f)-(%.4f,%.4f) quad"
                " (%.0f,%.0f)-(%.0f,%.0f) blend %u nverts %u%s\n",
                which == 0 ? "sprite" : "page", pick->draw_no, pick->cb, pick->ts, (double)pick->u0,
                (double)pick->v0, (double)pick->u1, (double)pick->v1, (double)pick->x0,
                (double)pick->y0, (double)pick->x1, (double)pick->y1, pick->blend, pick->nverts,
                pick->cb == src_word ? " (writes the presented surface)" : " (writes another surface)");
        fprintf(stderr,
                "[surf] %s draw #%lu PS descriptors: s0..s3 {%08x %08x %08x %08x} s4..s7 {%08x %08x"
                " %08x %08x} s8..s11 {%08x %08x %08x %08x} s12..s15 {%08x %08x %08x %08x}\n",
                which == 0 ? "sprite" : "page", pick->draw_no, pick->ps[0], pick->ps[1], pick->ps[2],
                pick->ps[3], pick->ps[4], pick->ps[5], pick->ps[6], pick->ps[7], pick->ps[8],
                pick->ps[9], pick->ps[10], pick->ps[11], pick->ps[12], pick->ps[13], pick->ps[14],
                pick->ps[15]);
        /* The state that decides whether the pixels survive: the guest's own scissor and viewport,
         * the target's format word, and the size the runtime reads for the sampled texture. */
        struct xf_image tx;
        memset(&tx, 0, sizeof(tx));
        tx = xf_image_decode(&pick->ps[4]);
        fprintf(stderr,
                "[surf] %s draw #%lu scissor %08x %08x viewport %g %g %g %g CB_INFO %08x texture %ux%u"
                " dfmt %u base 0x%08x\n",
                which == 0 ? "sprite" : "page", pick->draw_no, pick->sc[0], pick->sc[1],
                (double)pick->vp[0], (double)pick->vp[1], (double)pick->vp[2], (double)pick->vp[3],
                g_xf.ctx[0x31C], tx.width, tx.height, tx.dfmt, (unsigned)tx.base_field);
        /* Provenance: route 1/2/0, and whether the quad's viewport is the guest's own numbers or a
         * substitution this runtime made. A substituted viewport turns a unit quad into a
         * full-target quad, so the difference decides whether the cover is the guest's or ours. */
        fprintf(stderr,
                "[surf] %s draw #%lu route %d viewport %s from 0x%03x raw %08x %08x %08x %08x, quad"
                " %s\n",
                which == 0 ? "sprite" : "page", pick->draw_no, pick->route,
                pick->vport_subst ? "SUBSTITUTED" : "as the guest wrote", pick->vwin, pick->vpraw[0],
                pick->vpraw[1], pick->vpraw[2], pick->vpraw[3],
                pick->have_quad ? "decoded from the guest's attributes" : "NOT DECODED");
        /* What can make a draw write nothing on the guest's own hardware: the colour write mask
         * (`CB_TARGET_MASK`, 0x08e, MRT0 in bits[3:0]) and the colour-control mode (0x08c). Both
         * are state registers, not guesses, and this runtime reads neither for a textured draw. */
        fprintf(stderr, "[surf] %s draw #%lu CB_TARGET_MASK 0x%08x (MRT0 0x%x), CB_COLOR_CONTROL"
                        " 0x%08x\n",
                which == 0 ? "sprite" : "page", pick->draw_no, g_xf.ctx[0x08e],
                g_xf.ctx[0x08e] & 0xFu, g_xf.ctx[0x08c]);
        /* Every attribute slot's own UV numbers for the same six vertices: if a slot other than the
         * one the rect was read from holds a sub-rect, the slot choice is the fault, and if all of
         * them hold 0..1 the guest's own data says the whole page. */
        /* Where the geometry was read: VGT_INDX_OFFSET, the guest's base vertex, and the vertex the
         * decode actually used. The head of this engine's staging buffer is the same full-target
         * quad for every draw, so a draw read at the head is read at somebody else's vertices. */
        fprintf(stderr, "[surf] %s draw #%lu geometry window: VGT_INDX_OFFSET (ctx 0x102) 0x%x, read"
                        " from vertex %u of %u, position V# base 0x%llx records %u, packet op 0x%02x count"
                        " word %u\n",
                which == 0 ? "sprite" : "page", pick->draw_no, pick->indxoff, pick->wf,
                pick->nverts, (unsigned long long)pick->vbase, pick->vnrec, pick->it, pick->icount);
        /* The bound program word's own decode, beside the port's T# word (`sh[0x10]`). This is the
         * trampoline, NOT the program body: for the page draw it reports `sample no`, which says
         * nothing yet about whether the body samples an image (2026-12-11 (fm); gating on this flag
         * blacked the capture, so it is reported and never acted on). */
        fprintf(stderr, "[surf] %s draw #%lu bound program word: sample %s srsrc %u ssamp %u"
                        " descriptor {%08x %08x %08x %08x}, port T# 0x%08x\n",
                which == 0 ? "sprite" : "page", pick->draw_no, pick->ps_sample ? "yes" : "no",
                pick->ps_srsrc, pick->ps_ssamp, pick->ps_res[0], pick->ps_res[1], pick->ps_res[2],
                pick->ps_res[3], pick->ts);
        /* The pixel stage's user data (s0..s15 at SH 0x0c:0x2b), as the draw leaves them. The
         * descriptor the bound word names is folded from these, so a window that reads zero says
         * the port never saw the guest write it (2026-12-11 (fm)). */
        fprintf(stderr, "[surf] %s draw #%lu PS user data:", which == 0 ? "sprite" : "page",
                pick->draw_no);
        for (unsigned i = 0; i < 16u; i++)
            fprintf(stderr, " %08x", pick->ps_ud[i]);
        fprintf(stderr, "\n");
        fprintf(stderr, "[surf] %s draw #%lu vertices at the guest's window %u:",
                which == 0 ? "sprite" : "page", pick->draw_no,
                p2_vertex_window_first(pick->indxoff));
        for (unsigned v = 0; v < 6u; v++)
            fprintf(stderr, " (%.1f,%.1f|%.4f,%.4f)", (double)pick->posw[v][0],
                    (double)pick->posw[v][1], (double)pick->uvw[v][0], (double)pick->uvw[v][1]);
        fprintf(stderr, "\n");
        fprintf(stderr, "[surf] %s draw #%lu VS user data SH 0x4c..0x5b:",
                which == 0 ? "sprite" : "page", pick->draw_no);
        for (unsigned i = 0; i < 16u; i++)
            fprintf(stderr, " %08x", pick->vs[i]);
        fprintf(stderr, "\n[surf] %s draw #%lu SH 0x54 descriptor: base 0x%llx records %u format %u ->",
                which == 0 ? "sprite" : "page", pick->draw_no, (unsigned long long)pick->mbase,
                pick->mrecords, pick->mformat);
        for (unsigned i = 0; i < 16u; i++)
            fprintf(stderr, " %08x", pick->mraw[i]);
        fprintf(stderr, "\n[surf] %s draw #%lu transform (%s):", which == 0 ? "sprite" : "page",
                pick->draw_no,
                pick->mat_nested ? "from the descriptor nested in that window"
                                 : (pick->mat_implausible ? "THE WINDOW IS NOT A TRANSFORM"
                                                          : "the guest's own window"));
        for (unsigned i = 0; i < 16u; i++)
            fprintf(stderr, " %g", (double)pick->mat[i]);
        fprintf(stderr, "\n");
        /* The arithmetic that turns the guest's vertex into a pixel, for vertices 0 and 3: the same
         * attribute bytes must land small for one draw and full-target for the other, and this line
         * is where that difference is either in the matrix or not. */
        for (int v = 0; v < pick->npos && v < 6; v += 3) {
            const float *p = pick->pos[v];
            const float *m2 = pick->mat;
            const float cx = m2[0] * p[0] + m2[4] * p[1] + m2[8] * p[2] + m2[12] * p[3];
            const float cy = m2[1] * p[0] + m2[5] * p[1] + m2[9] * p[2] + m2[13] * p[3];
            const float xs2 = (float)xf_ctx_float(0x10Fu), xo2 = (float)xf_ctx_float(0x110u);
            const float ys2 = (float)xf_ctx_float(0x111u), yo2 = (float)xf_ctx_float(0x112u);
            fprintf(stderr,
                    "[surf] %s draw #%lu v%d raw (%.1f,%.1f,%.3f,%.1f) -> clip (%.6f,%.6f) -> px"
                    " (%.1f,%.1f)\n",
                    which == 0 ? "sprite" : "page", pick->draw_no, v, (double)p[0], (double)p[1],
                    (double)p[2], (double)p[3], (double)cx, (double)cy, (double)(cx * xs2 + xo2),
                    (double)(cy * ys2 + yo2));
        }
        for (unsigned slot = 1u; slot < 4u; slot++) {
            fprintf(stderr, "[surf] %s draw #%lu attr%u uv:", which == 0 ? "sprite" : "page",
                    pick->draw_no, slot);
            for (int v = 0; v < pick->npos && v < 6; v++) {
                float f[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                if (!xf_fetch(g_xf_attr_tab, slot, (unsigned)v, f)) {
                    fprintf(stderr, " -");
                    continue;
                }
                fprintf(stderr, " (%.4f,%.4f)", (double)f[0], (double)f[1]);
            }
            fprintf(stderr, "\n");
        }
        /* The positions the guest's own attribute table holds, before any transform this runtime
         * applies: a full-screen quad and a 17-pixel sprite are told apart here or not at all. */
        fprintf(stderr, "[surf] %s draw #%lu attr0:", which == 0 ? "sprite" : "page",
                pick->draw_no);
        for (int v = 0; v < pick->npos; v++)
            fprintf(stderr, " (%.1f,%.1f,%.3f)", (double)pick->pos[v][0], (double)pick->pos[v][1],
                    (double)pick->pos[v][2]);
        fprintf(stderr, "\n");
    }
}

/* Whether the bound pixel program samples an image at all. The T# register does not say: this
 * guest leaves its last texture binding in SH 0x10 for a draw whose program has no IMAGE_SAMPLE,
 * and sampling that binding painted a whole 2048x2048 page over the frame (measured 2026-12-11
 * (fm): the page draw decodes to `pixel sample: no srsrc 0 ssamp 0` while `sh[0x10]` still holds
 * 0x01e71380). Read from the program bytes by the same decoder the rest of this file uses, cached
 * by the program's own address so the decode runs once per program, not once per draw. */
/* Gating a composite on "the pixel program samples an image" was tried on 2026-12-11 (fm) and is
 * measured-bad: the bound platform-draw program is decoded from its trampoline word, so the flag is
 * 0 for nearly every draw, and gating on it cut the capture to 39 cleared frames (`frame_compare`:
 * frames=39 coloured=0). The flag is therefore not evidence about the body until the body's own
 * address is tracked, and the gate is not in the path. */

/* Executes one draw of the guest's own copy chain. Returns 1 when it copied or blitted. The time
 * is credited to the submission in flight on this thread, so a frame's cost is attributed to the
 * part of it that spends it (#bk next measurement). */
static int compose_try(unsigned long draw_no, unsigned nverts)
{
    const double t0 = xform_now_ms();
    const int scanout = xform_scanout_of((uint64_t)g_xf.ctx[0x318]);
    p2_gnm_texprov_note((uint32_t)g_xf.ctx[0x318], draw_no);
    const int rc = compose_try_inner(draw_no, nverts);
    const double composed_ms = xform_now_ms() - t0;
    /* `P2_GPU_DRAW_COST=1`: every draw's own composition time and whether it wrote, so a flip's
     * 31-37 ms can be attributed draw by draw instead of by stage (added 2026-12-12 (jf)). */
    {
        static int dcost = -1;
        if (dcost < 0)
            dcost = getenv("P2_GPU_DRAW_COST") != NULL;
                    if (dcost)
            /* The flip being composed is the next one: `p2_vo_flips()` counts the flips the present
             * path has finished, and this draw is composed before the count moves (corrected 2026-12-12
             * (jh); the uncorrected index read 0-5 for every draw). */
            fprintf(stderr, "[dcost] flip %lu draw #%lu %.2f ms rc %d %s exec %.2f pre %.2f\n", p2_vo_flips() + 1ul,
                    draw_no, composed_ms, rc, g_exec_class, g_exec_one_ms, g_pre_exec_ms);
    }
    t_retire_compose_ms += composed_ms;
    g_all_compose_ms += composed_ms;
    /* (jh) Anything this draw wrote makes every earlier copy of that surface stale, which is what
     * licenses the repeat skip in the row path. `rc == 2` wrote nothing (the present alias). */
    if (rc == 1)
        surf_gen_bump((uint32_t)g_xf.ctx[0x318u]);
    /* Every draw, composed or not: a draw this runtime skipped is still a draw the guest issued to
     * that surface, and leaving it out of the record hid the writers that come after the last one
     * we composed (measured (fh): the first record named #17890 as last, with 2000 unlisted draws
     * of the same surface around it). */
    surf_trace_record(draw_no, nverts, rc);
    if (scanout >= 0) {
        g_present_draws++;
        if ((unsigned)scanout < 8u)
            g_present_draws_buf[scanout]++;
        if (rc) {
            g_present_composed_any++;
            g_present_writes_buf[(unsigned)scanout]++;
            g_present_dirty_buf[(unsigned)scanout] = 1;
            /* The source of the copy this runtime made, for a later present that has none of its
             * own. Read from the draw's own T#, the same reader the composition uses. */
            struct xf_image im;
            memset(&im, 0, sizeof(im));
            im = xf_image_decode(&g_xf.sh[0x10]);
            if (im.base_field)
                surf_trace_present(draw_no, (uint32_t)im.base_field, im.width, im.height);
            if (im.base_field) {
                /* The recorded word must be the surface the draw **samples**: `xf_present_paints()`
                 * compares it with the target of each draw, so a flip buffer recorded here matched
                 * only itself and never exempted the surface the frame is built from (measured
                 * (gb): 24 draws into 0x01f9bf80 from 0x01f88900 all stayed `budget-skip`). */
                g_present_src_buf[(unsigned)scanout] =
                    ((uint64_t)(uint32_t)im.base_field << 8) | xf_map_tag();
                g_present_src_w = im.width;
                g_present_src_h = im.height;
            }
        }
    }
    return rc;
}

/* P2_GPU_COPY_TRACE only: the draws the guest's own raster state removed. */
static unsigned long g_compose_clipped;

/* ---- the guest's clip rectangles, at the addresses the GCN map gives them ----
 *
 * The port used to read PA_SC_GENERIC_SCISSOR at context registers 0x190/0x191 and
 * PA_SC_SCREEN_SCISSOR at 0x00/0x01. Neither pair is those registers. The map is the same in every
 * reference that decodes it: PA_SC_SCREEN_SCISSOR_TL/BR are 0x00C/0x00D (Kyty
 * `source/emulator/include/Emulator/Graphics/Pm4.h:161,167`; ChonkyStation4
 * `GCN/RegisterOffsets.hpp:5160-5161`; orbital-qemu `gfx_7_2_d.h:1037-1038`; bbport
 * `gcn/si_ci_vi_merged_offset.h:5189-5190`; opengnm `pm4/amdgfxregs.h:3605,3612`, whose
 * R_028030/R_028034 become 0x00C/0x00D in the 0x28000-based context index), PA_SC_GENERIC_SCISSOR_TL/BR
 * are 0x090/0x091 (Kyty `:268-269`; ChonkyStation4 `:5088-5089`; orbital-qemu `:1035-1036`), and
 * PA_SC_VPORT_SCISSOR_0_TL/BR are 0x094/0x095 (Kyty `:282`; orbital-qemu `:1042`; opengnm
 * R_028250). The context census (`P2_GPU_CTXREGS=1`) shows what this guest writes: 0x00C = 0 and
 * 0x00D = `0x04380780` - the full surface (0,0)-(1920,1080) - while 0x090/0x091 and 0x094/0x095 are
 * never written and 0x2D5 (PA_SC_VPORT_SCISSOR_ENABLE) is 0. So the rectangle the console clips by is
 * the screen scissor, and the port was reading a pair the guest never wrote. */
/* Fold one GCN scissor pair into `r`. `bits` is the field width in the two registers: 16 for the
 * screen scissor (signed TL/BR), 15 for the generic and viewport pairs. The first applied rectangle
 * initialises `r`; every later one is intersected with it. Kept as a function of its inputs so ctest
 * pins the decode and the intersection without a GPU (`tests/test_clip_rect.c`). */
int p2_clip_fold(struct p2_rect *r, int enabled, uint32_t tl, uint32_t br, unsigned bits);
int p2_clip_fold(struct p2_rect *r, int enabled, uint32_t tl, uint32_t br, unsigned bits)
{
    if (!enabled || !r || bits < 1u || bits > 16u)
        return P2_CLIP_NONE;
    const uint32_t m = ((uint32_t)1u << bits) - 1u;
    struct p2_rect q;
    q.x0 = (int)(tl & m);
    q.y0 = (int)((tl >> 16) & m);
    q.x1 = (int)(br & m);
    q.y1 = (int)((br >> 16) & m);
    /* A written empty rectangle clips every pixel: the console discards the draw, and the port must
     * not draw it (`measured (bt)`: the atlas draws that carry `scissor 0 0` were drawn here). */
    if (q.x1 <= q.x0 || q.y1 <= q.y0)
        return P2_CLIP_EMPTY;
    if (r->x1 <= r->x0 || r->y1 <= r->y0) {
        *r = q;
        return P2_CLIP_APPLY;
    }
    if (q.x0 > r->x0)
        r->x0 = q.x0;
    if (q.y0 > r->y0)
        r->y0 = q.y0;
    if (q.x1 < r->x1)
        r->x1 = q.x1;
    if (q.y1 < r->y1)
        r->y1 = q.y1;
    return P2_CLIP_APPLY;
}

/* The clip rectangle in force at this draw, from the guest's own registers. Returns P2_CLIP_EMPTY
 * when a written rectangle is empty (the draw is discarded), P2_CLIP_APPLY with `out` filled when at
 * least one was written, and P2_CLIP_NONE when the guest wrote none (nothing clips). */
static int p2_draw_clip(struct p2_rect *out)
{
    struct p2_rect r = {0, 0, 0, 0};
    int any = 0;
    int st = p2_clip_fold(&r, xf_ctx_written(0x00Cu) || xf_ctx_written(0x00Du), g_xf.ctx[0x00Cu],
                          g_xf.ctx[0x00Du], 16u);
    if (st == P2_CLIP_EMPTY)
        return P2_CLIP_EMPTY;
    any |= st == P2_CLIP_APPLY;
    st = p2_clip_fold(&r, xf_ctx_written(0x090u) || xf_ctx_written(0x091u), g_xf.ctx[0x090u],
                      g_xf.ctx[0x091u], 15u);
    if (st == P2_CLIP_EMPTY)
        return P2_CLIP_EMPTY;
    any |= st == P2_CLIP_APPLY;
    /* The per-viewport scissor applies only when PA_SC_VPORT_SCISSOR_ENABLE (0x2D5) enables view 0. */
    st = p2_clip_fold(&r, (g_xf.ctx[0x2D5u] & 1u) != 0u &&
                             (xf_ctx_written(0x094u) || xf_ctx_written(0x095u)),
                      g_xf.ctx[0x094u], g_xf.ctx[0x095u], 15u);
    if (st == P2_CLIP_EMPTY)
        return P2_CLIP_EMPTY;
    any |= st == P2_CLIP_APPLY;
    if (any && out)
        *out = r;
    return any ? P2_CLIP_APPLY : P2_CLIP_NONE;
}

/* True when the draw's own raster state removes it from the frame: a viewport the guest set to zero
 * maps every vertex onto one point, and a scissor rectangle the guest wrote empty clips every pixel.
 * Both are checked before any composition path is chosen, because a path that has no geometry of its
 * own (the sampling blit) would otherwise draw the whole source the guest clipped away (measured
 * (bt): the draws that sample the 4096x4096 atlas carry `viewport 0 0 y 0 0` and `scissor 0 0`). A
 * register the guest never wrote is not treated as zero: the fallback viewport and no clip stay in
 * effect for it. */
static int compose_state_clips(void)
{
    if (xf_ctx_range_written(0x10Fu, 4u) && g_xf.ctx[0x10Fu] == 0u && g_xf.ctx[0x110u] == 0u &&
        g_xf.ctx[0x111u] == 0u && g_xf.ctx[0x112u] == 0u)
        return 1;
    return p2_draw_clip(NULL) == P2_CLIP_EMPTY;
}

/* P2_FETCH_TRACE=1: for the first six draws whose colour target is not a flip buffer (the
 * composite draws), dump what the vertex fetch actually has: the attribute table's slot 0
 * descriptor, the buffer base it decodes to, the raw record bytes, and the positions and UVs the
 * same fetch the compose path uses returns. Non-acting: it reads, prints, and changes nothing.
 * It exists because a draw with `nverts 6` and opcode 0x2d traced as `quad (0,0)-(0,0) uv
 * MISSING` and the next step is to say which of the descriptor, the base, the offset or the decode
 * is empty (2026-12-11 (fq)). */
static void fetch_trace_draw(unsigned long draw_no, unsigned nverts)
{
    const uint8_t *tab = g_xf_attr_tab;
    fprintf(stderr, "[fetch] draw #%lu nverts %u: attribute table 0x%llx (%s)\n", draw_no, nverts,
            (unsigned long long)g_xf_attr_tab_addr, tab ? "resolves" : "NULL");
    if (!tab)
        return;
    for (unsigned slot = 0; slot < 3u; slot++) {
        xf_vsharp v;
        memset(&v, 0, sizeof(v));
        if (!xf_vsharp_at(tab, slot, &v)) {
            fprintf(stderr, "[fetch]   slot %u: descriptor is all zero\n", slot);
            continue;
        }
        const uint64_t tag = xf_map_tag();
        const uint8_t *rec = xf_fetch_record(&v, 0u);
        fprintf(stderr,
                "[fetch]   slot %u: base 0x%llx stride %llu nrec 0x%08x dfmt %u nfmt %u sel %u%u%u%u"
                " -> record %s\n",
                slot, (unsigned long long)v.base, (unsigned long long)v.stride, v.nrec, v.dfmt,
                v.nfmt, v.sel[0], v.sel[1], v.sel[2], v.sel[3], rec ? "resolves" : "NULL");
        if (rec) {
            fprintf(stderr, "[fetch]     first 16 record byte(s):");
            for (unsigned k = 0; k < 16u; k++)
                fprintf(stderr, " %02x", rec[k]);
            fprintf(stderr, "\n");
        }
        fprintf(stderr, "[fetch]     tagged base 0x%llx resolves %s\n",
                (unsigned long long)(v.base | tag),
                xf_resolve(v.base | tag, 0x10u) ? "yes" : "no");
    }
    for (unsigned v = 0; v < (nverts < 6u ? nverts : 6u); v++) {
        float p[4] = {0, 0, 0, 0}, t[4] = {0, 0, 0, 0};
        const int gotp = xf_fetch(tab, 0u, v, p);
        const int gott = xf_fetch(tab, 1u, v, t);
        fprintf(stderr, "[fetch]   vertex %u: pos %s (%.3f,%.3f,%.3f,%.3f) uv %s (%.4f,%.4f)\n", v,
                gotp ? "ok" : "MISSING", (double)p[0], (double)p[1], (double)p[2], (double)p[3],
                gott ? "ok" : "MISSING", (double)t[0], (double)t[1]);
    }
    fprintf(stderr, "[fetch]   VGT_INDX_OFFSET the draw uses: window first %u of %u\n",
            quad_draw_first(nverts), nverts);
}

/* P2_COMPOSE_END=<n>: the last `n` textured draws of the run, each with the texture its own pixel
 * stage named, the UV rect its own attributes carry, and the target it wrote. Printed when the run
 * ends, because the draw that decides the picture is the last one, and a trace armed by index
 * cannot know which draw that is. Non-acting: it records and prints, nothing else. */
struct compose_end_rec {
    unsigned long draw;
    uint32_t cb, tex;
    unsigned w, h, dfmt, kind, presented;
    int have_uv, covers;
    float u0, v0, u1, v1;
};
#define COMPOSE_END_RING 16u
static struct compose_end_rec g_ce_ring[COMPOSE_END_RING];
static unsigned g_ce_used, g_ce_next;
/* The last draw of the run whose own pixel stage named the atlas page. The ring above holds only the
 * last sixteen draws, and the atlas draw lands earlier in a frame than the copies that follow it, so
 * it gets its own slot: the question "when is the atlas drawn, and into what" needs that draw, not
 * the copies of its result. */
static struct compose_end_rec g_ce_atlas;
static int g_ce_atlas_seen;

static void compose_end_record(unsigned long draw_no, uint32_t cb, uint32_t tex, unsigned w, unsigned h,
                               unsigned dfmt, float u0, float v0, float u1, float v1, int have_uv,
                               int covers, unsigned kind, int presented)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("P2_COMPOSE_END");
        on = e && e[0] ? 1 : 0;
    }
    if (!on)
        return;
    struct compose_end_rec *r = &g_ce_ring[g_ce_next];
    r->draw = draw_no;
    r->cb = cb;
    r->tex = tex;
    r->w = w;
    r->h = h;
    r->dfmt = dfmt;
    r->u0 = u0;
    r->v0 = v0;
    r->u1 = u1;
    r->v1 = v1;
    r->have_uv = have_uv;
    r->covers = covers;
    r->kind = kind;
    r->presented = presented < 0 ? 0xFFFFFFFFu : (unsigned)presented;
    if (tex == 0x1e61380u || tex == 0x1e71380u) {
        g_ce_atlas = *r;
        g_ce_atlas_seen = 1;
    }
    g_ce_next = (g_ce_next + 1u) % COMPOSE_END_RING;
    if (g_ce_used < COMPOSE_END_RING)
        g_ce_used++;
}

/* P2_FLIP_TAIL=<n>: the last `n` composition draws of a flip, in stream order, each with the route it
 * actually took (fill, quad, blit, copy, or the gate that dropped it) and the guest's own blend enable
 * and tint. (ft) measured that the composition allowance decides the picture and asked which draw puts
 * the flat colour on top once the allowance is raised, and whether the blend or the draw order is what
 * erases the atlas. A per-draw record in stream order answers that from the run itself. The flip it
 * belongs to is the one the counter names when the tail is printed, and at most three flips are printed
 * (`P2_FLIP_TAIL_FROM=<flip>` selects the first), because every flip of a stage repeats the same draws.
 * Non-acting: it records decisions and prints them, nothing else. */
enum {
    CT_TAIL_SKIP_BUDGET = 0,
    CT_TAIL_FILL,
    CT_TAIL_QUAD,
    CT_TAIL_BLIT,
    CT_TAIL_COPY,
    CT_TAIL_REFUSED,
    CT_TAIL_FILL_NO_GEOM,
    CT_TAIL_REPEAT,
    CT_TAIL_ROUTES
};
static const char *const g_ct_tail_route[CT_TAIL_ROUTES] = {"budget-skip", "fill",       "quad",
                                                         "blit",        "copy",       "refused",
                                                         "fill-no-geom", "repeat"};

struct compose_tail_rec {
    unsigned long draw;
    uint32_t cb, tex;
    unsigned w, h, dfmt, kind, covers, blend;
    int have_uv, have_tint, route;
    unsigned long long after[3]; /* the target's own bytes after this draw: (0,0), centre, last */
    float u0, v0, u1, v1;
    float tint[4];
};
#define COMPOSE_TAIL_RING 24u
static struct compose_tail_rec g_ct_tail[COMPOSE_TAIL_RING];
static unsigned g_ct_tail_used, g_ct_tail_next, g_ct_tail_prints;
static unsigned long g_ct_tail_flip;
static int g_ct_tail_on = -1;

static void compose_tail_flush(void)
{
    if (!g_ct_tail_used)
        return;
    fprintf(stderr, "[tail] flip %lu: %u draw(s), oldest first:\n", g_ct_tail_flip, g_ct_tail_used);
    for (unsigned k = 0; k < g_ct_tail_used; k++) {
        const unsigned at =
            (g_ct_tail_next + COMPOSE_TAIL_RING - g_ct_tail_used + k) % COMPOSE_TAIL_RING;
        const struct compose_tail_rec *r = &g_ct_tail[at];
        const int flip = xform_scanout_of((uint64_t)r->cb);
        char where[24];
        char tint[72];
        if (flip >= 0)
            snprintf(where, sizeof(where), "flip %d", flip);
        else
            snprintf(where, sizeof(where), "offscreen");
        if (r->have_tint)
            snprintf(tint, sizeof(tint), "(%.2f %.2f %.2f %.2f)", (double)r->tint[0],
                     (double)r->tint[1], (double)r->tint[2], (double)r->tint[3]);
        else
            snprintf(tint, sizeof(tint), "-");
        fprintf(stderr,
                "[tail]   #%lu -> cb 0x%08x (%s), T# 0x%08x %ux%u dfmt %u, kind %u covers %u "
                "uv %s (%.4f,%.4f)-(%.4f,%.4f), blend %u tint %s, route %s, after %08llx %08llx "
                "%08llx\n",
                r->draw, r->cb, where, r->tex, r->w, r->h, r->dfmt, r->kind, r->covers,
                r->have_uv ? "yes" : "MISSING", (double)r->u0, (double)r->v0, (double)r->u1,
                (double)r->v1, r->blend, tint, g_ct_tail_route[r->route], r->after[0], r->after[1],
                r->after[2]);
    }
    g_ct_tail_used = 0;
    g_ct_tail_next = 0;
}

static void compose_tail_note(unsigned long draw_no, uint32_t cb, uint32_t tex, unsigned w,
                              unsigned h, unsigned dfmt, unsigned kind, unsigned covers, float u0,
                              float v0, float u1, float v1, int have_uv, int route,
                              const float *tint, const uint8_t *dst, unsigned dpitch, unsigned tw,
                              unsigned th)
{
    if (g_ct_tail_on < 0) {
        const char *e = getenv("P2_FLIP_TAIL");
        g_ct_tail_on = e && e[0] ? 1 : 0;
    }
    if (!g_ct_tail_on)
        return;
    {
        static unsigned long from;
        static int from_read;
        static unsigned long from_draw;
        static int from_draw_read;
        if (!from_read) {
            const char *e = getenv("P2_FLIP_TAIL_FROM");
            from = e && e[0] ? strtoul(e, NULL, 0) : 0ul;
            from_read = 1;
        }
        if (!from_draw_read) {
            const char *e = getenv("P2_FLIP_TAIL_DRAW");
            from_draw = e && e[0] ? strtoul(e, NULL, 0) : 0ul;
            from_draw_read = 1;
        }
        /* `P2_FLIP_TAIL_DRAW=<guest draws>`: start at the first flip after that guest draw. A flip
         * index moves with the host's speed (measured (gn)) and a guest draw count does not, so this
         * is the anchor a probe must use when the picture only exists for a window of flips: the
         * same guest draw carried the painted page at 18,065 and 19,008 and a black buffer at
         * 19,001 in three runs of one build (measured 2026-12-12 (gu)). */
        if (from_draw && draw_no < from_draw) {
            g_ct_tail_used = g_ct_tail_next = 0;
            return;
        }
        const unsigned long flips = p2_vo_flips();
        if (flips != g_ct_tail_flip) {
            if (g_ct_tail_flip >= from)
                compose_tail_flush();
            else
                g_ct_tail_used = g_ct_tail_next = 0;
            g_ct_tail_flip = flips;
            g_ct_tail_prints = 0;
        }
        if (g_ct_tail_flip < from || g_ct_tail_prints >= 3u)
            return;
    }
    struct compose_tail_rec *r = &g_ct_tail[g_ct_tail_next];
    r->draw = draw_no;
    r->cb = cb;
    r->tex = tex;
    r->w = w;
    r->h = h;
    r->dfmt = dfmt;
    r->kind = kind;
    r->covers = covers;
    r->blend = xf_blend_enable(); /* CB_BLEND0_CONTROL bit 30, the guest's own bit */
    r->u0 = u0;
    r->v0 = v0;
    r->u1 = u1;
    r->v1 = v1;
    r->have_uv = have_uv;
    r->have_tint = tint != NULL;
    for (unsigned k = 0; k < 4u; k++)
        r->tint[k] = tint ? tint[k] : 0.0f;
    r->route = route;
    /* The target's own bytes after the draw, at three fixed points: a draw that turns the whole
     * surface one value is named here rather than inferred from the picture. */
    r->after[0] = r->after[1] = r->after[2] = 0ull;
    if (dst && dpitch && tw && th) {
        const unsigned fx[3] = {0u, tw / 2u, tw - 1u};
        const unsigned fy[3] = {0u, th / 2u, th - 1u};
        for (unsigned p = 0; p < 3u; p++) {
            uint32_t v = 0;
            memcpy(&v, dst + (size_t)fy[p] * dpitch + (size_t)fx[p] * 4u, 4u);
            r->after[p] = v;
        }
    }
    g_ct_tail_next = (g_ct_tail_next + 1u) % COMPOSE_TAIL_RING;
    if (g_ct_tail_used < COMPOSE_TAIL_RING)
        g_ct_tail_used++;
}

extern void p2_gnm_compose_end_report(void);
void p2_gnm_compose_end_report(void)
{
    if (!g_ce_used)
        return;
    if (g_ce_atlas_seen) {
        const struct compose_end_rec *a = &g_ce_atlas;
        fprintf(stderr,
                "[cend] the last atlas draw of the run: #%lu -> cb 0x%08x%s, T# 0x%08x %ux%u dfmt %u,"
                " own uv %s (%.4f,%.4f)-(%.4f,%.4f), kind %u covers %d\n",
                a->draw, a->cb, a->presented == 0xFFFFFFFFu ? " (offscreen)" : " (flip buffer)",
                a->tex, a->w, a->h, a->dfmt, a->have_uv ? "yes" : "MISSING", (double)a->u0,
                (double)a->v0, (double)a->u1, (double)a->v1, a->kind, a->covers);
    }
    fprintf(stderr, "[cend] the last %u textured draw(s) of the run, oldest first:\n", g_ce_used);
    for (unsigned k = 0; k < g_ce_used; k++) {
        const unsigned at = (g_ce_next + COMPOSE_END_RING - g_ce_used + k) % COMPOSE_END_RING;
        const struct compose_end_rec *r = &g_ce_ring[at];
        fprintf(stderr,
                "[cend]   #%lu -> cb 0x%08x%s, T# 0x%08x %ux%u dfmt %u, own uv %s"
                " (%.4f,%.4f)-(%.4f,%.4f), kind %u covers %d\n",
                r->draw, r->cb,
                r->presented == 0xFFFFFFFFu ? " (offscreen)" : " (flip buffer)", r->tex, r->w,
                r->h, r->dfmt, r->have_uv ? "yes" : "MISSING", (double)r->u0, (double)r->v0,
                (double)r->u1, (double)r->v1, r->kind, r->covers);
    }
}

/* A repeat of the same full-surface blit inside one flip writes the same bytes, so the second one is
 * skipped. The guest issues the composite chain as the same (target, source, tint, UV) blit many
 * times in a row: measured 2026-12-11 (gb) as 24 draws into 0x01f9bf80 sampling 0x01f88900 in one
 * flip, all full-target and unblended. The record is dropped whenever a draw names the recorded
 * source as its own target, so a repeat is only skipped while nothing has repainted the source
 * between the two - the same contract as the row path's `P2_GPU_COPY_DEDUPE`. */
static struct {
    uint8_t *dst;
    uint32_t src;
    unsigned long flip;
    int uv_ok;
    float uv[4];
    float tint[4];
} g_blit_rep;
static unsigned long g_blit_repeats;

static int compose_blit_repeats(uint8_t *dst, const struct xf_image *im, int have_uv, float u0,
                                float v0, float u1, float v1, const float *tint)
{
    if (p2_vo_flips() != g_blit_rep.flip) {
        memset(&g_blit_rep, 0, sizeof(g_blit_rep));
        g_blit_rep.flip = p2_vo_flips();
        return 0;
    }
    if (g_blit_rep.dst != dst || g_blit_rep.src != (uint32_t)im->base_field)
        return 0;
    if (g_blit_rep.uv_ok != have_uv)
        return 0;
    if (have_uv && (g_blit_rep.uv[0] != u0 || g_blit_rep.uv[1] != v0 || g_blit_rep.uv[2] != u1 ||
                    g_blit_rep.uv[3] != v1))
        return 0;
    if (tint && memcmp(g_blit_rep.tint, tint, sizeof(g_blit_rep.tint)) != 0)
        return 0;
    g_blit_repeats++;
    if (g_blit_repeats % 500u == 0u)
        fprintf(stderr, "[dedupe] %lu identical full-target blit(s) skipped so far\n",
                g_blit_repeats);
    return 1;
}

static void compose_blit_remember(uint8_t *dst, const struct xf_image *im, int have_uv, float u0,
                                  float v0, float u1, float v1, const float *tint)
{
    g_blit_rep.dst = dst;
    g_blit_rep.src = (uint32_t)im->base_field;
    g_blit_rep.flip = p2_vo_flips();
    g_blit_rep.uv_ok = have_uv;
    g_blit_rep.uv[0] = u0;
    g_blit_rep.uv[1] = v0;
    g_blit_rep.uv[2] = u1;
    g_blit_rep.uv[3] = v1;
    if (tint)
        memcpy(g_blit_rep.tint, tint, sizeof(g_blit_rep.tint));
    else
        memset(g_blit_rep.tint, 0, sizeof(g_blit_rep.tint));
}

/* Any draw that names the recorded source as its target may have changed those bytes, so the next
 * repeat is executed again. */
static void compose_blit_forget_if_source(uint32_t cb)
{
    if (g_blit_rep.dst && g_blit_rep.src == cb)
        g_blit_rep.dst = NULL;
}

static int compose_try_inner(unsigned long draw_no, unsigned nverts)
{
    /* `P2_GPU_DRAW_COST`: the time this draw spends before the executor is reached, so a refused draw's
     * cost is attributed to the gate that spent it (measured 2026-12-14 (oe)). */
    const double ex_entry = xform_now_ms();
    g_exec_class = "a entry";
    /* `P2_GPU_DRAW_DEGEN=1`: a draw whose own window places a quad of zero width or zero height,
     * with its atlas cell and its target. A glyph the guest cannot place is submitted as such a
     * quad instead of not being submitted at all, and a plain census of draws cannot tell those
     * two apart (measured 2026-12-14 (lk)). Non-acting. */
    {
        static int dg = -1;
        if (dg < 0)
            dg = getenv("P2_GPU_DRAW_DEGEN") != NULL;
        if (dg) {
            unsigned dcw = 0, dch = 0, dcp = 0;
            struct p2_quad dq;
            float dm[16];
            float du0 = 0.0f, dv0 = 0.0f, du1 = 0.0f, dv1 = 0.0f;
            memset(&dq, 0, sizeof(dq));
            if (p2_vo_surface(&dcw, &dch, &dcp) == 0 && dcw && dch &&
                quad_prepare_from(quad_draw_first(nverts), nverts, &dq, dm, dcw, dch) &&
                ((dq.x1 - dq.x0) < 0.5f || (dq.y1 - dq.y0) < 0.5f)) {
                const int duv = compose_uv_rect_from(quad_draw_first(nverts), nverts, &du0, &dv0,
                                                     &du1, &dv1);
                fprintf(stderr,
                        "[degen] draw #%lu cb 0x%08x T# 0x%08x verts %u first %u quad (%.2f,%.2f)-"
                        "(%.2f,%.2f) uv %d (%.4f,%.4f)-(%.4f,%.4f)\n",
                        draw_no, (unsigned)g_xf.ctx[0x318], (unsigned)g_xf.sh[0x10], nverts,
                        quad_draw_first(nverts), (double)dq.x0, (double)dq.y0, (double)dq.x1,
                        (double)dq.y1, duv, (double)du0, (double)dv0, (double)du1, (double)dv1);
            }
        }
    }
    if (getenv("P2_FETCH_TRACE") && xform_scanout_of((uint64_t)g_xf.ctx[0x318]) < 0) {
        static unsigned told;
        if (told++ < 6u)
            fetch_trace_draw(draw_no, nverts);
    }
    if (!compose_mode())
        return 0;
    /* The atlas decode is paced by the frame, not by the draw that needs it, so a texture keeps
     * decoding after the guest stops sampling it (2026-12-09 (bk)). */
    compose_atlas_advance();
    compose_stats_print();
    g_exec_class = "b atlas";
    /* `P2_GPU_DRAW_SEQ=<a>-<b>`: every draw in that number range, before any gate, with the surface it
     * names, the texture word it binds, its own vertex window and the quad that window places. A draw
     * that is absent from this list was never submitted; a draw that is here but absent from a later
     * trace was dropped by a gate. Non-acting: it prints and decides nothing. */
    {
        static unsigned long seq_a, seq_b;
        static int seq_read;
        if (!seq_read) {
            seq_read = 1;
            const char *e = getenv("P2_GPU_DRAW_SEQ");
            if (e && e[0]) {
                seq_a = strtoul(e, NULL, 10);
                const char *d = strchr(e, '-');
                seq_b = d ? strtoul(d + 1, NULL, 10) : seq_a;
            }
        }
        if (seq_b && draw_no >= seq_a && draw_no <= seq_b) {
            unsigned cw = 0, ch = 0, cp = 0;
            struct p2_quad sq;
            float sm[16];
            float su0 = 0.0f, sv0 = 0.0f, su1 = 0.0f, sv1 = 0.0f;
            const unsigned wf = quad_draw_first(nverts);
            memset(&sq, 0, sizeof(sq));
            const int placed = p2_vo_surface(&cw, &ch, &cp) == 0 && cw && ch &&
                               quad_prepare_from(wf, nverts, &sq, sm, cw, ch);
            const int suv = compose_uv_rect_from(wf, nverts, &su0, &sv0, &su1, &sv1);
            fprintf(stderr,
                    "[seq] #%lu cb 0x%08x T# 0x%08x verts %u first %u indx 0x%x prim %u quad %s"
                    "(%.1f,%.1f)-(%.1f,%.1f) uv %d (%.4f,%.4f)-(%.4f,%.4f)\n",
                    draw_no, (unsigned)g_xf.ctx[0x318], (unsigned)g_xf.sh[0x10], nverts, wf,
                    (unsigned)g_xf.ctx[0x102u], g_xf.uc[0x242], placed ? "" : "MISSING ",
                    (double)sq.x0, (double)sq.y0, (double)sq.x1, (double)sq.y1, suv, (double)su0,
                    (double)sv0, (double)su1, (double)sv1);
            /* The records around this draw's window, read from the buffer itself: a record set
             * that holds a position no draw names is an append whose submit was skipped, which
             * is a different fault from an append that never happened. */
            if (getenv("P2_GPU_DRAW_SEQ_RECS")) {
                const unsigned lo = wf > 4u ? wf - 4u : 0u;
                fprintf(stderr, "[seqrec] #%lu window %u..%u:", draw_no, lo, wf + 8u);
                for (unsigned k = lo; k < wf + 8u; k++) {
                    float p4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    float t4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    const int hp = xf_fetch(g_xf_attr_tab, 0u, k, p4);
                    const int ht = xf_fetch(g_xf_attr_tab, 1u, k, t4);
                    fprintf(stderr, " [%u %s(%.1f,%.1f) %s(%.4f,%.4f)]", k, hp ? "" : "?",
                            (double)p4[0], (double)p4[1], ht ? "" : "?", (double)t4[0],
                            (double)t4[1]);
                }
                fprintf(stderr, "\n");
            }
            /* `P2_GPU_DRAW_SEQ_ABS=<lo>-<hi>`: the same record view over an absolute index range, so a
             * whole run's records can be read in order - including any set that no draw names. */
            {
                static long abs_lo = -2, abs_hi = -2;
                static unsigned long abs_printed;
                if (abs_lo == -2) {
                    const char *e = getenv("P2_GPU_DRAW_SEQ_ABS");
                    abs_lo = abs_hi = -1;
                    if (e && *e)
                        sscanf(e, "%ld-%ld", &abs_lo, &abs_hi);
                }
                if (abs_lo >= 0 && abs_hi >= abs_lo && abs_printed < 400u) {
                    abs_printed++;
                    fprintf(stderr, "[seqabs] abs %ld..%ld:", abs_lo, abs_hi);
                    for (long k = abs_lo; k <= abs_hi; k++) {
                        float p4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                        float t4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                        const int hp = xf_fetch(g_xf_attr_tab, 0u, (unsigned)k, p4);
                        const int ht = xf_fetch(g_xf_attr_tab, 1u, (unsigned)k, t4);
                        fprintf(stderr, " [%ld %s(%.1f,%.1f) %s(%.4f,%.4f)]", k, hp ? "" : "?",
                                (double)p4[0], (double)p4[1], ht ? "" : "?", (double)t4[0],
                                (double)t4[1]);
                    }
                    fprintf(stderr, "\n");
                }
            }
        }
    }
    g_exec_class = "c pre exec";
    g_pre_exec_ms = xform_now_ms() - ex_entry;
    const double ct_pre0 = compose_cost_on() ? xform_now_ms() : 0.0;
    if (getenv("P2_GPU_UI_TRACE") &&
        ((uint32_t)g_xf.sh[0x10] == 0x1e61380u || (uint32_t)g_xf.sh[0x10] == 0x1e71380u)) {
        static unsigned told;
        if (told++ < 6u)
            fprintf(stderr, "[ui] draw #%lu: compose_try sees T# 0x%08x, cb 0x%08x\n", draw_no,
                    (unsigned)g_xf.sh[0x10], (unsigned)g_xf.ctx[0x318]);
    }
    const uint64_t cb = (uint64_t)g_xf.ctx[0x318];
    compose_blit_forget_if_source((uint32_t)cb);
    /* The guest's own raster state is the first gate: a draw it clipped away covers no pixel, and
     * no composition path may substitute a rectangle for it. */
    if (compose_state_clips()) {
        if (getenv("P2_GPU_UI_TRACE") && g_compose_clipped++ < 6u)
            fprintf(stderr,
                    "[ui] draw #%lu: the guest's viewport or scissor removes it (vport %g %g %g %g,"
                    " screen scissor %08x %08x); no path draws it\n",
                    draw_no, (double)xf_ctx_float(0x10Fu), (double)xf_ctx_float(0x110u),
                    (double)xf_ctx_float(0x111u), (double)xf_ctx_float(0x112u), g_xf.ctx[0x00Cu],
                    g_xf.ctx[0x00Du]);
        else
            g_compose_clipped++;
        return 0;
    }
    /* Every draw that samples something other than the two composite surfaces, logged before any
     * budget or classification can drop it: the sprite draws were invisible in the trace precisely
     * because the earlier lines sit after those gates. */
    if (getenv("P2_GPU_UI_TRACE")) {
        const uint32_t ts = (uint32_t)g_xf.sh[0x10];
        if (ts && ts != 0x1f9bf80u && ts != 0x1f88900u) {
            static unsigned told_state;
            static uint32_t last_t;
            const int change = ts != last_t;
            last_t = ts;
            if (told_state++ < 200u && change) {
                float u0 = 0.0f, v0 = 0.0f, u1 = 0.0f, v1 = 0.0f;
                const unsigned wf = quad_draw_first(nverts);
                const int uslot = compose_uv_rect_from(wf, nverts, &u0, &v0, &u1, &v1);
                /* The window's own pixel rectangle, so a sprite's placement and its UV rect can
                 * be read side by side (2026-12-11 (df)). */
                struct p2_quad wq;
                float wm[16];
                unsigned sw = 0, sh = 0, sp = 0;
                memset(&wq, 0, sizeof(wq));
                const int wq_ok = p2_vo_surface(&sw, &sh, &sp) == 0 && sw && sh &&
                                  quad_prepare_from(wf, nverts, &wq, wm, sw, sh);
                /* Which surface this draw writes, resolved, beside the draw before it: the page
                 * draw that follows a sprite batch either names the same surface (the guest blits
                 * its page on purpose) or another one (the base is resolved wrongly), and this line
                 * is what decides it (2026-12-11 (dg)). */
                {
                    static unsigned long prev_draw;
                    static uint32_t prev_cb;
                    static int prev_pres = -1;
                    const int pres = xform_scanout_of((uint64_t)cb);
                    const uint32_t info = g_xf.ctx[0x31Cu];
                    const uint64_t taddr = p2_compose_target_addr((uint32_t)cb, xf_map_tag(), 0);
                    uint64_t preg = 0;
                    const int pres_ok =
                        pres >= 0 && p2_vo_buffer_address(pres, &preg) == 0 && preg;
                    fprintf(stderr,
                            "[target] #%lu cb 0x%08x -> 0x%llx pres %d%s addr 0x%llx surface %ux%u "
                            "pitch %u dfmt %u; previous #%lu cb 0x%08x pres %d\n",
                            draw_no, (uint32_t)cb, (unsigned long long)taddr, pres,
                            pres_ok ? " (flip)" : "", (unsigned long long)preg, sw, sh, sp,
                            (unsigned)((info >> 2) & 0x1Fu), prev_draw, prev_cb, prev_pres);
                    /* P2_UI_WATCH arms the range write watch on the page quad's own vertex bytes, so
                     * the store that writes a full-target page quad names its guest instruction and
                     * caller: that is the code that asks for the page (2026-12-11 (di)). */
                    if (getenv("P2_UI_WATCH") && wf == 0u && uslot >= 0 && u0 == 0.0f &&
                        v0 == 0.0f && u1 == 1.0f && v1 == 1.0f) {
                        static int armed;
                        xf_vsharp vsx;
                        if (!armed && xf_vsharp_at(g_xf_attr_tab, 0, &vsx) && vsx.base) {
                            const uint8_t *hp = xf_resolve(vsx.base, 4096u);
                            if (hp && p2_watch_write_range((uintptr_t)hp, 4096u, "ui-page-quad"))
                                armed = 1;
                        }
                    }
                    prev_draw = draw_no;
                    prev_cb = (uint32_t)cb;
                    prev_pres = pres;
                }
                fprintf(stderr,
                        "[draw-state] #%lu cb 0x%08x T# 0x%08x verts %u it 0x%02x %s count %u "
                        "prim 0x%x uvslot %d "
                        "uv (%.4f,%.4f)-(%.4f,%.4f) win first %u quad %s(%.0f,%.0f)-(%.0f,%.0f) "
                        "vport %g %g %g %g\n",
                        draw_no, (uint32_t)cb, ts, nverts, g_xf_it, gnm_it_name(g_xf_it),
                        g_xf_icount, g_xf.uc[0x242], uslot, (double)u0,
                        (double)v0, (double)u1, (double)v1, wf, wq_ok ? "" : "MISSING ",
                        wq_ok ? (double)wq.x0 : 0.0, wq_ok ? (double)wq.y0 : 0.0,
                        wq_ok ? (double)wq.x1 : 0.0, wq_ok ? (double)wq.y1 : 0.0,
                        (double)xf_ctx_float(0x10Fu), (double)xf_ctx_float(0x110u),
                        (double)xf_ctx_float(0x111u), (double)xf_ctx_float(0x112u));
                for (unsigned a = 0; a < 3u; a++) {
                    xf_vsharp vsx;
                    if (xf_vsharp_at(g_xf_attr_tab, a, &vsx))
                        fprintf(stderr, "[draw-state] #%lu v#%u base 0x%llx stride %u\n", draw_no, a,
                                (unsigned long long)vsx.base, (unsigned)vsx.stride);
                    fprintf(stderr, "[draw-state] #%lu attr %u:", draw_no, a);
                    for (unsigned v = 0; v < 6u; v++) {
                        float f[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                        if (!xf_fetch(g_xf_attr_tab, a, v, f)) {
                            fprintf(stderr, " -");
                            continue;
                        }
                        fprintf(stderr, " (%.2f,%.2f,%.2f,%.2f)", (double)f[0], (double)f[1],
                                (double)f[2], (double)f[3]);
                    }
                    fprintf(stderr, "\n");
                }
            }
        }
    }
    const int presented = xform_scanout_of(cb);
    const int presented_ok = presented >= 0;
    /* A draw whose target is a registered flip buffer is the one that puts the picture on screen;
     * the flip dump reads 0 with no write of ours into it, so what these draws carry has to be named
     * (measured: 2,325 of them in one run, 0 written). Behind P2_GPU_UI_TRACE. */
    if (presented >= 0 && getenv("P2_GPU_UI_TRACE")) {
        static unsigned told_flip;
        if (told_flip++ < 40u)
            fprintf(stderr,
                    "[flipdraw] draw #%lu: target buffer %d, T# 0x%08x, %u vert(s)\n", draw_no,
                    presented, (unsigned)g_xf.sh[0x10], nverts);
    }
    /* The learned set holds the sampled surface addresses, which carry the mapping tag; the raw
     * CB register does not, so the comparison restores it. Without this the set never matched and
     * no filler was ever composed (measured: 0 naming a known present source over 120,000 draws). */
    const int present_source =
        xf_present_source((cb << 8) | xf_map_tag()) || xf_present_paints((uint32_t)cb);
    {
        static unsigned long n;
        n++;
        if (n % 200ul == 0ul)
            atlas_watch();
    }
    /* Which target each draw names, counted: the question is whether any draw names the present
     * source's surface and we resolve it astray (measured (mu)). Printed on the periodic line. */
    {
        static struct { uint32_t cb; unsigned long n; } tc[16];
        static unsigned ntc;
        unsigned i;
        for (i = 0; i < ntc; i++)
            if (tc[i].cb == (uint32_t)cb)
                break;
        if (i == ntc && ntc < 16u) {
            tc[ntc].cb = (uint32_t)cb;
            tc[ntc].n = 0;
            ntc++;
        }
        if (i < ntc)
            tc[i].n++;
        static unsigned long seen;
        seen++;
        const char *tg = getenv("P2_GPU_TARGETS");
        const int want_targets = tg && tg[0] == '1';
        /* The sampled surface beside the target: the picture's colour can only come from a
         * texture the draws sample, so which addresses are sampled is the decisive census. */
        static struct { uint32_t t; unsigned long n; } ts[16];
        static unsigned nts;
        unsigned j;
        const uint32_t tsrc = (uint32_t)g_xf.sh[0x10];
        for (j = 0; j < nts; j++)
            if (ts[j].t == tsrc)
                break;
        if (j == nts && nts < 16u) {
            ts[nts].t = tsrc;
            ts[nts].n = 0;
            nts++;
        }
        if (j < nts)
            ts[j].n++;
        if (want_targets && seen % 50000ul == 0ul) {
            fprintf(stderr, "[targets] after %lu compose call(s), draw %lu: targets", seen,
                    g_xf.draws);
            for (i = 0; i < ntc; i++)
                fprintf(stderr, " 0x%08x:%lu", tc[i].cb, tc[i].n);
            fprintf(stderr, "; samples");
            for (j = 0; j < nts; j++)
                fprintf(stderr, " 0x%08x:%lu", ts[j].t, ts[j].n);
            fprintf(stderr, "\n");
        }
    }
    {
        static unsigned long calls, scanout_seen, source_seen;
        calls++;
        if (presented >= 0)
            scanout_seen++;
        if (present_source)
            source_seen++;
        if (calls % 200000ul == 0ul)
            fprintf(stderr,
                    "[compose] %lu draw(s): %lu naming a registered buffer, %lu naming a known "
                    "present source, %lu copied, %lu skipped, %lu refused, %lu on the full-target "
                    "row path, %lu through the per-pixel loop, %.1f ms spent\n",
                    calls, scanout_seen, source_seen, g_compose_calls, g_compose_skipped,
                    g_compose_refused, g_quad_row_path, g_quad_loop_path, g_compose_ms_in_sec);
    }
    {
        static unsigned told;
        if (told++ < 6u)
            fprintf(stderr,
                    "[compose] draw #%lu: CB 0x%08x -> buffer %d, present source %d, T# at SH "
                    "0x10 %08x %08x %08x %08x\n",
                    draw_no, (uint32_t)cb, presented, present_source, g_xf.sh[0x10], g_xf.sh[0x11],
                    g_xf.sh[0x12], g_xf.sh[0x13]);
    }
    /* The engine fills the surfaces the present copy samples with draws whose target is an
     * offscreen render target of its own (the texture upload is one of those draws: the stream
     * carries no copy/DMA packet at all - the opcode census has NOP, SET_*_REG, DRAW_INDEX_AUTO,
     * WRITE_CONST_RAM, EVENT_WRITE_EOP and ACQUIRE_MEM only). Composition therefore follows the
     * guest's CB_COLOR0_BASE wherever it points, which is why an offscreen destination is
     * resolved below rather than refused here. */
    {
        /* Which surfaces the guest actually draws into, as its own CB_COLOR0_BASE names them: a
         * target that never appears here is not filled by any draw, whatever samples it. */
        static struct {
            uint32_t cb;
            unsigned long n;
        } hist[8];
        static unsigned long calls;
        calls++;
        unsigned slot = 0;
        for (; slot < 8u; slot++)
            if (hist[slot].cb == (uint32_t)cb || hist[slot].n == 0ul)
                break;
        if (slot < 8u) {
            if (hist[slot].n == 0ul)
                hist[slot].cb = (uint32_t)cb;
            hist[slot].n++;
        }
        if (calls % 200000ul == 0ul) {
            fprintf(stderr, "[compose] targets:");
            for (unsigned k = 0; k < 8u; k++)
                if (hist[k].n)
                    fprintf(stderr, " 0x%08x x%lu", hist[k].cb, hist[k].n);
            fprintf(stderr, "\n");
        }
    }
    /* `P2_GPU_DRAW_CENSUS=<draw>`: one line per draw from that number on, with the geometry, the
     * source and the launch state the draw itself carries. It sits before the target and budget
     * gates on purpose: those gates refuse most of a frame's draws, and a census taken after them
     * answers a different question (which draws this port chose to run, not what the guest
     * submitted). Measured (nl): a title frame is 580 draws and every one of them resolves to the
     * same position buffer and the same full-target quad. */
    {
        static unsigned long census_from;
        static int census_read;
        const char *ce = getenv("P2_GPU_DRAW_CENSUS");
        if (!census_read) {
            census_from = ce ? strtoul(ce, NULL, 10) : 0ul;
            census_read = 1;
        }
        static unsigned long census_lines;
        if (ce && ce[0] && ce[0] != '0' && draw_no >= census_from && census_lines < 600ul) {
            unsigned cw = 0, ch = 0, cp = 0;
            struct xf_image cim;
            struct p2_quad cq;
            float cm[16];
            float cu0 = 0.0f, cv0 = 0.0f, cu1 = 0.0f, cv1 = 0.0f;
            memset(&cq, 0, sizeof(cq));
            memset(&cim, 0, sizeof(cim));
            (void)p2_vo_surface(&cw, &ch, &cp);
            const int have_src = compose_source(&cim);
            const int got = (cw && ch) ? quad_prepare(nverts, &cq, cm, cw, ch) : 0;
            const int cuv = compose_uv_rect(nverts, &cu0, &cv0, &cu1, &cv1) >= 0;
            xf_vsharp cpos;
            const int chp = xf_vsharp_at(g_xf_attr_tab, 0u, &cpos);
            census_lines++;
            fprintf(stderr,
                    "[census] #%lu: cb 0x%08x <- T# 0x%08x %ux%u dfmt %u verts %u prim %u "
                    "quad (%.1f,%.1f)-(%.1f,%.1f) %s uv %d (%.3f,%.3f)-(%.3f,%.3f) "
                    "pos 0x%llx/%u vo 0x%x vs %08x %08x %08x %08x k %08x %08x %08x %08x "
                    "m %g %g %g %g\n",
                    draw_no, (uint32_t)cb, have_src ? (uint32_t)cim.base_field : 0u, cim.width,
                    cim.height, cim.dfmt, nverts, g_xf.uc[0x242], (double)cq.x0, (double)cq.y0,
                    (double)cq.x1, (double)cq.y1, got ? "placed" : "NO-TRANSFORM", cuv,
                    (double)cu0, (double)cv0, (double)cu1, (double)cv1,
                    (unsigned long long)(chp ? cpos.base : 0ull), chp ? cpos.stride : 0u,
                    g_xf.ctx[0x102u], g_xf.sh[0x4c], g_xf.sh[0x4d], g_xf.sh[0x4e], g_xf.sh[0x4f],
                    g_xf.sh[0x54],
                    g_xf.sh[0x55], g_xf.sh[0x56], g_xf.sh[0x57], (double)cm[0], (double)cm[5],
                    (double)cm[12], (double)cm[13]);
        }
    }
    /* `P2_GPU_VS_AT=bad`: the same print, but for the first three draws whose own quad collapses to
     * a point. Those draws are the ones the histogram shows as (960,540)-(960,540), and they are
     * the only draws in the run that are *not* full-target: whatever they carry is the one place a
     * per-draw rectangle could still be hiding. */
    {
        const char *ve = getenv("P2_GPU_VS_AT");
        if (ve && ve[0] == 'b' && ve[1] == 'a') {
            static unsigned shown;
            unsigned cw = 0, ch = 0, cp = 0;
            struct p2_quad q;
            float m[16];
            memset(&q, 0, sizeof(q));
            (void)p2_vo_surface(&cw, &ch, &cp);
            if (shown < 3u && cw && ch && nverts >= 3u && quad_prepare(nverts, &q, m, cw, ch) &&
                !(q.x0 <= 0.5f && q.y0 <= 0.5f && q.x1 >= (float)cw - 0.5f &&
                  q.y1 >= (float)ch - 0.5f)) {
                shown++;
                xf_vsharp cvs;
                const int cok = xf_vsharp_at(g_xf_attr_tab, 0u, &cvs);
                fprintf(stderr, "[vsbad] #%lu point (%.1f,%.1f) verts %u prim %u basis 0x%llx "
                                "stride %u dfmt %u\n",
                        draw_no, (double)q.x0, (double)q.y0, nverts, g_xf.uc[0x242],
                        (unsigned long long)(cok ? cvs.base : 0ull), cok ? cvs.stride : 0u,
                        cok ? cvs.dfmt : 0u);
                fprintf(stderr, "[vsbad] #%lu: vs", draw_no);
                for (unsigned k = 0x4cu; k <= 0x4fu; k++)
                    fprintf(stderr, " %08x", g_xf.sh[k]);
                fprintf(stderr, "\n");
                for (unsigned vv = 0; vv < nverts && vv < 4u; vv++) {
                    float gp[4] = {0.0f, 0.0f, 0.0f, 0.0f}, gq[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    float a0[4] = {0.0f, 0.0f, 0.0f, 0.0f}, a1[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    char tr[2000];
                    tr[0] = 0;
                    const int mask = xf_vs_run(g_xf_attr_tab, vv, gp, gq, tr, sizeof(tr));
                    const uint8_t *rec = cok ? xf_fetch_record(&cvs, vv) : NULL;
                    (void)xf_fetch(g_xf_attr_tab, 0u, vv, a0);
                    (void)xf_fetch(g_xf_attr_tab, 1u, vv, a1);
                    fprintf(stderr, "[vsbad] #%lu v%u mask %d slot0 (%.4f %.4f %.4f %.4f) slot1 "
                                    "(%.4f %.4f %.4f %.4f) prog p0 (%.4f %.4f %.4f %.4f)\n",
                            draw_no, vv, mask, (double)a0[0], (double)a0[1], (double)a0[2],
                            (double)a0[3], (double)a1[0], (double)a1[1], (double)a1[2],
                            (double)a1[3], (double)gq[0], (double)gq[1], (double)gq[2],
                            (double)gq[3]);
                    if (rec) {
                        fprintf(stderr, "[vsbad] #%lu v%u bytes:", draw_no, vv);
                        for (unsigned dd = 0; dd < 8u; dd++) {
                            uint32_t w;
                            memcpy(&w, rec + dd * 4u, 4u);
                            fprintf(stderr, " %08x", w);
                        }
                        fprintf(stderr, "\n");
                    }
                }
            }
        }
    }
    /* `P2_GPU_SH_DIFF=<draw>`: the registers that change from one draw to the next, for the first
     * twelve draws from that number. The census proves a whole stage carries an identical launch
     * state; this names the words that *do* move, so the per-draw variation is located rather than
     * guessed. */
    {
        const char *de = getenv("P2_GPU_SH_DIFF");
        if (de && de[0] && de[0] != '0') {
            static uint32_t prev_sh[P2_XF_SHREGS];
            static uint32_t prev_uc[0x400];
            /* The context file too: (nn) compared only `sh[]` and `uc[]`, so the one register that this
             * guest does rewrite between draws - context `0x102`, the vertex cursor - was invisible and
             * the probe reported "0 words changed" for draws that differ. Measured (oo) from the raw
             * stream; this closes the instrument's own blind spot. */
            static uint32_t prev_ctx[0x4000];
            static unsigned long from;
            static unsigned rows;
            static int read_from;
            if (!read_from) {
                from = strtoul(de, NULL, 10);
                read_from = 1;
            }
            if (draw_no >= from && rows <= 12ul) {
                if (rows > 0ul && draw_no > from) {
                    fprintf(stderr, "[shdiff] #%lu:", draw_no);
                    unsigned moved = 0;
                    for (unsigned k = 0; k < P2_XF_SHREGS; k++)
                        if (prev_sh[k] != g_xf.sh[k]) {
                            fprintf(stderr, " sh%03x %08x>%08x", k, prev_sh[k], g_xf.sh[k]);
                            moved++;
                        }
                    for (unsigned k = 0; k < 0x400u; k++)
                        if (prev_uc[k] != g_xf.uc[k]) {
                            fprintf(stderr, " uc%03x %08x>%08x", k, prev_uc[k], g_xf.uc[k]);
                            moved++;
                        }
                    for (unsigned k = 0; k < 0x4000u; k++)
                        if (prev_ctx[k] != g_xf.ctx[k]) {
                            fprintf(stderr, " ctx%03x %08x>%08x", k, prev_ctx[k], g_xf.ctx[k]);
                            moved++;
                        }
                    fprintf(stderr, " (%u words)\n", moved);
                }
                memcpy(prev_sh, g_xf.sh, sizeof(prev_sh));
                memcpy(prev_uc, g_xf.uc, sizeof(prev_uc));
                memcpy(prev_ctx, g_xf.ctx, sizeof(prev_ctx));
                rows++;
            }
        }
    }
    /* `P2_GPU_VB_DUMP=<draw>[,<draw>]`: at those draws, print the first 40 records of attribute 0's
     * buffer as position and attribute 1's as UV, next to the value of context register 0x102 (the
     * one word the guest rewrites between consecutive draws). This answers what the vertex buffer
     * actually holds beyond the draw's own six records: whether a per-draw vertex list is there and
     * the fetch is reading the wrong place, or the buffer really holds one record set. */
    {
        const char *e = getenv("P2_GPU_VB_DUMP");
        if (e && e[0]) {
            static unsigned long shown[4];
            static unsigned nshown;
            int hit = 0;
            const char *p = e;
            while (*p && nshown < 4u) {
                char *end = NULL;
                unsigned long v = strtoul(p, &end, 10);
                if (v == draw_no) {
                    hit = 1;
                    for (unsigned k = 0; k < 4u; k++)
                        if (shown[k] == v)
                            hit = 0;
                }
                p = (end && *end) ? end + 1 : end;
                if (!p)
                    break;
            }
            if (hit) {
                shown[nshown++] = draw_no;
                xf_vsharp vbd;
                const int okv = xf_vsharp_at(g_xf_attr_tab, 0u, &vbd);
                fprintf(stderr, "[vbd] #%lu verts %u prim %u voff 0x%x base 0x%llx stride %u\n",
                        draw_no, nverts, g_xf.uc[0x242], g_xf.ctx[0x102u],
                        (unsigned long long)(okv ? vbd.base : 0ull), okv ? vbd.stride : 0u);
                for (unsigned k = 0; okv && k < 700u; k++) {
                    float a[4] = {0.0f, 0.0f, 0.0f, 0.0f}, b[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    const int ha = xf_fetch(g_xf_attr_tab, 0u, k, a);
                    const int hb = xf_fetch(g_xf_attr_tab, 1u, k, b);
                    const uint8_t *rec = xf_fetch_record(&vbd, k);
                    uint32_t rw[8] = {0, 0, 0, 0, 0, 0, 0, 0};
                    if (rec)
                        for (unsigned q = 0; q < 8u; q++)
                            memcpy(&rw[q], rec + q * 4u, 4u);
                    fprintf(stderr,
                            "[vbd] v%02u pos %d (%.1f %.1f %.1f %.1f) uv %d (%.3f %.3f) raw"
                            " %08x %08x %08x %08x %08x %08x %08x %08x\n",
                            k, ha, (double)a[0], (double)a[1], (double)a[2], (double)a[3], hb,
                            (double)b[0], (double)b[1], rw[0], rw[1], rw[2], rw[3], rw[4], rw[5],
                            rw[6], rw[7]);
                }
                /* The draw's own vertices. GCN's `VGT_INDX_OFFSET` (context register 0x102) is the
                 * base vertex index the draw adds to every vertex ID, so the records this draw
                 * fetches are `[voff, voff+nverts)`. Printing that window beside the buffer's head
                 * decides, from the bytes, whether a draw reads its own geometry or the scaffolding
                 * an earlier draw left at record 0. */
                {
                    const uint32_t voff = quad_first_vertex();
                    const unsigned own0 = voff > 8u ? voff - 8u : 0u;
                    for (unsigned k = own0; okv && k < own0 + 24u; k++) {
                        float a[4] = {0.0f, 0.0f, 0.0f, 0.0f}, b[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                        const int ha = xf_fetch(g_xf_attr_tab, 0u, k, a);
                        const int hb = xf_fetch(g_xf_attr_tab, 1u, k, b);
                        fprintf(stderr, "[vbd] own v%u%s pos %d (%.1f %.1f %.1f) uv %d (%.4f %.4f)\n",
                                k, (k >= voff && k < voff + nverts) ? "*" : " ", ha,
                                (double)a[0], (double)a[1], (double)a[2], hb, (double)b[0],
                                (double)b[1]);
                    }
                }
            }
        }
    }
    /* `P2_GPU_GEOM_HIST=1`: the distribution of draw geometries over the whole run, keyed by the
     * position buffer, the quad's own pixel rectangle and its UV rectangle. The census answers
     * "what does the next 600 draws look like", which is one stage of a frame; this answers "how
     * many *distinct* geometries does the run produce, and do the per-sprite rectangles exist at
     * all". Reported every 20,000 draws, 16 rows, the rest counted as `other`. */
    {
        const char *he = getenv("P2_GPU_GEOM_HIST");
        if (he && he[0] && he[0] != '0') {
            static struct {
                uint64_t pos;
                float x0, y0, x1, y1, u0, v0, u1, v1;
                unsigned long n, first, last;
            } gh[16];
            static unsigned gn;
            static unsigned long seen, other, reported;
            unsigned cw = 0, ch = 0, cp = 0;
            (void)p2_vo_surface(&cw, &ch, &cp);
            struct p2_quad hq;
            float hm[16];
            float hu0 = 0.0f, hv0 = 0.0f, hu1 = 0.0f, hv1 = 0.0f;
            xf_vsharp hpos;
            memset(&hq, 0, sizeof(hq));
            const int hp = xf_vsharp_at(g_xf_attr_tab, 0u, &hpos);
            const int hg = (cw && ch && nverts >= 3u) ? quad_prepare(nverts, &hq, hm, cw, ch) : 0;
            const int hu = compose_uv_rect(nverts, &hu0, &hv0, &hu1, &hv1) >= 0;
            (void)hg;
            (void)hu;
            seen++;
            unsigned k = 0;
            for (; k < gn; k++) {
                if (gh[k].pos == (hp ? hpos.base : 0ull) && gh[k].x0 == hq.x0 &&
                    gh[k].y0 == hq.y0 && gh[k].x1 == hq.x1 && gh[k].y1 == hq.y1 &&
                    gh[k].u0 == hu0 && gh[k].v0 == hv0 && gh[k].u1 == hu1 && gh[k].v1 == hv1)
                    break;
            }
            if (k == gn) {
                if (gn < 16u) {
                    gh[gn].pos = hp ? hpos.base : 0ull;
                    gh[gn].x0 = hq.x0;
                    gh[gn].y0 = hq.y0;
                    gh[gn].x1 = hq.x1;
                    gh[gn].y1 = hq.y1;
                    gh[gn].u0 = hu0;
                    gh[gn].v0 = hv0;
                    gh[gn].u1 = hu1;
                    gh[gn].v1 = hv1;
                    gh[gn].first = draw_no;
                    gn++;
                } else {
                    other++;
                    k = 16u;
                }
            }
            if (k < 16u) {
                gh[k].n++;
                gh[k].last = draw_no;
            }
            if (seen % 20000ul == 0ul) {
                fprintf(stderr, "[hist] %lu draws, %u geometries (+%lu other):\n", seen, gn,
                        other);
                for (unsigned j = 0; j < gn; j++)
                    fprintf(stderr,
                            "[hist]   pos 0x%09llx quad (%.0f,%.0f)-(%.0f,%.0f) uv %.2f,%.2f-%.2f,%.2f"
                            " x%lu draws %lu..%lu\n",
                            (unsigned long long)gh[j].pos, (double)gh[j].x0, (double)gh[j].y0,
                            (double)gh[j].x1, (double)gh[j].y1, (double)gh[j].u0,
                            (double)gh[j].v0, (double)gh[j].u1, (double)gh[j].v1, gh[j].n,
                            gh[j].first, gh[j].last);
                reported = seen;
            }
            (void)reported;
        }
    }
    /* `P2_GPU_VS_AT=<draw>[-<draw>]`: at the named draw(s), print what the guest's **own** vertex
     * program fetches and exports for each vertex, next to the record the port's fixed attribute
     * slot reads. This answers one question and only one: is the per-draw geometry present in the
     * bytes at the draw, or is it absent there too? Without it, "the port reads too late" is an
     * assumption; with it, either the program's POS0 differs per draw (the state is there and the
     * port's fetch is the fault) or it is identical for every draw (the fault is upstream). */
    {
        const char *ve = getenv("P2_GPU_VS_AT");
        if (ve && ve[0] && !(ve[0] == 'b' && ve[1] == 'a')) {
            unsigned long va = strtoul(ve, NULL, 10), vb = va;
            const char *sep = strchr(ve, '-');
            if (!sep)
                sep = strchr(ve, ',');
            if (sep)
                vb = strtoul(sep + 1, NULL, 10);
            if (draw_no >= va && draw_no <= vb) {
                xf_vsharp cvs;
                const int cok = xf_vsharp_at(g_xf_attr_tab, 0u, &cvs);
                fprintf(stderr, "[vsat] #%lu: verts %u prim %u basis 0x%llx stride %u\n", draw_no,
                        nverts, g_xf.uc[0x242],
                        (unsigned long long)(cok ? cvs.base : 0ull), cok ? cvs.stride : 0u);
                fprintf(stderr, "[vsat] #%lu: vs user data", draw_no);
                for (unsigned k = 0x4cu; k <= 0x4fu; k++)
                    fprintf(stderr, " %08x", g_xf.sh[k]);
                fprintf(stderr, "\n");
                {
                    const uint64_t tab_at = (uint64_t)g_xf.sh[0x4c] |
                                            ((uint64_t)g_xf.sh[0x4d] << 32);
                    const uint8_t *tb = tab_at ? xf_resolve(tab_at, 96u) : NULL;
                    if (tb) {
                        fprintf(stderr, "[vsat] #%lu: table 0x%llx", draw_no,
                                (unsigned long long)tab_at);
                        for (unsigned k = 0; k < 12u; k++) {
                            uint32_t w;
                            memcpy(&w, tb + k * 4u, 4u);
                            fprintf(stderr, "%s%08x", (k % 4u) ? " " : " |", w);
                        }
                        fprintf(stderr, "\n");
                    }
                }
                for (unsigned vv = 0; vv < nverts && vv < 8u; vv++) {
                    float gp[4] = {0.0f, 0.0f, 0.0f, 0.0f}, gq[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    float a0[4] = {0.0f, 0.0f, 0.0f, 0.0f}, a1[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    char tr[4096];
                    tr[0] = 0;
                    const int mask = xf_vs_run(g_xf_attr_tab, vv, gp, gq, tr, sizeof(tr));
                    const uint8_t *rec = cok ? xf_fetch_record(&cvs, vv) : NULL;
                    (void)xf_fetch(g_xf_attr_tab, 0u, vv, a0);
                    (void)xf_fetch(g_xf_attr_tab, 1u, vv, a1);
                    fprintf(stderr,
                            "[vsat] #%lu v%u mask %d prog POS0 (%.4f %.4f %.4f %.4f) p0 "
                            "(%.4f %.4f %.4f %.4f) slot0 (%.4f %.4f %.4f %.4f) slot1 "
                            "(%.4f %.4f %.4f %.4f) rec 0x%llx\n",
                            draw_no, vv, mask, (double)gp[0], (double)gp[1], (double)gp[2],
                            (double)gp[3], (double)gq[0], (double)gq[1], (double)gq[2],
                            (double)gq[3], (double)a0[0], (double)a0[1], (double)a0[2],
                            (double)a0[3], (double)a1[0], (double)a1[1], (double)a1[2],
                            (double)a1[3], (unsigned long long)(rec ? (uintptr_t)rec : 0ull));
                    if (rec) {
                        fprintf(stderr, "[vsat] #%lu v%u bytes:", draw_no, vv);
                        for (unsigned dd = 0; dd < 8u; dd++) {
                            uint32_t w;
                            memcpy(&w, rec + dd * 4u, 4u);
                            fprintf(stderr, " %08x", w);
                        }
                        fprintf(stderr, "\n");
                    }
                    if (tr[0])
                        fprintf(stderr, "[vsat] #%lu v%u %s\n", draw_no, vv, tr);
                    if (vv == 0u)
                        break; /* one vertex's trace is enough to see every fetch */
                }
            }
        }
    }
    int offscreen = 0;
    if (presented < 0 && !present_source) {
        /* Offscreen targets are opt-in: the machinery that writes them (the sampling blit) has
         * nothing to sample in this build, because the guest never uploads the textures its draws
         * name, and following every offscreen draw costs the presenting path (measured: 52.4
         * flips/s with it on, 57.9 with the scanout-only path, 59 with composition idle).
         * `P2_GPU_COMPOSE_OFFSCREEN=1` turns it on for a run that wants that evidence. */
        if (!compose_offscreen())
            return 0;
        if (!cb || !xf_resolve_gcn((uint32_t)cb, 0x1000u))
            return 0;
        offscreen = 1;
    }
    /* The budget exists to stop the offscreen work from eating the frame path. It must not govern a
     * draw whose target is a registered flip buffer: that draw is the presented frame, and refusing it
     * is how every flip of this title dumped 0 non-black while the composition reported the writes
     * (measured (nf): 199,923 of 200,000 draws skipped, 0 writes into the flip buffers, while the
     * guest named the flip buffers as a target 2,325 times). */
    /* A draw that fills a surface the presented frame samples is part of that frame, so the budget
     * must not govern it either: the budget is measured on the host clock, so gating the chain by it
     * made the presented pixels a function of how fast the host ran (measured (bm): the same flip came
     * out as the guest's own art in one run and a white wedge over black in another). Only work whose
     * result no presented frame reads stays behind the budget. */
    if (!presented_ok && !present_source && !compose_budget_ok()) {
        /* A draw the allowance drops writes nothing into its target, so a flip buffer it names must
         * stop reading an alias: the alias is only valid while no other draw has touched the buffer
         * (measured (gu)). */
        if (presented >= 0 && presented < 8)
            g_present_alias[presented] = NULL;
        compose_tail_note(draw_no, (uint32_t)cb, (uint32_t)g_xf.sh[0x10], 0, 0, 0, 0xFFu, 0, 0.0f,
                          0.0f, 0.0f, 0.0f, 0, CT_TAIL_SKIP_BUDGET, NULL, NULL, 0, 0, 0);
        g_compose_skipped++;
        return 0;
    }
    unsigned w = 0, h = 0, pitch = 0;
    if (p2_vo_surface(&w, &h, &pitch) != 0 || !w || !h)
        return 0;
    /* A draw with no texture is a solid fill of its own vertex colour, and it has to be handled
     * here: the source read below needs a T#, so the earlier order returned before any executor
     * saw these draws, which is why `0x01f9bf80` - the surface the whole chain samples - stayed
     * zero (measured (ms): `[memdump] 0xf9bf8000` 0 of 1 MiB non-zero at flip 100). */
    /* `SH 0x10` holding nothing is a draw with no source at all: a solid fill of its own vertex
     * colour, handled here because the source read below needs a T#.
     * The same holds for a draw whose bound pixel program holds no `IMAGE_SAMPLE`: it paints its own
     * vertex colour, and the descriptor at SH 0x10 is not its source ((ha) measured the glyph sheet the
     * stale descriptor painted). Such a draw is painted as an untextured quad from **its own window**,
     * which is what its records say: `[compose] draw #17940: window 436 quad yes (0.0,0.0)-(1920.0,1080.0)
     * colour yes (1.00,1.00,1.00,0.98)` is the page's full-target white fill, and #17941/#17942 are
     * (951,930)-(967,963) and (964,929)-(981,964) at colour (0.91,0.88,0.91), i.e. sprite pieces. The
     * head fallback is *not* used here: the head quad carries another draw's black colour, and a fill
     * of it painted every presented frame black (measured 2026-12-12 (hb), 0 non-black pixels, 4 dumped
     * frames cleared). Degenerate members (#17943/#17944: 0x2 and 0x0 pixel quads) paint nothing, which
     * is what the guest's own records say they do. */
    int own_window_fill = 0;
    if ((uint32_t)g_xf.sh[0x10] != 0u && !p2_draw_samples_image()) {
        struct xf_image tim;
        if (compose_source(&tim) && tim.dfmt == 37u)
            own_window_fill = 1;
    }
    if ((uint32_t)g_xf.sh[0x10] == 0u || own_window_fill) {
        uint8_t *d = NULL;
        unsigned dp = w * 4u;
        if (presented >= 0) {
            uint64_t reg = 0;
            if (p2_vo_buffer_address(presented, &reg) == 0 && reg) {
                d = (uint8_t *)(uintptr_t)reg;
                dp = pitch;
            }
        } else {
            /* The CB register holds the address in 256-byte units without the mapping tag, the same
             * form the present-source check restores. Resolving the raw word pointed the fill at a
             * different (still resolvable) address, which is why the surface stayed zero (measured
             * (mt): `[memdump] 0xf9bf8000` 0 of 1 MiB non-zero while the fill reported 2,074,080
             * pixels written). */
            const uint64_t cba = (cb << 8) | xf_map_tag();
            /* The tagged form first: it is the address the compositor's own source read uses, and
             * truncating it to `(uint32_t)` handed the unit resolver a word that resolves as a byte
             * address inside a different extent. The fill layer was written there while every copy
             * read the tagged address, so the whole chain carried zeros (measured 2026-12-10 (ct):
             * `[tscan] draw 1 obj 0x6001bf800000` while `[tscan] draw 9 src 0x6001f9bf8000`). */
            d = (uint8_t *)(uintptr_t)xf_resolve(cba, (uint64_t)dp * (uint64_t)h);
            if (!d)
                d = (uint8_t *)(uintptr_t)xf_resolve_gcn((uint32_t)cba, (uint64_t)dp * (uint64_t)h);
            if (!d)
                d = (uint8_t *)(uintptr_t)xf_resolve_gcn((uint32_t)cba, 0x1000u);
            fprintf(stderr, "[quad] fill dst: cb 0x%llx -> 0x%llx %s\n", (unsigned long long)cb,
                    (unsigned long long)cba, d ? "resolves" : "no record");
        }
        /* No repeat guard here. A key of target + colour is not enough to skip a fill: two members of
         * this family share `cb 0x01f9bf80` and the colour `(0.91,0.88,0.91)` and cover different rects
         * (`#17941` (951,930)-(967,963), `#17942` (964,929)-(981,964)), so the second would be dropped
         * while nothing had painted between them. Only a fill that covers the whole target would be
         * provably redundant, and the measured cost of running these is inside the host's noise. */
        /* An own-window fill keeps its own vertex records; a draw with no descriptor keeps the
         * standing head/own-window rule of `quad_exec()`. */
        /* The window rule of `quad_draw_first()` also required a UV rectangle, which an untextured
         * draw never has, and a variant that used a positioned window without one left the frame
         * byte-for-byte the same (measured (if)): those draws are zero-area stems - #17496's own
         * window 442 holds (960,950)..(960,952), 0 pixels wide - so they paint nothing either way and
         * the head path stays. */
        const int fill_ok =
            d && (own_window_fill ? quad_exec_one(draw_no, d, w, h, dp, NULL, quad_first_vertex(), nverts)
                                  : quad_exec(draw_no, d, w, h, dp, NULL, nverts));
        compose_tail_note(draw_no, (uint32_t)cb, 0u, 0, 0, 0, 0xFFu, 0, 0.0f, 0.0f, 0.0f, 0.0f, 0,
                          fill_ok ? CT_TAIL_FILL : CT_TAIL_FILL_NO_GEOM, NULL, fill_ok ? d : NULL,
                          dp, w, h);
        /* `P2_GPU_FILL_TRACE=1` (probe, 2026-12-12 (if)): a draw with no texture descriptor that
         * writes nothing is a clear the frame may be expecting, so its own vertex state is printed
         * rather than left as "no geometry": the attribute table, the position descriptor, the
         * window and the first records the same `xf_fetch()` the quad path uses. */
        if (!fill_ok && getenv("P2_GPU_FILL_TRACE")) {
            static unsigned told_fill;
            /* `P2_GPU_FILL_TRACE_FROM=<flip>`: start the trace at that flip. The loading phase alone
             * spends the cap, so without it the title's own failed fills are never printed
             * (measured 2026-12-12 (jb)). */
            static unsigned long fill_from;
            static int fill_from_read;
            if (!fill_from_read) {
                fill_from_read = 1;
                const char *e = getenv("P2_GPU_FILL_TRACE_FROM");
                fill_from = e ? strtoul(e, NULL, 0) : 0ul;
            }
            if (p2_vo_flips() >= fill_from && told_fill++ < 6u) {
                float fm[16];
                const int have_m = quad_matrix(fm);
                fprintf(stderr, "[filltrace] #%lu: matrix %s", draw_no, have_m ? "ok" : "NONE");
                for (unsigned k = 0; have_m && k < 16u; k++)
                    fprintf(stderr, "%s%g", (k % 4u) ? " " : " |", (double)fm[k]);
                fprintf(stderr, "\n");
                xf_vsharp fp, fu;
                const int hp = xf_vsharp_at(g_xf_attr_tab, 0u, &fp);
                const int hu = xf_vsharp_at(g_xf_attr_tab, 1u, &fu);
                const unsigned wf = quad_first_vertex();
                fprintf(stderr,
                        "[filltrace] #%lu: cb 0x%08x %ux%u verts %u prim %u window %u first %u "
                        "pos %s 0x%llx/%u dfmt %u uv %s 0x%llx/%u ctx102 0x%x blend %08x\n",
                        draw_no, (unsigned)(uint32_t)cb, w, h, nverts, g_xf.uc[0x242], wf,
                        quad_draw_first(nverts), hp ? "ok" : "MISSING",
                        (unsigned long long)(hp ? fp.base : 0ull), hp ? fp.stride : 0u,
                        hp ? fp.dfmt : 0u, hu ? "ok" : "MISSING",
                        (unsigned long long)(hu ? fu.base : 0ull), hu ? fu.stride : 0u,
                        g_xf.ctx[0x102u], g_xf.ctx[0x1E0u]);
                for (unsigned k = 0; k < 6u; k++) {
                    float p4[4] = {0.0f, 0.0f, 0.0f, 0.0f}, t4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    const int a = xf_fetch(g_xf_attr_tab, 0u, wf + k, p4);
                    const int b = xf_fetch(g_xf_attr_tab, 1u, wf + k, t4);
                    fprintf(stderr, "[filltrace]   rec %u: pos %s (%.1f,%.1f) uv %s (%.4f,%.4f)\n", k,
                            a ? "ok" : "MISSING", (double)p4[0], (double)p4[1], b ? "ok" : "MISSING",
                            (double)t4[0], (double)t4[1]);
                }
            }
        }
        if (fill_ok) {
            p2_target_note(d);
            if (presented >= 0)
                p2_flip_write_note(draw_no, 0, d, w, h, dp);
            return 1;
        }
        /* The fill wrote nothing, so a flip buffer this draw names must stop reading an alias: the
         * alias is only valid while no other draw has touched the buffer (measured (gu)), and this
         * route reaches the same contract the texture refusal makes below. */
        if (presented >= 0 && presented < 8)
            g_present_alias[presented] = NULL;
        return 0;
    }
    struct xf_image im;
    /* A texture (dfmt 37) is only ever painted by sampling it, so its descriptor has to be the one the
     * bound program names: when the program holds no `IMAGE_SAMPLE`, SH 0x10 is another draw's font
     * page and painting it put the whole glyph sheet on the frame (measured 2026-12-12 (ha),
     * `[page] draw #21113 ... band pixel program: sample 0`). A surface (dfmt 10) is a 1:1 rect copy
     * and needs no sampler, which is why the test is on the texture case alone: gating the copies too
     * took the page's own composition apart and left 2.3 % of the frame black (measured (hb), the
     * refused draws' T# being `01f9bf80`/`01f88900`). */
    if (!compose_source(&im) || (im.dfmt == 37u && !p2_draw_samples_image())) {
        /* A draw the refusal drops writes nothing into its target, so a flip buffer it names must
         * stop reading an alias: the alias is only valid while no other draw has touched the buffer
         * (measured (gu), and the same clear the budget-skip path makes at the top of this function). */
        if (presented >= 0 && presented < 8)
            g_present_alias[presented] = NULL;
        /* Visible, because a silently dropped draw reads as a missing layer: the T# at SH 0x10 is
         * user data and outlives the program that wrote it (2026-12-12 (ha)). */
        static unsigned told_nosample;
        if (getenv("P2_GPU_UI_TRACE") && told_nosample++ < 400u) {
            /* What the dropped draw really is: its own window's coverage and colour beside the
             * target, blend and scissor it names, so the disposition is chosen from the guest's own
             * records instead of from the head fallback (2026-12-12 (hb)). */
            const unsigned w = quad_first_vertex();
            float x0 = 1.0e30f, y0 = 1.0e30f, x1 = -1.0e30f, y1 = -1.0e30f, c[4] = {0, 0, 0, 0};
            int any = 0;
            for (unsigned v = 0; v < 6u; v++) {
                float f[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                if (!xf_fetch(g_xf_attr_tab, 0u, w + v, f))
                    continue;
                any = 1;
                if (f[0] < x0)
                    x0 = f[0];
                if (f[0] > x1)
                    x1 = f[0];
                if (f[1] < y0)
                    y0 = f[1];
                if (f[1] > y1)
                    y1 = f[1];
            }
            const int hc = xf_fetch(g_xf_attr_tab, 2u, w, c);
            fprintf(stderr,
                    "[compose] draw #%lu: T# %08x %08x %08x %08x is not this draw's source; window "
                    "%u quad %s (%.1f,%.1f)-(%.1f,%.1f) colour %s (%.2f,%.2f,%.2f,%.2f) cb 0x%08x "
                    "blend %08x scissor %08x %08x presented %d\n",
                    draw_no, g_xf.sh[0x10], g_xf.sh[0x11], g_xf.sh[0x12], g_xf.sh[0x13], w,
                    any ? "yes" : "NONE", (double)x0, (double)y0, (double)x1, (double)y1,
                    hc ? "yes" : "MISSING", (double)c[0], (double)c[1], (double)c[2], (double)c[3],
                    (unsigned)(uint32_t)cb, g_xf.ctx[0x1E0u], g_xf.ctx[0x00Cu], g_xf.ctx[0x00Du],
                    presented);
        }
        return 0;
    }
    /* `P2_GLYPH_WATCH=1`: arm the range write watch on the glyph page's own vertex records once a
     * title frame is on screen, so the guest instruction that appends a glyph quad names itself (the
     * same method (di) used for the page quad). Non-acting beyond the watch. */
    {
        static int armed;
        static int on = -1;
        if (on < 0)
            on = getenv("P2_GLYPH_WATCH") != NULL;
        /* The window is armed on a *glyph* draw, not on any 2048-page draw: the wordmark quad shares the
         * page and is appended once per frame at a fixed cursor, which is what the first arming
         * measured (2026-12-14 (lj): every store landed at offset 0 of the window). A text glyph is a
         * small quad low on the screen, so the arming waits for one. */
        unsigned gcw = 0, gch = 0, gcp = 0;
        struct p2_quad gq;
        float gm[16];
        memset(&gq, 0, sizeof(gq));
        const int gsmall = p2_vo_surface(&gcw, &gch, &gcp) == 0 && gcw && gch &&
                           quad_prepare_from(quad_draw_first(nverts), nverts, &gq, gm, gcw, gch) &&
                           (gq.x1 - gq.x0) < 40.0f && (gq.y1 - gq.y0) < 45.0f &&
                           gq.y0 > 1000.0f && gq.y1 < 1080.0f && gq.x0 > 780.0f && gq.x1 < 1130.0f;
        if (on && !armed && p2_vo_flips() >= 400u && im.dfmt == 37u && im.width == 2048u &&
            nverts == 6u && gsmall) {
            xf_vsharp gw;
            if (xf_vsharp_at(g_xf_attr_tab, 0u, &gw) && gw.base && gw.stride == 32u) {
                const unsigned gwf = quad_draw_first(nverts);
                const uint64_t off = (uint64_t)gwf * 32ull;
                const uint8_t *gh = xf_resolve(gw.base + off, 0x1000u);
                if (gh && p2_watch_write_repeat((uintptr_t)gh, 0x1000u, "glyph-records")) {
                    armed = 1;
                    fprintf(stderr, "[glyphwatch] armed at draw #%lu: base 0x%llx first %u host %p\n",
                            draw_no, (unsigned long long)gw.base, gwf, (const void *)gh);
                }
            }
        }
    }
    const uint64_t saddr = (im.base_field << 8) | xf_map_tag();
    const unsigned sw = im.width, sh2 = im.height, dfmt = im.dfmt;
    const uint8_t *src = dfmt == 10u ? xf_resolve(saddr, (uint64_t)sw * (uint64_t)sh2 * 4u) : NULL;
    if (dfmt == 10u && !src)
        return 0;
    uint8_t *dst = NULL;
    if (presented >= 0) {
        uint64_t reg = 0;
        if (p2_vo_buffer_address(presented, &reg) != 0 || !reg)
            return 0;
        dst = (uint8_t *)(uintptr_t)reg;
    } else {
        /* An offscreen target's pitch is its own width in texels: the guest's colour-buffer pitch
         * register is not written by this engine's stream, and the presentation surface sets the
         * target geometry. The source's width was used here, which is right only when source and
         * target are the same size: a 4096-wide atlas drawing into the 1920-wide composite wrote
         * its rows 16 KB apart and the picture arrived as diagonal bands (measured (nf)). */
        (void)sw;
        pitch = w * 4u;
        /* The target word is the same 256-byte unit the fill path restores a mapping tag to, and
         * that path's comment records why: the raw word resolves as well, but to a different
         * address, so the surface the draw names stays zero (measured (mt)). This branch kept the
         * raw word, so the 38 composite draws reported a target while the surface the present copy
         * samples stayed empty: measured 2026-12-10 (cc), `memdump 0xf9bf8000` 262,144 non-zero
         * bytes (the fill layer, written through the restored form) and `memdump 0xf8890000` 0 of
         * 1 MiB (the composite, written through the raw form). */
        int shifted = 1;
        uint64_t cba = p2_compose_target_addr((uint32_t)cb, xf_map_tag(), 0);
        /* The tagged 64-bit address first, the same call the source read above uses: truncating it
         * to 32 bits let the unit resolver answer with a different, still-mapped extent, so the 38
         * composite draws wrote where nothing reads them (measured 2026-12-10 (ct)). */
        dst = (uint8_t *)(uintptr_t)xf_resolve(cba, (uint64_t)pitch * h);
        if (!dst)
            dst = (uint8_t *)(uintptr_t)xf_resolve_gcn((uint32_t)cba, (uint64_t)pitch * h);
        if (!dst)
            dst = (uint8_t *)(uintptr_t)xf_resolve_gcn((uint32_t)cba, 0x1000u);
        if (!dst) {
            /* The other form is still tried, so a word that really is a full 32-bit address keeps
             * resolving instead of being refused. */
            shifted = 0;
            cba = p2_compose_target_addr((uint32_t)cb, xf_map_tag(), 1);
            dst = (uint8_t *)(uintptr_t)xf_resolve_gcn((uint32_t)cba, (uint64_t)pitch * h);
            if (!dst)
                dst = (uint8_t *)(uintptr_t)xf_resolve_gcn((uint32_t)cba, 0x1000u);
        }
        static unsigned told_target;
        if (told_target++ < 6u)
            fprintf(stderr,
                    "[compose] offscreen target: cb 0x%llx -> 0x%llx (%s form) %s, %ux%u pitch %u\n",
                    (unsigned long long)cb, (unsigned long long)cba,
                    shifted ? "256-byte-unit" : "as given", dst ? "resolves" : "no record", w, h,
                    pitch);
        if (!dst)
            return 0;
    }
    (void)offscreen;
    /* Which kind of draw this is, from the guest's own data: a real full-surface copy (its quad
     * covers the target and its UVs are 0..1), a textured quad (its own rect and UVs), or neither.
     * The source being as large as the target is NOT the test: every one of this frame's 38 UI draws
     * samples a full-size surface while drawing a sub-rect of it, and taking those for identity
     * copies is what left the picture at the fill layer (2026-12-09 (mq)). */
    float qu0 = 0.0f, qv0 = 0.0f, qu1 = 0.0f, qv1 = 0.0f;
    /* The draw's own window, not the buffer head: the `covers` test below decides between an identity
     * copy and a textured quad, and record 0 holds an earlier full-target scaffold that made every
     * draw look like a full-surface copy (2026-12-09 (mq)'s "38 whole-surface memcpys"). */
    /* The window is the draw's own, so the UV rectangle is the sprite's and not the page's. */
    const unsigned vfirst = quad_draw_first(nverts);
    const int uv_slot = compose_uv_rect_from(vfirst, nverts, &qu0, &qv0, &qu1, &qv1);
    int have_uv = uv_slot >= 0;
    int covers = 0;
    struct p2_quad qq;
    memset(&qq, 0, sizeof(qq));
    {
        /* The route only needs the quad's positions, which `quad_prepare()` fills; the attribute fetch
         * that used to follow it here was repeated inside `quad_exec_one()` and cost part of the
         * "before the decision" time of every draw (measured (br): 0.57-1.16 ms per flip). */
        float mm[16];
        if (quad_prepare_from(vfirst, nverts, &qq, mm, w, h))
            covers = p2_compose_quad_covers(qq.x, qq.y, qq.n, w, h);
    }
    const int kind = p2_compose_route((uint32_t)im.base_field, (uint32_t)cb, covers, have_uv, qu0,
                                      qv0, qu1, qv1);
    /* A copy of one composite surface into the other carries a vertex count that is not its own - the
     * word is the header of the packet that follows (`3221321984`, measured (ff) and again (ig)) - and
     * its own four-record window holds no UV attribute at all. The route then had no UV rect to test,
     * read one from 32 records of the *next* draws, and `quad_exec()` painted the buffer head's
     * full-target scaffold for it: a warped copy of the previous frame, which is what the pale
     * duplicate logo and the triangular ray wedges are made of (measured 2026-12-12 (ig): refusing
     * these draws leaves the composition white, so the copy itself is the guest's own frame carry).
     *
     * The copy is what the guest asked for, so it is performed as one: a row copy of the source's
     * whole extent into the target. That is the (ff) rule (`u 0..1 v 0..1` for these copies) applied to
     * the paint and not only to the census. A draw whose window *does* resolve never reaches this
     * branch, so textured art keeps its own quad and UVs. */
    static int owncopy_on = -1;
    if (owncopy_on < 0) {
        const char *e = getenv("P2_GPU_OWNCOPY");
        owncopy_on = !(e && *e == '0');
    }
    if (owncopy_on && sane_nverts(nverts) != nverts && dfmt == 10u && src && dst && im.width == w &&
        im.height == h) {
        float z0 = 0.0f, z1 = 0.0f, z2 = 0.0f, z3 = 0.0f;
        if (compose_uv_rect_from(vfirst, sane_nverts(nverts), &z0, &z1, &z2, &z3) < 0) {
            static unsigned told_owncopy;
            if (told_owncopy++ < 4u)
                fprintf(stderr,
                        "[owncopy] draw #%lu: cb 0x%08x <- T# 0x%08x %ux%u, nverts %u is not this "
                        "draw's and its window has no uv rect: copied 1:1\n",
                        draw_no, (unsigned)(uint32_t)cb, (unsigned)(uint32_t)im.base_field, im.width,
                        im.height, nverts);
            /* (jj) This copy writes a whole surface outside the draw path, so a fused blend group
             * pending on it is settled first (audit finding, code-reviewer (jj)). */
            if (g_bg.active)
                blend_group_flush();
            if (src != dst) {
                const size_t row = (size_t)(pitch < w * 4u ? pitch : w * 4u);
                for (unsigned y = 0; y < h; y++)
                    memcpy(dst + (size_t)y * (size_t)pitch, src + (size_t)y * (size_t)pitch, row);
            }
            p2_target_note(dst);
            compose_tail_note(draw_no, (uint32_t)cb, (uint32_t)im.base_field, im.width, im.height,
                              im.dfmt, kind, covers, qu0, qv0, qu1, qv1, have_uv, CT_TAIL_COPY,
                              qq.c[0], dst, pitch, w, h);
            g_compose_calls++;
            g_compose_pixels += (unsigned long)w * (unsigned long)h;
            return 1;
        }
    }
    /* `P2_GPU_RECT_TRACE=x0,y0,x1,y1` (probe, 2026-12-12 (ig)): every draw whose own quad touches
     * that target rectangle, in stream order, with its UV rect, its source dims and its route class.
     * The `[census]` line cannot answer this: it prepares the quad from the buffer head, so every
     * draw reads as the full-target scaffold. This one reads the draw's own window, the same one
     * `quad_exec()` paints. Non-acting: it prints and decides nothing. */
    {
        static int rt[4] = {-1, 0, 0, 0};
        static int rt_read;
        if (!rt_read) {
            rt_read = 1;
            const char *e = getenv("P2_GPU_RECT_TRACE");
            if (e && e[0])
                (void)sscanf(e, "%d,%d,%d,%d", &rt[0], &rt[1], &rt[2], &rt[3]);
        }
        static unsigned long rt_from = 0ul;
        static int rt_from_read;
        if (!rt_from_read) {
            rt_from_read = 1;
            const char *f = getenv("P2_GPU_RECT_TRACE_FROM");
            rt_from = f ? strtoul(f, NULL, 0) : 0ul;
        }
        /* `P2_GPU_RECT_DFMT=<n>` (probe, 2026-12-12 (ik)): restrict the rectangle trace to draws whose
         * own T# has that data format. The composite's surface copies (dfmt 10) fill the cap at every
         * flip, so the texture draws that build the picture were never printed in the region that
         * matters. Non-acting: it filters the print only. */
        static int rt_dfmt = -1;
        static int rt_dfmt_read;
        if (!rt_dfmt_read) {
            rt_dfmt_read = 1;
            const char *g = getenv("P2_GPU_RECT_DFMT");
            rt_dfmt = (g && g[0]) ? atoi(g) : -1;
        }
        /* `P2_GPU_RECT_FLIP=<flip>` (probe, 2026-12-12 (ja)): start the rectangle trace at this flip,
         * so the 400-line cap falls on the frame whose PNG is dumped instead of the loading phase. */
        static unsigned long rt_flip;
        static int rt_flip_read;
        if (!rt_flip_read) {
            rt_flip_read = 1;
            const char *g = getenv("P2_GPU_RECT_FLIP");
            rt_flip = g ? strtoul(g, NULL, 0) : 0ul;
        }
        if (rt[0] >= 0 && draw_no >= rt_from && p2_vo_flips() >= rt_flip) {
            static unsigned told_rect;
            const int inside = qq.ok && qq.x1 > (float)rt[0] && qq.x0 < (float)rt[2] &&
                               qq.y1 > (float)rt[1] && qq.y0 < (float)rt[3] &&
                               (rt_dfmt < 0 || (int)im.dfmt == rt_dfmt);
            if (inside && told_rect++ < 400u) {
                fprintf(stderr,
                        "[rect] flip %lu #%lu: cb 0x%08x T# 0x%08x %ux%u dfmt %u kind %d covers %d "
                        "first %u head %d nverts %u qn %u prim %u quad (%.1f,%.1f)-(%.1f,%.1f) "
                        "uv (%.4f,%.4f)-(%.4f,%.4f) blend0 %08x\n",
                        p2_vo_flips(), draw_no, (unsigned)(uint32_t)cb,
                        (unsigned)(uint32_t)im.base_field, im.width, im.height, im.dfmt, kind,
                        covers, vfirst, quad_first_vertex() != 0u && vfirst == 0u, nverts, qq.n,
                        g_xf.uc[0x242u], (double)qq.x0, (double)qq.y0, (double)qq.x1, (double)qq.y1,
                        (double)qu0, (double)qv0, (double)qu1, (double)qv1, g_xf.ctx[0x1E0u]);
                /* `P2_GPU_RECT_VERTS=1`: every record the draw's own window names, with its UV,
                 * so a list longer than one quad and a repeated corner's repeated UV are read
                 * instead of inferred (2026-12-12 (ja)). Non-acting. */
                if (getenv("P2_GPU_RECT_VERTS") && qq.ok) {
                    fprintf(stderr, "[rect] flip %lu #%lu corners:", p2_vo_flips(), draw_no);
                    for (unsigned rv = 0; rv < nverts && rv < 32u; rv++) {
                        float rp[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                        if (!xf_fetch(g_xf_attr_tab, 0u, vfirst + rv, rp))
                            break;
                        /* The UV slot the caller classified the draw with, so a repeated corner's
                         * repeated UV can be read instead of assumed (2026-12-12 (ja)). */
                        float ruv[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                        const int has_uv = uv_slot >= 0 &&
                                           xf_fetch(g_xf_attr_tab, (unsigned)uv_slot, vfirst + rv,
                                                    ruv);
                        fprintf(stderr, " (%u:%.1f,%.1f uv %.4f,%.4f)", rv, (double)rp[0],
                                (double)rp[1], has_uv ? (double)ruv[0] : 0.0,
                                has_uv ? (double)ruv[1] : 0.0);
                    }
                    fprintf(stderr, "\n");
                }
            }
            /* Whether a cropped UV rect is the guest's own vertex data or the scan's census of a
             * disbelieved count: the first six cropped copies of a full-size surface print the uv of
             * each record their window names, read with the four-record window the paint uses. */
            static unsigned told_uvrec;
            if (inside && told_uvrec < 6u && have_uv && (qu1 < 0.999f || qv1 < 0.999f) &&
                im.width == w) {
                float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
                const int uslot = compose_uv_rect_from(vfirst, 4u, &a0, &a1, &a2, &a3);
                told_uvrec++;
                fprintf(stderr, "[uvrec] draw #%lu cb 0x%08x nverts %u slot %d crop4 (%.4f,%.4f)-(%.4f,%.4f):",
                        draw_no, (unsigned)(uint32_t)cb, nverts, uslot, (double)a0, (double)a1,
                        (double)a2, (double)a3);
                for (unsigned i = 0; i < 8u; i++) {
                    float f[4];
                    if (uslot < 0 || !xf_fetch(g_xf_attr_tab, (unsigned)uslot, vfirst + i, f))
                        break;
                    fprintf(stderr, " %u=(%g,%g)", i, (double)f[0], (double)f[1]);
                }
                fprintf(stderr, "\n");
            }
        }
    }
    /* `P2_GPU_ONLY_BAND=1` (probe, 2026-12-12 (il)): paint **only** the whole-target draws that carry a
     * cropped UV rect, and skip every other draw. The class is the one the (ik) trace named (`#19722
     * quad (0,0)-(1920,1080) uv (0.4890,0.5926)-(0.5680,0.6546)`); this answers what it alone puts on
     * the frame instead of inferring it from an A/B in which removing it also removes the logo. Every
     * skipped draw is charged to the allowance as if it had run, so the same draws run in both arms.
     * Non-acting unless set. */
    static int only_band = -1;
    if (only_band < 0) {
        const char *e = getenv("P2_GPU_ONLY_BAND");
        only_band = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    if (only_band) {
        const int band = im.dfmt == 37u && covers && have_uv && (qu1 - qu0) < 0.5f &&
                         (qv1 - qv0) < 0.5f;
        if (!band) {
            g_compose_pixels += (unsigned long long)w * (unsigned long long)h;
            return 0;
        }
    }
    /* `P2_GPU_SKIP_FULLPAGE=1` (probe, 2026-12-12 (if)): do not paint a whole-target stretch of a
     * texture's whole extent. The draw is painted from its own records and nothing is inferred here;
     * this only answers what the frame is without it, so the sheet's contribution is measured instead
     * of guessed. The write is charged to the allowance as if it had run, so the same draws run in
     * both arms of an A/B and only these pixels differ. */
    static int skip_fullpage = -1;
    if (skip_fullpage < 0)
        skip_fullpage = getenv("P2_GPU_SKIP_FULLPAGE") != NULL;
    if (skip_fullpage && im.dfmt == 37u && have_uv && (qu1 - qu0) > 0.9f &&
        (qv1 - qv0) > 0.9f) {
        static unsigned told_skip;
        if (told_skip++ < 8u)
            fprintf(stderr,
                    "[skipfull] #%lu: cb 0x%08x <- T# 0x%08x %ux%u uv (%.4f,%.4f)-(%.4f,%.4f) "
                    "quad (%.0f,%.0f)-(%.0f,%.0f) covers %d\n",
                    draw_no, (unsigned)(uint32_t)cb, (unsigned)(uint32_t)im.base_field, im.width,
                    im.height, (double)qu0, (double)qv0, (double)qu1, (double)qv1, (double)qq.x0,
                    (double)qq.y0, (double)qq.x1, (double)qq.y1, covers);
        g_compose_pixels += (unsigned long long)w * (unsigned long long)h;
        return 0;
    }

    /* `P2_GPU_COMPOSE_STATS`: the inventory of (target, texture) pairs, printed the first time each
     * pair appears. The trace lines are capped, so a run's picture had to be inferred from a window;
     * this prints every pair a draw actually uses, with the draw that used it first, which is what
     * says whether any draw samples an atlas at all. */
    if (getenv("P2_GPU_COMPOSE_STATS")) {
        static uint32_t pairs[96];
        static unsigned np;
        if (p2_compose_pair_new(pairs, &np, 48u, (uint32_t)cb, (uint32_t)im.base_field))
            fprintf(stderr, "[pair] #%lu: cb 0x%08x <- T# 0x%08x dfmt %u %ux%u (pair %u)\n",
                    draw_no, (unsigned)(uint32_t)cb, (unsigned)(uint32_t)im.base_field, im.dfmt,
                    im.width, im.height, np);
    }
    /* `P2_GPU_UI_TRACE_AFTER=<draw>` starts the trace at that draw: the loading phase alone fills the
     * line caps, so without it the title-screen frames are never printed. */
    if (getenv("P2_GPU_UI_TRACE")) {
        static unsigned long ui_from;
        static int ui_from_read;
        if (!ui_from_read) {
            const char *e = getenv("P2_GPU_UI_TRACE_AFTER");
            ui_from = e ? strtoul(e, NULL, 10) : 0ul;
            ui_from_read = 1;
        }
        if (draw_no < ui_from)
            goto ui_trace_done;
        /* Ring of the last writes to the surfaces in the present chain, so the present copy can say
         * which draw last wrote the buffer it reads (measured (ne)). */
        static struct { unsigned long draw; uint32_t cb, src; int kind; } ring[32];
        static unsigned nring;
        const uint32_t cbw0 = (uint32_t)cb;
        if (cbw0 == 0x01f9bf80u || cbw0 == 0x01f88900u || cbw0 == 0x01fc7680u) {
            ring[nring % 32u].draw = draw_no;
            ring[nring % 32u].cb = cbw0;
            ring[nring % 32u].src = (uint32_t)im.base_field;
            ring[nring % 32u].kind = kind;
            nring++;
        }
        if (cbw0 == 0x01fc7680u && nring) {
            static unsigned told_present;
            if (told_present++ < 4u) {
                fprintf(stderr, "[ui] present chain before draw #%lu:\n", draw_no);
                for (unsigned i = (nring > 8u ? nring - 8u : 0u); i < nring; i++)
                    fprintf(stderr, "        #%lu cb 0x%08x <- T# 0x%08x kind %d\n",
                            ring[i % 32u].draw, ring[i % 32u].cb, ring[i % 32u].src,
                            ring[i % 32u].kind);
            }
        }
        const uint32_t cbw = (uint32_t)cb;
        static unsigned told_chain;
        if ((cbw == 0x01f9bf80u || cbw == 0x01f88900u || cbw == 0x01fc7680u) &&
            told_chain++ < 400u) {
            /* The vertex buffers this draw binds, so a batch that fetches from the same base as
             * its neighbours is visible as such instead of inferred from the picture. */
            xf_vsharp vpos, vuv;
            const int have_pos = xf_vsharp_at(g_xf_attr_tab, 0u, &vpos);
            const int have_uvs = xf_vsharp_at(g_xf_attr_tab, 1u, &vuv);
            fprintf(stderr,
                    "[ui] #%lu: cb 0x%08x <- T# 0x%08x kind %d covers %d uv %d dfmt %u %ux%u "
                    "uv (%.3f,%.3f)-(%.3f,%.3f) colour_mode %u quad (%.1f,%.1f)-(%.1f,%.1f) "
                    "verts %u prim %u tab 0x%llx pos 0x%llx/%u uvbase 0x%llx/%u\n",
                    draw_no, cbw, (unsigned)(uint32_t)im.base_field, kind, covers, have_uv, dfmt,
                    im.width, im.height, (double)qu0, (double)qv0, (double)qu1, (double)qv1,
                    (g_xf.ctx[0x202u] >> 4) & 7u, (double)qq.x0, (double)qq.y0, (double)qq.x1,
                    (double)qq.y1, nverts, g_xf.uc[0x242],
                    (unsigned long long)g_xf_attr_tab_addr,
                    (unsigned long long)(have_pos ? vpos.base : 0ull),
                    have_pos ? vpos.stride : 0u,
                    (unsigned long long)(have_uvs ? vuv.base : 0ull),
                    have_uvs ? vuv.stride : 0u);
            /* The pixel stage's whole user block, for the first draws of the wire: the texture
             * descriptor `compose_source()` reads is SH 0x0c..0x13, and whether the guest writes it
             * per draw is the question. A block that does not change between two draws that sample
             * different surfaces means the descriptor is not this draw's. */
            if (told_chain <= 40u) {
                fprintf(stderr, "[ui] #%lu: SH 0c..17 =", draw_no);
                for (unsigned r = 0x0cu; r < 0x18u; r++)
                    fprintf(stderr, " %08x", g_xf.sh[r]);
                fprintf(stderr, "\n");
            }
        }
    }
    if (getenv("P2_GPU_UI_TRACE") &&
        ((uint32_t)cb == 0x01f9bf80u || (uint32_t)cb == 0x01f88900u) && im.dfmt == 37u) {
        /* The placement question (nf): a sprite's own quad rectangle beside the UV rectangle it
         * samples. If the quad is the atlas rectangle, the transform is not placing the sprite; if it
         * is a screen rectangle, the placement is right and the sample is not. */
        static unsigned told_place;
        /* The font page (2048x2048) is traced past the first 40 draws: the page's glyphs are what the
         * presented frame carries, so the draw that paints them has to be visible even when it is late
         * in the flip (2026-12-12 (gz)). */
        static unsigned told_font;
        const int font_page = im.width == 2048u && im.height == 2048u;
        /* `P2_GPU_PLACE_AFTER=<draw>` (probe, 2026-12-12 (ih)): the atlas draws of the front-end
         * burst, with the same state the first 40 get. The cap above is spent on the loading phase,
         * so the burst's own draws - the repeated cells and the wedges - were never printed. */
        static unsigned long place_from = 0ul;
        static int place_from_read;
        if (!place_from_read) {
            place_from_read = 1;
            const char *e = getenv("P2_GPU_PLACE_AFTER");
            place_from = e ? strtoul(e, NULL, 0) : 0ul;
        }
        static unsigned told_atlas;
        int atlas_late = 0;
        if (place_from && draw_no >= place_from && im.width == 4096u && told_atlas < 24u) {
            told_atlas++;
            atlas_late = 1;
        }
        /* The burst draw's own window, record by record, as the paint fetches it: the sheared UV
         * quad and the drifting cell rects can only be graded against these records. */
        if (atlas_late) {
            /* `indxoff` is the guest's own `VGT_INDX_OFFSET` word and `head` says whether `first` came
             * from the head fallback instead of that word: without both, `first 0` cannot be told
             * apart between "the guest names record 0" and "the port threw the window away". */
            fprintf(stderr, "[place] draw #%lu: nverts %u first %u indxoff 0x%x head %d prim 0x%x\n",
                    draw_no, nverts, quad_draw_first(nverts), (unsigned)g_xf.ctx[0x102u],
                    quad_first_vertex() != 0u && quad_draw_first(nverts) == 0u, g_xf.uc[0x242u]);
            page_dump_window(draw_no, "atlaswin", quad_draw_first(nverts));
            /* Every slot's descriptor beside the raw bytes of the record the paint reads: which
             * slot really holds the colour, and which base the table names for it. */
            for (unsigned sl = 0; sl < 4u; sl++) {
                xf_vsharp vv;
                if (!xf_vsharp_at(g_xf_attr_tab, sl, &vv))
                    continue;
                const uint8_t *rec = xf_fetch_record(&vv, quad_draw_first(nverts));
                fprintf(stderr, "[vsharp] slot %u base 0x%llx stride %u dfmt %u nfmt %u sel %u %u %u %u rec:",
                        sl, (unsigned long long)vv.base, vv.stride, vv.dfmt, vv.nfmt, vv.sel[0],
                        vv.sel[1], vv.sel[2], vv.sel[3]);
                for (unsigned k = 0; rec && k < 32u; k++)
                    fprintf(stderr, " %02x", rec[k]);
                if (!rec)
                    fprintf(stderr, " (does not resolve)");
                fprintf(stderr, "\n");
            }
        }
        if (atlas_late || told_place++ < 40u || (font_page && told_font++ < 200u)) {
            /* The draw's **own** vertex colour, fetched from the record the draw names. Until
             * 2026-12-12 this line printed `qq.c[0]`, and `quad_prepare_from()` never fills that
             * field (`only quad_attributes_from()` does), so it printed a zeroed `0.000 0.000 0.000
             * 0.000` for every draw of every run and four passes read it as the guest's colour
             * (measured (ip)). The paint's own colour is what this must be compared against. */
            float vc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            const int vok = xf_fetch(g_xf_attr_tab, 2u, vfirst, vc);
            fprintf(stderr,
                    "[place] flip %lu draw #%lu: cb 0x%08x quad (%.1f,%.1f)-(%.1f,%.1f) "
                    "uv (%.4f,%.4f)-(%.4f,%.4f) tint %.3f %.3f %.3f %.3f (%s) src %ux%u\n",
                    p2_vo_flips(), draw_no, (unsigned)(uint32_t)cb, (double)qq.x0, (double)qq.y0, (double)qq.x1,
                    (double)qq.y1, (double)qu0, (double)qv0, (double)qu1, (double)qv1,
                    (double)vc[0], (double)vc[1], (double)vc[2], (double)vc[3],
                    vok ? "draw's record" : "UNRESOLVED", im.width, im.height);
        }
        /* A full-target draw of the font page is the one that puts the whole glyph sheet on the
         * presented surface: print its own window beside the head it fell back to, so the record the
         * draw really names is visible (2026-12-12 (gz)). */
        /* The whole-target draw of a `dfmt 37` source: the one draw of a front-end flip that stretches
         * an entire atlas page over the frame (2026-12-12 (ie)). Its own sampled window is printed
         * beside the slot the composition reads, which is the (ie) next measurement. */
        if (im.dfmt == 37u && covers) {
            static unsigned told_full;
            if (told_full++ < 2u)
                ps_window_trace("whole-target", draw_no);
        }
        if (font_page && (qq.x1 - qq.x0) > 1800.0f) {
            static unsigned told_page;
            if (font_page && told_page < 2u) {
                page_dump_window(draw_no, "band", quad_first_vertex());
                /* Which user-data window the bound pixel program samples, beside the fixed slot the
                 * composition reads (`compose_source()` reads SH 0x10, i.e. srsrc 1). A program that
                 * names another window is sampling a different descriptor than the one this port
                 * decodes into the draw's source image (2026-12-12 (ha)). */
                ps_window_trace("band", draw_no);
            }
            if (told_page++ < 4u) {
                const unsigned w = quad_first_vertex();
                fprintf(stderr,
                        "[page] draw #%lu: first %u window %u have_uv %d covers %d kind %d "
                        "nverts %u\n",
                        draw_no, quad_draw_first(nverts), w, have_uv, covers, kind, nverts);
                for (unsigned k = 0; k < 6u; k++) {
                    float p[4] = {0.0f, 0.0f, 0.0f, 0.0f}, t[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    const int hp = xf_fetch(g_xf_attr_tab, 0u, w + k, p);
                    const int hu = xf_fetch(g_xf_attr_tab, 1u, w + k, t);
                    fprintf(stderr,
                            "[page]   window rec %u: pos %s (%.1f,%.1f) uv %s (%.4f,%.4f)\n", k,
                            hp ? "ok" : "MISSING", (double)p[0], (double)p[1], hu ? "ok" : "MISSING",
                            (double)t[0], (double)t[1]);
                }
                for (unsigned k = 0; k < 6u; k++) {
                    float p[4] = {0.0f, 0.0f, 0.0f, 0.0f}, t[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    const int hp = xf_fetch(g_xf_attr_tab, 0u, k, p);
                    const int hu = xf_fetch(g_xf_attr_tab, 1u, k, t);
                    fprintf(stderr, "[page]   head rec %u: pos %s (%.1f,%.1f) uv %s (%.4f,%.4f)\n", k,
                            hp ? "ok" : "MISSING", (double)p[0], (double)p[1], hu ? "ok" : "MISSING",
                            (double)t[0], (double)t[1]);
                }
            }
        }
        /* The same fetch for a draw that samples one glyph cell, so the two windows are compared
         * byte for byte instead of by inference (2026-12-12 (ha)). */
        if (font_page && (qq.x1 - qq.x0) < 40.0f) {
            static unsigned told_cell;
            if (told_cell++ < 1u) {
                page_dump_window(draw_no, "cell", quad_first_vertex());
                ps_window_trace("cell", draw_no);
            }
        }
        /* The viewport lives in context 0x10f..0x112 (the registers `quad_exec()` reads); this line
         * used to read 0x210f..0x2112 and printed `x 0 0 y 0 0` for every burst draw (measured (ih)). */
        fprintf(stderr, "[place] draw #%lu: viewport x %g %g y %g %g\n", draw_no,
                (double)xf_ctx_float(0x10Fu), (double)xf_ctx_float(0x110u),
                (double)xf_ctx_float(0x111u), (double)xf_ctx_float(0x112u));
        /* Ground truth for the placement question: every attribute the draw binds, fetched exactly as
         * the draw fetches it (so the format and the selects are applied), the colour write masks, the
         * target's own info word, the texture descriptor, and whether the draw reads the surface it
         * writes. Any of these can be what turns a sprite into the whole page. */
        {
            const unsigned tl = g_xf.ctx[0x00Cu], br = g_xf.ctx[0x00Du];
            fprintf(stderr,
                    "[place] draw #%lu: CB TARGET_MASK 0x%08x SHADER_MASK 0x%08x COLOR_CONTROL 0x%08x "
                    "COLOR0_BASE 0x%08x INFO 0x%08x BLEND0 0x%08x, screen scissor 0x%08x 0x%08x, "
                    "same-surface %d\n",
                    draw_no, g_xf.ctx[0x08Eu], g_xf.ctx[0x08Fu], g_xf.ctx[0x202u],
                    g_xf.ctx[0x318u], g_xf.ctx[0x31Cu], g_xf.ctx[0x1E0u], tl, br,
                    p2_same_surface((uint32_t)im.base_field, (uint32_t)cb));
            fprintf(stderr,
                    "[place] draw #%lu: texture base 0x%08x %ux%u dfmt %u tile %u addr 0x%llx\n",
                    draw_no, (unsigned)(uint32_t)im.base_field, im.width, im.height, im.dfmt,
                    im.tile, (unsigned long long)im.addr);
        }
        /* Every attribute slot, with the values the draw itself would fetch. */
        if (told_place <= 2u) {
            for (unsigned a = 0; a < 4u; a++) {
                xf_vsharp av;
                if (!xf_vsharp_at(g_xf_attr_tab, a, &av)) {
                    fprintf(stderr, "[place] draw #%lu: attr %u empty\n", draw_no, a);
                    continue;
                }
                fprintf(stderr,
                        "[place] draw #%lu: attr %u base 0x%llx stride %u dfmt %u nrec %u sel %u %u %u %u:",
                        draw_no, a, (unsigned long long)av.base, av.stride, av.dfmt, av.nrec,
                        av.sel[0], av.sel[1], av.sel[2], av.sel[3]);
                for (unsigned v = 0; v < 4u; v++) {
                    float f[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    if (!xf_fetch(g_xf_attr_tab, a, v, f)) {
                        fprintf(stderr, " (no fetch)");
                        continue;
                    }
                    fprintf(stderr, " (%.4f,%.4f,%.4f,%.4f)", (double)f[0], (double)f[1],
                            (double)f[2], (double)f[3]);
                }
                fprintf(stderr, "\n");
            }
        }
        /* The vertex data is a unit quad, so a sprite's rectangle has to come from the draw's own
         * constants. Print the first 32 floats at the V# base the matrix is read from, so the rect
         * is found in the guest's numbers rather than assumed. */
        if (told_place <= 4u) {
            /* Both staging buffers the tally names, read at this draw: if the sprite quads live in
             * the one this draw does not use, the table selection is the fault. */
            static const uint64_t tables[2] = {0x1fb9f8000ull, 0x1fa3f0000ull};
            for (unsigned ti = 0; ti < 2u; ti++) {
                const uint8_t *b = xf_resolve(tables[ti], 64u);
                if (!b)
                    continue;
                fprintf(stderr, "[place] draw #%lu: table 0x%llx first 16 floats:", draw_no,
                        (unsigned long long)tables[ti]);
                for (unsigned k = 0; k < 16u; k++) {
                    float f;
                    memcpy(&f, b + (size_t)k * 4u, 4u);
                    fprintf(stderr, " %g", (double)f);
                }
                fprintf(stderr, "\n");
            }
            fprintf(stderr, "[place] draw #%lu: attr table in use 0x%llx, V# base 0x%llx\n",
                    draw_no, (unsigned long long)(uintptr_t)g_xf_attr_tab,
                    (unsigned long long)xf_read_sharp(&g_xf.sh[0x54]).base);
            /* The position descriptor this draw binds, and the bytes it points at: whether the
             * guest's own vertex buffer changes per draw is the question the placement turns on. */
            {
                xf_vsharp vs;
                if (xf_vsharp_at(g_xf_attr_tab, 0u, &vs)) {
                    const uint8_t *vb = vs.base ? xf_resolve(vs.base, 128u) : NULL;
                    fprintf(stderr,
                            "[place] draw #%lu: position V# base 0x%llx stride %u dfmt %u sel %u %u "
                            "%u %u; first 8 floats:",
                            draw_no, (unsigned long long)vs.base, vs.stride, vs.dfmt, vs.sel[0],
                            vs.sel[1], vs.sel[2], vs.sel[3]);
                    for (unsigned k = 0; k < 8u && vb; k++) {
                        float f;
                        memcpy(&f, vb + (size_t)k * 4u, 4u);
                        fprintf(stderr, " %g", (double)f);
                    }
                    fprintf(stderr, "\n");
                }
            }
            /* The pixel program's own user data: a sprite rectangle that the shader adds to the
             * unit-quad UV would be here, as a scale and an offset. */
            {
                const uint8_t *code = xform_program(0x08u, NULL);
                if (code) {
                    uint32_t sg[P2_PS_SGPRS];
                    xf_ps_scalars(code, 0x100u, sg);
                    fprintf(stderr, "[place] draw #%lu: pixel user data:", draw_no);
                    for (unsigned k = 0; k < 16u; k++) {
                        float f;
                        memcpy(&f, &sg[k], 4u);
                        fprintf(stderr, " %08x(%g)", sg[k], (double)f);
                    }
                    fprintf(stderr, "\n");
                }
            }
            /* All four vertices of the draw, and the buffer the pixel program's user data names at
             * s8: a sprite rectangle the shader adds to the unit-quad UV would be in one of them. */
            {
                xf_vsharp vs;
                if (xf_vsharp_at(g_xf_attr_tab, 0u, &vs) && vs.base) {
                    const uint8_t *vb = xf_resolve(vs.base, (uint64_t)vs.stride * 4u + 32u);
                    fprintf(stderr, "[place] draw #%lu: %u vertex/vertices, primitive 0x%x, first 8 positions:",
                            draw_no, nverts, g_xf.uc[0x242]);
                    for (unsigned v = 0; v < 8u && vb; v++) {
                        float f[4];
                        memcpy(f, vb + (size_t)v * vs.stride, 16u);
                        fprintf(stderr, " (%g,%g,%g,%g)", (double)f[0], (double)f[1], (double)f[2],
                                (double)f[3]);
                    }
                    fprintf(stderr, "\n");
                    /* A batched UI draw carries many quads in one buffer; this port reads the first
                     * four vertices only. The UVs of the first eight vertices show whether the
                     * sprites follow the first quad in the same buffer. */
                    if (nverts > 4u) {
                        fprintf(stderr, "[place] draw #%lu: first 8 UVs:", draw_no);
                        for (unsigned v = 0; v < 8u && vb; v++) {
                            float u[2];
                            memcpy(u, vb + (size_t)v * vs.stride + 16u, 8u);
                            fprintf(stderr, " (%g,%g)", (double)u[0], (double)u[1]);
                        }
                        fprintf(stderr, "\n");
                    }
                }
                /* SPI_SHADER_USER_DATA_VS_0 is SH 0x4c. The dumped vertex program loads a 4x4
                 * matrix from the buffer descriptor in user data 4..7 (SH 0x50) and multiplies the
                 * position by it, while this port reads the descriptor at SH 0x54. Print both, and
                 * the matrix each one points at. */
                fprintf(stderr, "[place] draw #%lu: VS user data", draw_no);
                for (unsigned k = 0; k < 16u; k++)
                    fprintf(stderr, " %08x", g_xf.sh[0x4Cu + k]);
                fprintf(stderr, "\n");
                for (unsigned r = 0; r < 2u; r++) {
                    unsigned reg = r ? 0x54u : 0x50u;
                    xf_sharp d = xf_read_sharp(&g_xf.sh[reg]);
                    if (!d.base)
                        continue;
                    const uint8_t *mb = xf_resolve(d.base, 64u);
                    fprintf(stderr, "[place] draw #%lu: SH 0x%02x matrix base 0x%llx records %u:",
                            draw_no, reg, (unsigned long long)d.base, d.num_records);
                    for (unsigned k = 0; k < 16u && mb; k++) {
                        float f;
                        memcpy(&f, mb + (size_t)k * 4u, 4u);
                        fprintf(stderr, " %g", (double)f);
                    }
                    fprintf(stderr, "\n");
                }
                /* The pixel program's multiply reads its fade from a constant window; the same
                 * words are tried in both address forms, because a buffer that reads as zeros
                 * through the raw form is exactly what makes the tint fall back to 1 1 1 1
                 * (measured (ih)). */
                for (unsigned form = 0; form < 2u; form++) {
                    const uint32_t wd = 0x01ffe000u;
                    const uint64_t a = form ? p2_compose_target_addr(wd, xf_map_tag(), 0)
                                           : p2_compose_target_addr(wd, xf_map_tag(), 1);
                    const uint8_t *cb = (const uint8_t *)(uintptr_t)xf_resolve(a, 64u);
                    if (!cb)
                        cb = xf_resolve_gcn(form ? (uint32_t)a : wd, 64u);
                    fprintf(stderr, "[place] draw #%lu: buffer 0x%08x (%s form) first 16 floats:",
                            draw_no, wd, form ? "256-byte-unit" : "as given");
                    for (unsigned k = 0; cb && k < 16u; k++) {
                        float f;
                        memcpy(&f, cb + (size_t)k * 4u, 4u);
                        fprintf(stderr, " %g", (double)f);
                    }
                    if (!cb)
                        fprintf(stderr, " (does not resolve)");
                    fprintf(stderr, "\n");
                }
            }
        }
    }
ui_trace_done:;
    if (getenv("P2_GPU_UI_TRACE") && (uint32_t)cb == 0x01f9bf80u) {
        static unsigned told_comp;
        if (told_comp++ < 20u) {
            const uint8_t *sp = im.base_field ? xf_resolve_gcn((uint32_t)im.base_field, 16u) : NULL;
            fprintf(stderr,
                    "[ui] composite draw #%lu: cb 0x01f9bf80, kind %d, source T# 0x%08x (%s), "
                    "covers %d, uv %d, dfmt %u\n",
                    draw_no, kind, (unsigned)(uint32_t)im.base_field, sp ? "resolves" : "no bytes",
                    covers, have_uv, dfmt);
        }
    }
    if (presented >= 0 && getenv("P2_GPU_SURFACE_DUMP")) {
        /* The composite surface as the present copy reads it, in guest bytes, so a stride or layout
         * question is answered from the picture instead of from the arithmetic. `P2_GPU_SURFACE_DUMP=1`
         * writes out/surface-<word>.rgbx once. */
        static unsigned dumped;
        if (dumped < 2u && im.base_field && p2_vo_flips() >= 900u) {
            const uint64_t need = (uint64_t)im.width * (uint64_t)im.height * 4u;
            const uint8_t *surf = xf_resolve_gcn((uint32_t)im.base_field, need);
            if (surf) {
                mkdir("work", 0777);
                char path[128];
                snprintf(path, sizeof(path), "work/surface-%08x.rgbx", (unsigned)(uint32_t)im.base_field);
                FILE *fp = fopen(path, "wb");
                if (fp) {
                    fwrite(surf, 1, (size_t)need, fp);
                    fclose(fp);
                }
                fprintf(stderr, "[surfacedump] draw #%lu: T# 0x%08x %ux%u -> %s (%llu byte(s))\n",
                        draw_no, (unsigned)(uint32_t)im.base_field, im.width, im.height, path,
                        (unsigned long long)need);
                dumped++;
            }
        }
    }
    if (getenv("P2_GPU_UI_TRACE") && presented >= 0) {
        /* A draw whose target is a registered flip buffer: what does its source hold at this moment?
         * The flip reads 0 non-black, so either this copy runs before the composite is filled or it
         * reads another surface (measured (nd)). */
        static unsigned told_pres;
        if (told_pres++ < 8u) {
            const uint8_t *sp = im.base_field ? xf_resolve_gcn((uint32_t)im.base_field, 16u) : NULL;
            unsigned long nz = 0;
            if (sp) {
                const unsigned stride = im.width ? im.width * 4u : 4u;
                for (unsigned y = 0; y < im.height; y += 16u) {
                    const uint8_t *row = sp + (size_t)y * stride;
                    for (unsigned x = 0; x < im.width; x++)
                        if (row[(size_t)x * 4u] | row[(size_t)x * 4u + 1u] | row[(size_t)x * 4u + 2u])
                            nz++;
                }
            }
            fprintf(stderr,
                    "[ui] present draw #%lu: cb 0x%08x (buffer %d), kind %d, source T# 0x%08x "
                    "-> %s, %lu non-black on every 16th row\n",
                    draw_no, (unsigned)cb, presented, kind, (unsigned)(uint32_t)im.base_field,
                    sp ? "resolves" : "no bytes", nz);
        }
    }
    compose_end_record(draw_no, (uint32_t)cb, (uint32_t)im.base_field, im.width, im.height, im.dfmt,
                       qu0, qv0, qu1, qv1, have_uv, covers, kind, presented);
    if (getenv("P2_GPU_UI_TRACE") &&
        ((uint32_t)im.base_field == 0x1e61380u || (uint32_t)im.base_field == 0x1e71380u)) {
        static unsigned told;
        if (told++ < 10u)
            fprintf(stderr,
                    "[ui] draw #%lu: T# 0x%08x -> kind %d, cb 0x%08x, covers %d, uv %d, "
                    "quad (%.1f,%.1f)-(%.1f,%.1f), src %ux%u dfmt %u\n",
                    draw_no, (unsigned)(uint32_t)im.base_field, kind, (unsigned)cb, covers, have_uv,
                    qu0, qv0, qu1, qv1, im.width, im.height, im.dfmt);
    }
    if (compose_cost_on())
        g_ct_pre_ms += xform_now_ms() - ct_pre0;
    if (kind != 1 || dfmt != 10u) {
        /* The textured quad is the ordinary path for every draw of this frame that is not a true
         * full-surface copy. The sampling blit stays as the fallback for a draw whose geometry does
         * not resolve, so no draw is silently dropped where the old code could execute it. */
        const double ct_q0 = compose_cost_on() ? xform_now_ms() : 0.0;
        /* A second identical full-surface blit in the same flip writes the same bytes as the first
         * only when that write is idempotent, and idempotence is a property of the blend, not of the
         * blend *bit*:
         *  - no blend: the source replaces the destination, so a repeat is the same bytes whatever
         *    the source holds;
         *  - `SrcAlpha`/`OneMinusSrcAlpha` over a **fully opaque** source: alpha is 1 everywhere, so
         *    `src*1 + dst*0` is the source bytes again and a repeat is exact.
         * A partly transparent source is not covered by either case: its second write composites over
         * its own first result, which is not the first result. (hc) read the enable at bit 0, saw "no
         * blend", and this exemption silently covered a blended copy; (hd) licenses it on the
         * opacity, which is the property that actually holds. Without the skip the chain of 24 blits
         * per flip runs 24 times (`[dedupe]` 4,500 -> 0 in (hc), measured 2026-12-11 (gb) as 46.9/s ->
         * 15.5/s). */
        int src_opaque = 0;
        if (xf_blend_enable() && im.dfmt == 10u && im.width && im.height) {
            const uint64_t need = (uint64_t)im.width * (uint64_t)im.height * 4u;
            const uint8_t *ss = xf_resolve_gcn((uint32_t)im.base_field, need);
            src_opaque = present_source_opaque(ss, (size_t)im.width * (size_t)im.height);
        }
        const int blit_off = p2_write_is_idempotent(xf_blend_enable(), src_opaque);
        /* Any source format: the rule matches on the target, the source surface, the UV rect and the
         * tint, and a repeat of those four writes the same bytes whatever dfmt the sampler read.
         * Limiting it to dfmt 10 left the page draws (T# 0x01e71380, dfmt 37) running 24 times per
         * flip, which is the cost the exemption pays (measured 2026-12-11 (gk)). */
        const int repeat = kind == 2 && covers && blit_off && dst &&
                           compose_blit_repeats(dst, &im, have_uv, qu0, qv0, qu1, qv1, qq.c[0]);
        if (repeat) {
            /* The repeat rule already wrote this draw's bytes into this target in this flip, so the
             * draw is answered - not refused. It used to fall through to the fill, blit and copy
             * attempts below and end in the refusal block, which printed `route refused` and
             * `g_quad_why` untouched (`quad declined (not called)`) for a draw the port had in fact
             * handled. Measured 2026-12-12 (gt): all 24 composite draws of flip 450
             * (`[tail] #17272 ... 0x1f88900 -> 0x1f9bf80 dfmt 10, kind 2 covers 1, uv 0..1`) carried
             * `route refused` with the source bytes `ff000000`, and passes (gg), (gi), (gj) and (gq)
             * each read that label as a measurement of the copy guard. The same shape as the row
             * path's `P2_GPU_COPY_DEDUPE` skip, which already returns 1. */
            g_exec_class = "repeat copy";
            compose_tail_note(draw_no, (uint32_t)cb, (uint32_t)im.base_field, im.width, im.height,
                              im.dfmt, kind, covers, qu0, qv0, qu1, qv1, have_uv, CT_TAIL_REPEAT,
                              qq.c[0], dst, pitch, w, h);
            return 1;
        }
        /* `quad_exec()` answers 1 when it wrote the target and 2 when it handed the flip its source
         * instead (the exact-copy alias). Only 1 wrote bytes here. */
        g_exec_class = "kind2 quad";
        const int quad_rc = kind == 2 ? quad_exec(draw_no, dst, w, h, pitch, &im, nverts) : 0;
        const int aliased = quad_rc == 2;
        const int did_quad = quad_rc != 0;
        if (quad_rc == 1)
            compose_blit_remember(dst, &im, have_uv, qu0, qv0, qu1, qv1, qq.c[0]);
        if (compose_cost_on())
            g_ct_quad_ms += xform_now_ms() - ct_q0;
        if (did_quad) {
            compose_tail_note(draw_no, (uint32_t)cb, (uint32_t)im.base_field, im.width, im.height,
                              im.dfmt, kind, covers, qu0, qv0, qu1, qv1, have_uv, CT_TAIL_QUAD,
                              qq.c[0], dst, pitch, w, h);
            /* A draw that aliased wrote nothing: the buffer still holds no bytes of its own, so the
             * alias must survive for the flip to read the source surface, and the target must not be
             * recorded as written - `p2_target_was_written()` feeds the identity-copy empty-source
             * guard, so a false record there lets an empty surface be copied (measured (gu)). */
            if (!aliased) {
                surface_note((uint32_t)g_xf.ctx[0x318], 0u);
                if (presented >= 0 && presented < 8)
                    g_present_alias[presented] = NULL; /* the buffer now holds its own bytes */
                if (presented >= 0)
                    p2_flip_write_note(draw_no, 2, dst, w, h, pitch);
            }
            return 1;
        }
        /* No UV attribute: this is a solid fill of the draw's own vertex colour, which is what
         * the surface at the bottom of the chain is filled with. Executed here so the default path
         * builds that surface instead of leaving it zero (measured (mr): every surface the frame
         * samples decoded to 0 non-black texels because nothing executed the fills). */
        g_exec_class = "fill";
        if (kind == 0 && quad_exec(draw_no, dst, w, h, pitch, NULL, nverts)) {
            compose_tail_note(draw_no, (uint32_t)cb, (uint32_t)im.base_field, im.width, im.height,
                              im.dfmt, kind, covers, qu0, qv0, qu1, qv1, have_uv, CT_TAIL_FILL,
                              qq.c[0], dst, pitch, w, h);
            p2_target_note(dst);
            surface_note((uint32_t)g_xf.ctx[0x318], 0u);
            if (presented >= 0 && presented < 8)
                g_present_alias[presented] = NULL; /* the buffer now holds its own bytes */
            if (presented >= 0)
                p2_flip_write_note(draw_no, 0, dst, w, h, pitch);
            return 1;
        }
        const double ct_b0 = compose_cost_on() ? xform_now_ms() : 0.0;
        g_exec_class = "blit";
        const int did_blit = compose_blit(draw_no, dst, w, h, pitch, &im, nverts);
        if (compose_cost_on())
            g_ct_blit_ms += xform_now_ms() - ct_b0;
        if (did_blit) {
            compose_tail_note(draw_no, (uint32_t)cb, (uint32_t)im.base_field, im.width, im.height,
                              im.dfmt, kind, covers, qu0, qv0, qu1, qv1, have_uv, CT_TAIL_BLIT,
                              qq.c[0], dst, pitch, w, h);
            surface_note((uint32_t)g_xf.ctx[0x318], 0u);
            if (presented >= 0 && presented < 8)
                g_present_alias[presented] = NULL; /* the buffer now holds its own bytes */
            if (presented >= 0)
                p2_flip_write_note(draw_no, 3, dst, w, h, pitch);
            return 1;
        }
        compose_tail_note(draw_no, (uint32_t)cb, (uint32_t)im.base_field, im.width, im.height,
                          im.dfmt, kind, covers, qu0, qv0, qu1, qv1, have_uv, CT_TAIL_REFUSED,
                          qq.c[0], NULL, 0, 0, 0);
        /* A refused draw wrote nothing into its target, so a flip buffer it names must stop reading
         * an alias (measured (gu)). */
        if (presented >= 0 && presented < 8)
            g_present_alias[presented] = NULL;
        g_compose_refused++;
        {
            /* One line per route shape names the exact predicate that stopped the draw: the quad's
             * own reason for kind 2, and for kind 0 the fill attempt beside it. */
            static unsigned told[8];
            const unsigned idx = (kind == 2u ? 0u : kind == 0u ? 1u : 2u) * 2u + (have_uv ? 1u : 0u);
            if (idx < 8u && told[idx]++ < 3u)
                fprintf(stderr,
                        "[refuse] #%lu cb 0x%08x T# 0x%08x %ux%u dfmt %u kind %u covers %d uv %d "
                        "nv %u prim %u blend %d presented %d: quad declined (%s), fill %s, blit %s, "
                        "row copy %s\n",
                        draw_no, (unsigned)cb, (unsigned)(uint32_t)im.base_field, im.width, im.height,
                        im.dfmt, kind, covers, have_uv, nverts, g_xf.uc[0x242u],
                        xf_blend_enable(), presented, g_quad_why,
                        kind == 0u ? "declined" : "not applicable", "declined",
                        /* The identity-copy guard is not on this route: a kind 2 draw is refused by
                         * the quad and blit executors, so its reason must not be printed as the copy
                         * guard's `source holds no pixels` (that label was read as a measurement of
                         * the guard by (gg), (gi) and (gj)). */
                        kind == 2u ? "not attempted on this route" : "declined");
            if (idx < 8u && told[idx] <= 3u) {
                /* The bytes at the same two surfaces the decision is made on: the source the draw
                 * samples and the target it writes, read here rather than assumed (2026-12-11 (gh)). */
                const uint8_t *sb = xf_resolve_gcn((uint32_t)im.base_field, 16u);
                uint32_t s3[3] = {0u, 0u, 0u};
                if (sb) {
                    const size_t stride = (size_t)im.width * 4u;
                    for (unsigned k = 0; k < 3u; k++) {
                        const size_t y = (size_t)(im.height / 4u) * (k + 1u) % (im.height ? im.height : 1u);
                        memcpy(&s3[k], sb + y * stride + (size_t)(im.width / 2u) * 4u, 4u);
                    }
                }
                uint32_t t3[3] = {0u, 0u, 0u};
                if (dst) {
                    for (unsigned k = 0; k < 3u; k++) {
                        const size_t y = (size_t)(h / 4u) * (k + 1u) % (h ? h : 1u);
                        memcpy(&t3[k], dst + y * pitch + (size_t)(w / 2u) * 4u, 4u);
                    }
                }
                fprintf(stderr,
                        "[refuse] #%lu source %p %08x %08x %08x, target %p %08x %08x %08x\n", draw_no,
                        (const void *)sb, s3[0], s3[1], s3[2], (void *)dst, t3[0], t3[1], t3[2]);
            }
        }
        return 0;
    }
    /* A surface that holds nothing is not copied: an 8.3 MB memcpy per present-source draw cost
     * the presenting path 12 of its 55 flips/s for pixels that were all zero (measured: budget 0
     * -> 55.4 flips/s, budget 40 ms/s -> 43.4, same run). The probe reads one dword every 16 KiB,
     * which is 500 cache-line touches instead of two million. */
    {
        static unsigned long empty_refusals;
        unsigned nz = 0;
        for (unsigned y = 0; y < h && !nz; y += 64u)
            for (unsigned x = 0; x < sw && !nz; x += 64u) {
                const uint8_t *p = src + ((size_t)y * sw + x) * 4u;
                nz = p[0] | p[1] | p[2] | p[3];
            }
        /* A surface this stage filled with the guest's own black is written, just not non-zero: the
         * guest clears to (0,0,0) and its own clears left every such surface un-copiable, so the
         * chain stopped right above the fill (measured (mu): 49,371 draws bind 0x01f88900 as their
         * target while the copy into it was refused as "holds no pixels yet"). */
        if (!nz && p2_target_was_written(src))
            nz = 1u;
        /* A draw whose target is a registered flip buffer is the presented frame itself, so it always
         * executes, even when the source is still empty: refusing it leaves the previous frame (or
         * the clear) on screen, and the guest's own command then has no effect at all. Measured (bn):
         * 96 of buffer 0's 237 present draws were refused here. */
        if (!nz && presented < 0) {
            if (empty_refusals++ == 0ul)
                fprintf(stderr,
                        "[compose] the surface 0x%llx named by draw #%lu holds no pixels yet; "
                        "not copied\n",
                        (unsigned long long)saddr, draw_no);
            g_compose_skipped++;
            return 0;
        }
    }
    /* `P2_GPU_PRESENT_TRACE=1`: for every copy into a registered flip buffer, what the source holds
     * at that instant. A presented buffer that reads black is then either a source that was already
     * black (the guest has nothing to show yet) or a copy this port refused/skipped, and this line
     * says which without inferring it from the flip. */
    if (presented >= 0 && getenv("P2_GPU_PRESENT_TRACE")) {
        static unsigned told;
        if (told++ < 60u) {
            unsigned long nb = 0;
            for (unsigned yy = 0; yy < h; yy += 64u) {
                const uint8_t *row = src + (size_t)yy * (size_t)sw * 4u;
                for (unsigned xx = 0; xx < w; xx += 4u)
                    if (row[(size_t)xx * 4u] | row[(size_t)xx * 4u + 1u] |
                        row[(size_t)xx * 4u + 2u])
                        nb++;
            }
            fprintf(stderr,
                    "[present] draw #%lu: source 0x%llx -> buffer %d, %lu non-black on the 1-in-64 "
                    "rows, 1-in-4 columns checked\n",
                    draw_no, (unsigned long long)saddr, presented, nb);
        }
    }
    if (surface_copy_is_noop((uint32_t)im.base_field, (uint32_t)cb)) {
        g_copy_noops++;
        g_copy_noop_bytes += (unsigned long long)w * (unsigned long long)h * 4ull;
        return 1;
    }
    /* (jj) A surface copy outside the draw path writes its own target, so the group settles first. */
    blend_group_flush();
    const double t0 = xform_now_ms();
    compose_copy_note("identity", (uint32_t)im.base_field, (uint32_t)cb, (size_t)w * (size_t)h * 4u,
                      draw_no, 0, 255, 1, 0, 0, (int)w, (int)h);
    if (pitch == w * 4u && sw == w) {
        /* The same surface in one copy: the rows are contiguous on both sides. */
        p2_copy_bytes(dst, src, (size_t)w * (size_t)h * 4u);
    } else {
        for (unsigned y = 0; y < h; y++)
            p2_copy_bytes(dst + (size_t)y * (size_t)pitch, src + (size_t)y * (size_t)sw * 4u,
                          (size_t)w * 4u);
    }
    const double ms_i = xform_now_ms() - t0;
    surface_note((uint32_t)cb, (uint32_t)im.base_field);
    compose_copy_slow("identity", (size_t)w * (size_t)h * 4u, ms_i, draw_no);
    g_compose_ms_in_sec += ms_i;
    if (compose_cost_on())
        g_ct_copy_ms += ms_i;
    g_compose_calls++;
    g_compose_pixels += (unsigned long)w * (unsigned long)h;
    compose_tail_note(draw_no, (uint32_t)cb, (uint32_t)im.base_field, im.width, im.height, im.dfmt,
                      kind, covers, qu0, qv0, qu1, qv1, have_uv, CT_TAIL_COPY, qq.c[0], dst, pitch, w,
                      h);
    if (presented >= 0) {
        static int told_present;
        if (!told_present) {
            told_present = 1;
            unsigned non_black = 0;
            const uint8_t *row = src;
            for (unsigned y = 0; y < h; y += 64u, row += (size_t)64u * (size_t)sw * 4u)
                for (unsigned x = 0; x < w; x++)
                    if (row[(size_t)x * 4u] | row[(size_t)x * 4u + 1u] | row[(size_t)x * 4u + 2u])
                        non_black++;
            fprintf(stderr,
                    "[compose] draw #%lu: copied the guest's 0x%llx %ux%u surface into registered "
                    "buffer %d (pitch %u); the source holds %u non-black sample(s) on the 1-in-64 "
                    "rows checked\n",
                    draw_no, (unsigned long long)saddr, w, h, presented, pitch, non_black);
        }
        if (++g_present_writes >= 1) {
            g_present_composed = 1;
            g_present_seq++;
            g_present_buffer = presented;
        }
    }
    if (presented >= 0)
        p2_flip_write_note(draw_no, 1, dst, w, h, pitch);
    /* Every composed copy teaches the next one: the surface this draw wrote is what a later draw
     * samples, so its own source joins the set too and the chain is walked one link per copy. */
    xf_present_learn(saddr);
    return 1;
}

static void xf_shade_draw(unsigned long draw_no, unsigned vstride, uint32_t vcount,
                          const uint8_t *vbase, const float clip[][4],
                          uint32_t indices, uint32_t instances, const uint8_t *tab)
{
    unsigned long unbacked_pixels = 0;
    int trace_reported = 0;
    uint64_t ps_addr = 0;
    const uint8_t *ps_code = xform_program(0x08u, &ps_addr);
    if (!ps_code) {
        fprintf(stderr, "[shade] draw #%lu: the pixel program at SH 0x08 does not resolve\n",
                draw_no);
        return;
    }
    struct xf_psinfo ps;
    xf_ps_decode(ps_code, 0x400u, &ps);
    /* The composition further down approximates the bound program (one sample times an
     * interpolated tint, packed to f16 toward zero). When the guest's own instruction list is
     * executed per pixel (P2_GPU_RASTER), that execution is the authority for a target that is a
     * registered flip buffer: the approximation must not overwrite the guest's own exported
     * words with its own smaller arithmetic. Nothing is written by this path then, and the
     * choice is stated rather than silent. */
    {
        const char *raster = getenv("P2_GPU_RASTER");
        int scanout = xform_scanout_of((uint64_t)g_xf.ctx[0x318]);
        if (raster && raster[0] && raster[0] != '0' && scanout >= 0) {
            static unsigned long skipped;
            if (skipped++ < 4u)
                fprintf(stderr,
                        "[shade] draw #%lu: registered buffer %d is written by the program's own "
                        "per-pixel execution; this draw's approximated composition does not "
                        "overwrite it\n",
                        draw_no, scanout);
            return;
        }
    }

    /* The program the guest binds at a draw that names the scanout surface, dumped with its
     * own words: this is the only pixel program between the composed frame and the flip, so
     * its instructions decide whether the picture reaches the registered buffer. */
    if (xform_scanout_of((uint64_t)g_xf.ctx[0x318]) >= 0) {
        /* One line per distinct program bound at a draw that names a registered buffer: whether it
         * samples, which register the sample lands in, and which registers it exports. A blit is
         * the case where an exported register is one the sample wrote. */
        static uint64_t seen_ps[16];
        static unsigned seen_n;
        unsigned k = 0;
        while (k < seen_n && seen_ps[k] != ps_addr)
            k++;
        if (k == seen_n && seen_n < 16u) {
            seen_ps[seen_n++] = ps_addr;
            fprintf(stderr,
                    "[scanout] draw #%lu ps 0x%llx: sample %d vdata v%u..v%u, export v%u v%u v%u "
                    "v%u (compr %u), muls %u, paks %u\n",
                    draw_no, (unsigned long long)ps_addr, ps.sample, ps.vdata, ps.vdata + 3u,
                    ps.exp_src[0], ps.exp_src[1], ps.exp_src[2], ps.exp_src[3], ps.exp_compr,
                    ps.muls, ps.paks);
        }
        static int scanout_dumps;
        if (scanout_dumps < 4) {
            char text[768];
            const uint32_t *pw = (const uint32_t *)(const void *)ps_code;
            int n = snprintf(text, sizeof(text),
                             "draw=%lu\nps_addr=0x%llx\nvs_addr=0x%llx\n"
                             "ps_words=%08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x "
                             "%08x %08x %08x %08x %08x\nmuls=%u\n",
                             draw_no, (unsigned long long)ps_addr, 0ull,
                             pw[0], pw[1], pw[2], pw[3], pw[4], pw[5], pw[6], pw[7], pw[8],
                             pw[9], pw[10], pw[11], pw[12], pw[13], pw[14], pw[15], ps.muls);
            if (n > 0)
                xf_write("scanout.txt", text, (size_t)n < sizeof(text) ? (size_t)n : sizeof(text));
            xf_write("ps_scanout.bin", ps_code, 256u);
            /* The vertex program of the same draw: its EXP targets are what name the pixel
             * program's parameters, so what PS parameter 0 means is read from here and not from a
             * slot number this file assumes. SPI_SHADER_PGM_LO_VS is SH 0x48. */
            {
                uint64_t vs_addr = 0;
                const uint8_t *vs_code = xform_program(0x48u, &vs_addr);
                if (vs_code) {
                    const uint32_t *vw = (const uint32_t *)(const void *)vs_code;
                    xf_write("vs_scanout.bin", vs_code, 512u);
                    fprintf(stderr,
                            "[scanout] draw #%lu vs 0x%llx: %08x %08x %08x %08x %08x %08x %08x "
                            "%08x\n",
                            draw_no, (unsigned long long)vs_addr, vw[0], vw[1], vw[2], vw[3], vw[4],
                            vw[5], vw[6], vw[7]);
                } else {
                    fprintf(stderr, "[scanout] draw #%lu: VS program at SH 0x48 does not resolve\n",
                            draw_no);
                }
                /* The bound vertex program is a trampoline (S_SWAPPC_B64 s[0:1], s[0:1]): its body
                 * is the 64-bit address in VS user data word 0 (SH 0x4c/0x4d), and the body is what
                 * exports the parameters the pixel program interpolates. */
                uint64_t body = ((uint64_t)g_xf.sh[0x4du] << 32) | g_xf.sh[0x4cu];
                const uint8_t *bcode = NULL;
                for (uint64_t want = 0x200u; body && want >= 0x40u; want >>= 1) {
                    bcode = xf_resolve(body, want);
                    if (bcode)
                        break;
                }
                if (bcode) {
                    const uint32_t *bw = (const uint32_t *)(const void *)bcode;
                    /* Written behind a synthetic two-word header so the offline decoder, which
                     * expects a program's magic and length words, starts at the body's first
                     * instruction rather than skipping it. */
                    {
                        uint8_t buf[0x100];
                        const uint32_t hdr[2] = {0xBEEB03FFu, 0x00000020u};
                        memcpy(buf, hdr, 8u);
                        memcpy(buf + 8u, bcode, 0xF8u);
                        xf_write("vs_body.bin", buf, sizeof(buf));
                    }
                    fprintf(stderr,
                            "[scanout] draw #%lu vs body 0x%llx: %08x %08x %08x %08x %08x %08x %08x "
                            "%08x %08x %08x %08x %08x\n",
                            draw_no, (unsigned long long)body, bw[0], bw[1], bw[2], bw[3], bw[4],
                            bw[5], bw[6], bw[7], bw[8], bw[9], bw[10], bw[11]);
                } else {
                    fprintf(stderr, "[scanout] draw #%lu: VS body at 0x%llx does not resolve\n",
                            draw_no, (unsigned long long)body);
                }
            }
            scanout_dumps++;
        }
    }
    if (!ps.sample) {
        /* A stage program is a trampoline whose body pointer the driver leaves in that
         * stage's first user-data pair (the vertex stage's is s0:s1 = SH 0x4c:0x4d, and
         * the pixel stage's the same pair at SH 0x0c:0x0d). When the bound program carries
         * no sample of its own, the body it swaps to is decoded instead. */
        uint64_t body = ((uint64_t)g_xf.sh[0x0du] << 32) | g_xf.sh[0x0cu];
        const uint8_t *bcode = body ? xf_resolve(body, 0x400u) : NULL;
        if (bcode && bcode != ps_code) {
            struct xf_psinfo bps;
            xf_ps_decode(bcode, 0x400u, &bps);
            if (bps.sample) {
                ps = bps;
                ps_code = bcode;
                fprintf(stderr,
                        "[shade] draw #%lu: the bound pixel program 0x%llx has no sample; its "
                        "body at 0x%llx does\n",
                        draw_no, (unsigned long long)ps_addr, (unsigned long long)body);
            }
        }
    }
    if (drawstate_enabled()) {
        /* Prefer the draw that names the presented surface: that is the one the screen shows,
         * and it is the program and vertex data the next step needs. Until one appears, the
         * first shaded draw is dumped instead, labelled `to_screen 0`. */
        static int dumped;
        int to_screen_now = xform_scanout_of((uint64_t)g_xf.ctx[0x318]) >= 0;
        if (!dumped || (to_screen_now && !psdump_to_screen())) {
            if (to_screen_now)
                psdump_mark_to_screen();
            dumped = 1;
            uint64_t vsaddr = 0;
            const uint8_t *vscode = xform_program(0x48u, &vsaddr);
            xf_write("ps_present.bin", ps_code, 512u);
            if (vscode)
                xf_write("vs_present.bin", vscode, 512u);
            /* Evidence for the fetch stage: the descriptor table and the record bytes it
             * describes, so an attribute can be checked against the guest's own vertex data. */
            if (tab)
                xf_write("present_desc.bin", tab, 256u);
            if (vbase && vstride) {
                static uint8_t recs[4u * 256u];
                size_t got = 0;
                for (unsigned vi = 0; vi < 4u && vi < vcount && got + vstride <= sizeof(recs);
                     vi++) {
                    memcpy(recs + got, vbase + (size_t)vi * vstride, vstride);
                    got += vstride;
                }
                if (got)
                    xf_write("present_verts.bin", recs, got);
            }
            char text[2048];
            int n = snprintf(text, sizeof(text),
                             "draw %lu\nps_addr 0x%llx\nvs_addr 0x%llx\nuv_attr %u %u\n"
                             "uv_chan %u %u\nmuls %u\ninterp %u\n",
                             draw_no, (unsigned long long)ps_addr, (unsigned long long)vsaddr,
                             ps.uv_attr[0], ps.uv_attr[1], ps.uv_chan[0], ps.uv_chan[1], ps.muls,
                             ps.interp_attr[0]);
            n += snprintf(text + n, sizeof(text) - (size_t)n,
                          "vbase %p stride %u count %u indices %u instances %u to_screen %d\n",
                          (const void *)vbase, vstride, vcount, indices, instances,
                          to_screen_now);
            n += snprintf(text + n, sizeof(text) - (size_t)n, "userdata:");
            for (unsigned k = 0; k < 32u; k++)
                n += snprintf(text + n, sizeof(text) - (size_t)n, " %02x=%08x", 0x0cu + k,
                              g_xf.sh[0x0cu + k]);
            for (unsigned k = 0; k < 4u; k++) {
                uint64_t ptr = ((uint64_t)g_xf.sh[0x0du + k * 2u] << 32) |
                               g_xf.sh[0x0cu + k * 2u];
                const uint8_t *c = ptr ? xf_resolve(ptr, 128u) : NULL;
                char name[32];
                snprintf(name, sizeof(name), "ptr%u.bin", k);
                if (c)
                    xf_write(name, c, 128u);
            }
            n += snprintf(text + n, sizeof(text) - (size_t)n, "\nflip buffers:");
            for (int b = 0; b < 8; b++) {
                uint64_t reg = 0;
                if (p2_vo_buffer_address(b, &reg) != 0)
                    break;
                n += snprintf(text + n, sizeof(text) - (size_t)n, " [%d] 0x%llx", b,
                              (unsigned long long)reg);
            }
            if (n > (int)sizeof(text) - 32)
                n = (int)sizeof(text) - 32;
            n += snprintf(text + n, sizeof(text) - (size_t)n, "\n");
            /* The user-data pointer pairs, dumped as memory: the trampoline's body pointer
             * is one of them, and a shader body starts with the BEEB03FF header magic. */
            for (unsigned k = 0; k < 4u; k++) {
                uint64_t ptr = ((uint64_t)g_xf.sh[0x0du + k * 2u] << 32) |
                               g_xf.sh[0x0cu + k * 2u];
                const uint8_t *c = ptr ? xf_resolve(ptr, 64u) : NULL;
                n += snprintf(text + n, sizeof(text) - (size_t)n, "ptr%u 0x%llx %s:", k,
                              (unsigned long long)ptr, c ? "resolves" : "unresolved");
                if (c)
                    for (unsigned d = 0; d < 24u; d++) {
                        uint32_t w;
                        memcpy(&w, c + d * 4u, 4u);
                        n += snprintf(text + n, sizeof(text) - (size_t)n, " %08x", w);
                    }
                n += snprintf(text + n, sizeof(text) - (size_t)n, "\n");
            }
            (void)n;
            xf_write("present.txt", text, strlen(text));
        }
    }
    if (!ps.sample) {
        /* Evidence for the next step: the bytes of the program the runtime binds here, so the
         * claim "no IMAGE_SAMPLE" can be checked against the instruction words themselves. */
        static int dumped_nosample;
        if (!dumped_nosample) {
            dumped_nosample = 1;
            xf_write("ps_nosample.bin", ps_code, 512u);
        }
        fprintf(stderr, "[shade] draw #%lu: the pixel program 0x%llx has no IMAGE_SAMPLE; "
                        "nothing to sample (its arithmetic writes %s), paks %u compr %u en %x target %u, "
                "words %08x %08x %08x %08x\n",
                draw_no, (unsigned long long)ps_addr, ps.exp_target == 0u ? "MRT0" : "no MRT",
                ps.paks, ps.exp_compr, ps.exp_en, ps.exp_target,
                *(const uint32_t *)(const void *)ps_code,
                *(const uint32_t *)(const void *)(ps_code + 4),
                *(const uint32_t *)(const void *)(ps_code + 8),
                *(const uint32_t *)(const void *)(ps_code + 12));
        {
            float col[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            char note[700];
            note[0] = 0;
            if (xf_ps_solid(&ps, col, note, sizeof(note)))
                fprintf(stderr, "[shade] draw #%lu: solid program: %s\n", draw_no, note);
            /* The value written is the program's own export, evaluated per pixel with the
             * interpolated parameters its V_INTERP chain names. The scalar-only path cannot see
             * those, so it is only the fallback when the per-pixel evaluation cannot run. */
            {
                uint32_t sg_px[128];
                char snote[256];
                snote[0] = 0;
                xf_ps_sgprs(&ps, sg_px, snote, sizeof(snote));
                if (!xf_ps_raster_params(draw_no, &ps, sg_px, vcount, clip, tab, 1))
                    xf_ps_fill_solid(draw_no, vcount, clip, col);
            }
        }
        return;
    }
    /* The presented program's pixel user data holds a 64-bit pointer in s2:s3 (SH 0x0e:0x0f) -
     * the shape the vertex stage uses for its trampoline body. If that pointer resolves to a
     * program, it is probed here: what the flip shows has to be whatever program the guest
     * actually leaves there, not the assumption that SH 0x0c:0x0d is the only body pointer. */
    {
        static unsigned probed;
        uint64_t pair2 = ((uint64_t)g_xf.sh[0x0fu] << 32) | g_xf.sh[0x0eu];
        uint64_t pair0 = ((uint64_t)g_xf.sh[0x0du] << 32) | g_xf.sh[0x0cu];
        if (probed < 3u && (pair0 | pair2)) {
            probed++;
            for (unsigned which = 0; which < 2u; which++) {
                uint64_t ptr = which ? pair2 : pair0;
                const uint8_t *code2 = ptr ? xf_resolve(ptr, 0x200u) : NULL;
                fprintf(stderr, "[shade] draw #%lu: body pointer %s 0x%llx: %s\n", draw_no,
                        which ? "s2:s3" : "s0:s1", (unsigned long long)ptr,
                        code2 ? "resolves" : "does not resolve");
                if (!code2)
                    continue;
                const uint32_t *cw = (const uint32_t *)(const void *)code2;
                struct xf_psinfo bp;
                xf_ps_decode(code2, 0x400u, &bp);
                fprintf(stderr,
                        "[shade] draw #%lu:   %08x %08x %08x %08x %08x %08x %08x %08x -> sample %d, "
                        "paks %u, muls %u, exp target %u compr %u en %x\n",
                        draw_no, cw[0], cw[1], cw[2], cw[3], cw[4], cw[5], cw[6], cw[7], bp.sample,
                        bp.paks, bp.muls, bp.exp_target, bp.exp_compr, bp.exp_en);
            }
        }
    }
    /* The resource descriptor's window: PS user data begins at SH 0x0c, and srsrc and
     * ssamp are encoded in four-register units, so the descriptor of SGPR sN starts at
     * SH 0x0c + N. Both numbers come from the instruction, not from this file. */
    unsigned tsharp = 0x0cu + ps.srsrc * 4u;
    unsigned ssharp = 0x0cu + ps.ssamp * 4u;
    uint32_t d[4];
    memcpy(d, &g_xf.sh[tsharp], sizeof(d));
    struct xf_image im = xf_image_decode(d);
    uint64_t base = d[0];
    unsigned dfmt = im.dfmt;
    unsigned width = im.width;
    unsigned height = im.height;
    unsigned tile = im.tile;
    unsigned mtype = im.mtype;
    /* The rate check the sampled surface's writer bracket starts from: the first sampling draw
     * that binds the watched word arms the range write watch, before anything can be uploaded. */
    xf_watch_arm((uint32_t)base, draw_no);
    if (!im.tile_legal)
        fprintf(stderr,
                "[shade] draw #%lu: T# {%08x %08x %08x %08x}: tiling_index %u names no tiling in "
                "the reference's layout; the raw field is reported and not clamped\n",
                draw_no, d[0], d[1], d[2], d[3], im.tile);
    uint32_t s[4];
    memcpy(s, &g_xf.sh[ssharp], sizeof(s));
    fprintf(stderr,
            "[shade] draw #%lu: IMAGE_SAMPLE vaddr=v%u vdata=v%u dmask=%x reads T# at SH 0x%02x "
            "(srsrc %u -> s%u) and S# at SH 0x%02x (ssamp %u -> s%u)\n",
            draw_no, ps.vaddr, ps.vdata, ps.dmask, tsharp, ps.srsrc, ps.srsrc * 4u, ssharp,
            ps.ssamp, ps.ssamp * 4u);
    fprintf(stderr,
            "[shade] draw #%lu: T# = {%08x %08x %08x %08x}: BASE_256B 0x%llx -> 0x%llx, %ux%u, "
            "data_format %u num_format %u m_type %u tiling_index %u depth %u pitch %u; S# = "
            "{%08x %08x %08x %08x}\n",
            draw_no, d[0], d[1], d[2], d[3], (unsigned long long)im.base_field,
            (unsigned long long)im.addr, width, height, dfmt, im.nfmt, mtype, tile, im.depth,
            im.pitch, s[0], s[1], s[2], s[3]);
    /* The whole-run scan: every distinct sampling pixel program, the user data the guest's
     * own SET_SH_REG packets left in its window, and the surface it names. This is where the
     * frame's colour has to come from, so it is recorded once per program rather than once
     * per dump. */
    {
        static uint64_t seen[32];
        static unsigned nseen;
        unsigned k = 0;
        while (k < nseen && seen[k] != ps_addr)
            k++;
        if (k == nseen && nseen < 32u) {
            seen[nseen++] = ps_addr;
            fprintf(stderr,
                    "[scan] #%u draw #%lu ps 0x%llx: ud s0..s7 = %08x %08x %08x %08x %08x %08x "
                    "%08x %08x | T# 0x%08x %08x %08x %08x | CB 0x%08x\n",
                    nseen, draw_no, (unsigned long long)ps_addr, g_xf.sh[0x0c], g_xf.sh[0x0d],
                    g_xf.sh[0x0e], g_xf.sh[0x0f], g_xf.sh[0x10], g_xf.sh[0x11], g_xf.sh[0x12],
                    g_xf.sh[0x13], d[0], d[1], d[2], d[3], g_xf.ctx[0x318]);
        }
    }
    /* The program's own scalar file: its user data and the loads it performs on it. The
     * content program computes the descriptors of its second and third sample this way, so
     * sampling them needs these loads executed, not guessed. */
    uint32_t sg_ps[128];
    char sg_note[512];
    int prog_on = 0;
    if (ps.nmimg >= 1u && ps.nalu >= 1u) {
        xf_ps_sgprs(&ps, sg_ps, sg_note, sizeof(sg_note));
        prog_on = 1;
        static uint64_t prog_seen[8];
        static unsigned prog_n;
        unsigned kk = 0;
        while (kk < prog_n && prog_seen[kk] != ps_addr)
            kk++;
        if (kk == prog_n && prog_n < 8u) {
            prog_seen[prog_n++] = ps_addr;
            fprintf(stderr,
                    "[shade] draw #%lu: program 0x%llx executes %u sample(s) and %u arithmetic "
                    "instruction(s); user data s0..s7 %08x %08x %08x %08x %08x %08x %08x %08x%s\n",
                    draw_no, (unsigned long long)ps_addr, ps.nmimg, ps.nalu, sg_ps[0], sg_ps[1],
                    sg_ps[2], sg_ps[3], sg_ps[4], sg_ps[5], sg_ps[6], sg_ps[7],
                    sg_note[0] ? "; some scalar loads did not resolve" : "");
            {   /* The program's own words, so every field below can be checked against them. */
                uint32_t m0, len0;
                memcpy(&m0, ps_code, 4u);
                memcpy(&len0, ps_code + 4u, 4u);
                fprintf(stderr, "[shade] draw #%lu:   program words magic %08x length %u\n",
                        draw_no, m0, len0);
                fprintf(stderr,
                        "[shade] draw #%lu:   export target %u en %u compr %u src v%u v%u v%u v%u\n",
                        draw_no, ps.exp_target, ps.exp_en, ps.exp_compr, ps.exp_src[0],
                        ps.exp_src[1], ps.exp_src[2], ps.exp_src[3]);
                for (unsigned w = 0; w < 30u; w++) {
                    uint32_t v;
                    memcpy(&v, ps_code + w * 4u, 4u);
                    fprintf(stderr, "[shade] draw #%lu:     +%02x %08x\n", draw_no, w * 4u, v);
                }
            }
            /* The program's own arithmetic, as this decoder reads it: op, destination, and both
             * source operands with the register file the GCN encoding names. */
            for (unsigned ai = 0; ai < ps.nalu; ai++) {
                unsigned k0 = xf_src_kind(ps.alu[ai].src0);
                fprintf(stderr,
                        "[shade] draw #%lu:   alu %u: raw %08x op %u v%u <- %s %u and v%u\n",
                        draw_no, ai, ps.alu[ai].raw, ps.alu[ai].op, ps.alu[ai].vdst,
                        k0 == XF_OP_VGPR ? "v" : (k0 == XF_OP_SGPR ? "s" : "inline"),
                        k0 == XF_OP_SGPR ? ps.alu[ai].src0 - 256u : ps.alu[ai].src0,
                        ps.alu[ai].vsrc1);
                {
                    unsigned c0 = ps.alu[ai].src0, c1 = ps.alu[ai].vsrc1;
                    float f0 = 0.0f;
                    if (xf_src_kind(c0) == XF_OP_SGPR) {
                        uint32_t b = sg_ps[(c0 - 256u) & 127u];
                        memcpy(&f0, &b, 4u);
                    }
                    fprintf(stderr,
                            "[shade] draw #%lu:     alu %u s-value %.9g  vsrc1 v%u code %u\n",
                            draw_no, ai, (double)f0, c1 & 255u, c1);
                }
            }
            for (unsigned mi = 0; mi < ps.nmimg; mi++) {
                const uint32_t *dd = &sg_ps[ps.mimg[mi].srsrc * 4u];
                fprintf(stderr,
                        "[shade] draw #%lu:   sample %u: vdata v%u dmask %x, T# at s%u = {%08x %08x "
                        "%08x %08x} -> base 0x%08x, %ux%u, data_format %u\n",
                        draw_no, mi + 1u, ps.mimg[mi].vdata, ps.mimg[mi].dmask,
                        ps.mimg[mi].srsrc * 4u, dd[0], dd[1], dd[2], dd[3], dd[0],
                        (dd[2] & 0x3FFFu) + 1u, ((dd[2] >> 14) & 0x3FFFu) + 1u,
                        (dd[1] >> 20) & 0x3Fu);
            }
        }
    }
    /* The draw only composes the registered surface if its program's own export carries the
     * sampled texel. The presented program's does not (its sample is overwritten before the
     * packs read it), so writing its export there would erase what the guest drew and replace it
     * with SGPR/attribute values - which is exactly the flat surface measured before this pass.
     * The rule is applied per program, from its own dataflow, and reported once. */
    if (xform_scanout_of((uint64_t)g_xf.ctx[0x318]) >= 0 && !xf_ps_export_uses_sample(&ps)) {
        static uint64_t told[4];
        static unsigned ntold;
        unsigned k2 = 0;
        while (k2 < ntold && told[k2] != ps_addr)
            k2++;
        if (k2 == ntold && ntold < 4u) {
            told[ntold++] = ps_addr;
            fprintf(stderr,
                    "[shade] draw #%lu: program 0x%llx writes the registered surface but its "
                    "export is built from user-data SGPRs and interpolated attributes, not from "
                    "its sample (%u sample(s), %u arithmetic ops): it is not composed over the "
                    "surface\n",
                    draw_no, (unsigned long long)ps_addr, ps.nmimg, ps.nalu);
        }
        return;
    }
    /* Which address the base names: the same descriptor word the guest puts in
     * CB_COLOR0_BASE is a 256-byte unit, so the shifted reading is tried first and the
     * unshifted one only when the shift does not resolve. The choice is reported. */
    uint8_t *surf = NULL;
    uint64_t saddr = 0;
    const char *unit = NULL;
    surf = (uint8_t *)(uintptr_t)xf_resolve_gcn((uint32_t)base,
                                               xf_texel_bytes(dfmt, width, height));
    if (!surf)
        surf = (uint8_t *)(uintptr_t)xf_resolve_gcn((uint32_t)base, 0x1000u);
    if (surf) {
        saddr = ((uint64_t)(uint32_t)base << 8) | xf_map_tag();
        unit = "the 256-byte-unit base with the mapping tag restored";
    }
    if (!surf) {
        fprintf(stderr, "[shade] draw #%lu: neither reading of the T# base resolves; no sample\n",
                draw_no);
        return;
    }
    fprintf(stderr,
            "[shade] draw #%lu: sampling 0x%llx (%s); %s a colour target this frame's draws "
            "named\n",
            draw_no, (unsigned long long)saddr, unit,
            xf_frame_target_has((uint32_t)base) ? "that word is" : "that word is not");
    /* P2_GPU_SAMPLER_DIFF: the surface the T# names is measured with the same walk the flip
     * measurement uses, and the sampler is then asked for the texel at fixed guest coordinates.
     * The two readings sit next to each other so a difference is a decode fact, not an opinion:
     * if the surface holds many colours and the sampler returns one, the pitch/tile/format read
     * is wrong; if it holds one colour, the surface is what the guest's commands produced. */
    {
        static int diff_on = -1;
        if (diff_on < 0) {
            const char *v = getenv("P2_GPU_SAMPLER_DIFF");
            diff_on = v && v[0] && v[0] != '0';
        }
        if (diff_on) {
            uint64_t words = xf_texel_bytes(dfmt, width, height) / 4u;
            enum { XF_DIFF_BUCKETS = 8192 };
            uint32_t *keys = (uint32_t *)calloc(XF_DIFF_BUCKETS, 4u);
            uint32_t *cnts = (uint32_t *)calloc(XF_DIFF_BUCKETS, 4u);
            unsigned distinct = 0;
            uint32_t bestv = 0;
            uint32_t bestn = 0;
            if (keys && cnts) {
                for (uint64_t i = 0; i < words; i++) {
                    uint32_t v;
                    memcpy(&v, surf + i * 4u, 4u);
                    unsigned h2 = (v * 2654435761u) & (XF_DIFF_BUCKETS - 1u), k = h2;
                    while (cnts[k] && keys[k] != v)
                        k = (k + 1u) & (XF_DIFF_BUCKETS - 1u);
                    if (!cnts[k]) {
                        keys[k] = v;
                        distinct++;
                    }
                    cnts[k]++;
                    if (cnts[k] > bestn) {
                        bestn = cnts[k];
                        bestv = v;
                    }
                }
                uint32_t w0 = 0;
                float f0[4] = {0, 0, 0, 0};
                int ok0 = xf_texel(dfmt, tile, surf, width, height, 0, 0, f0);
                if (dfmt == 10u)
                    memcpy(&w0, surf, 4u);
                fprintf(stderr,
                        "[diff] draw #%lu: T# {%08x %08x %08x %08x} base 0x%llx %ux%u data_format "
                        "%u num_format %u m_type %u tiling_index %u depth %u pitch %u (%s): "
                        "%llu word(s), %u distinct value(s), most common %08x on %u word(s); "
                        "word0 %08x -> %.6g %.6g %.6g %.6g%s\n",
                        draw_no, im.raw[0], im.raw[1], im.raw[2], im.raw[3],
                        (unsigned long long)saddr, width, height, dfmt, im.nfmt, mtype, tile,
                        im.depth, im.pitch,
                        im.tile_legal ? "legal tiling_index" : "tiling_index names no tiling",
                        (unsigned long long)words, distinct, bestv, bestn, w0, (double)f0[0],
                        (double)f0[1], (double)f0[2], (double)f0[3],
                        ok0 ? "" : " (decode refused this format)");
                free(keys);
                free(cnts);
            }
            static const unsigned uvx[5] = {10u, 480u, 960u, 1440u, 1910u};
            static const unsigned uvy[5] = {10u, 270u, 540u, 810u, 1070u};
            for (unsigned k = 0; k < 5u; k++) {
                unsigned x = uvx[k] < width ? uvx[k] : width - 1u;
                unsigned y = uvy[k] < height ? uvy[k] : height - 1u;
                float tex[4] = {0, 0, 0, 0};
                int ok = xf_texel(dfmt, tile, surf, width, height, (int)x, (int)y, tex);
                uint32_t raw = 0;
                if (dfmt == 10u)
                    memcpy(&raw, surf + ((size_t)y * width + (size_t)x) * 4u, 4u);
                fprintf(stderr,
                        "[diff] draw #%lu: texel (%u,%u) raw %08x -> (%g %g %g %g)%s\n", draw_no, x,
                        y, raw, (double)tex[0], (double)tex[1], (double)tex[2], (double)tex[3],
                        ok ? "" : " (decode refused this format)");
            /* Provenance of the memory just walked, and the positive control: the identical
             * xf_texel decode is run over the buffers registered with sceVideoOutSubmitFlip,
             * which are the runtime's own host allocations (p2_vo_buffer_address hands back the
             * host pointer, not a guest address). If those return real texels while the guest
             * allocation returns zeros, the decode is proven capable and the emptiness is a fact
             * about guest memory. Printed once per run so the two readings share one decode. */
            xf_watch_arm((uint32_t)base, draw_no);
            static int provenance_done;
            if (!provenance_done) {
                provenance_done = 1;
                uint64_t nbytes = xf_texel_bytes(dfmt, width, height);
                const uint8_t *guest = xf_resolve_gcn((uint32_t)base, nbytes);
                fprintf(stderr,
                        "[diff] provenance: T# word %08x -> guest allocation %s; walked pointer "
                        "0x%llx is %s\n",
                        (uint32_t)base, guest ? "resolves" : "does not resolve",
                        (unsigned long long)(uintptr_t)surf,
                        guest == surf ? "that guest allocation" : "not that guest allocation");
                for (int b = 0; b < 2; b++) {
                    uint64_t host = 0;
                    if (p2_vo_buffer_address(b, &host) != 0 || !host)
                        continue;
                    const uint8_t *hb = (const uint8_t *)(uintptr_t)host;
                    unsigned d2 = 0;
                    uint32_t k2[512];
                    unsigned nk = 0;
                    for (uint64_t i = 0; i < (uint64_t)width * height; i++) {
                        uint32_t v;
                        memcpy(&v, hb + i * 4u, 4u);
                        unsigned j = 0;
                        while (j < nk && k2[j] != v)
                            j++;
                        if (j == nk) {
                            if (nk < 512u)
                                k2[nk++] = v;
                            d2++;
                        }
                    }
                    fprintf(stderr,
                            "[diff] control: registered flip buffer %d at host 0x%llx (guest "
                            "resolver on the same pointer: %s): %u distinct word(s) over %ux%u\n",
                            b, (unsigned long long)host,
                            xf_resolve_gcn((uint32_t)(host >> 8), 16u) ? "resolves" : "no",
                            d2, width, height);
                    static const unsigned cx[5] = {10u, 480u, 960u, 1440u, 1910u};
                    static const unsigned cy[5] = {10u, 270u, 540u, 810u, 1070u};
                    for (unsigned k = 0; k < 5u; k++) {
                        unsigned x = cx[k] < width ? cx[k] : width - 1u;
                        unsigned y = cy[k] < height ? cy[k] : height - 1u;
                        float tex[4] = {0, 0, 0, 0};
                        uint32_t raw = 0;
                        memcpy(&raw, hb + ((size_t)y * width + (size_t)x) * 4u, 4u);
                        int ok = xf_texel(dfmt, tile, hb, width, height, (int)x, (int)y, tex);
                        fprintf(stderr,
                                "[diff] control: buffer %d texel (%u,%u) raw %08x -> (%g %g %g "
                                "%g)%s\n",
                                b, x, y, raw, (double)tex[0], (double)tex[1], (double)tex[2],
                                (double)tex[3], ok ? "" : " (decode refused this format)");
                    }
                }
            }
            }
        }
    }
    /* The per-vertex interpolants. The vertex program exports target 32 from v12..v15 and
     * target 33 from v8,v9,v4,v5; those registers are the fetched attribute blocks, so the
     * interpolated values are the attributes themselves. */
    /* The fetch stage: the sample's coordinates come from the attribute the pixel
     * program's V_INTERP names, which is PARAM p = attribute p-1, and the interpolated
     * colour PARAM0 is attribute 2 (the block the vertex program's EXP 32 exports). */
    /* SPI_PS_INPUT_CNTL_n is what maps a pixel-program interpolation parameter to the vertex
     * attribute it reads: bits[4:0] are OFFSET, the attribute slot the fetch stage binds for that
     * parameter. The parameter number in V_INTERP is NOT the slot, and treating it as one read the
     * position block as if it were UV - which is why the sampled coordinate was a fixed 0.5/1079.
     * The guest's own context registers are the mapping, and they are printed here so the mapping
     * can be checked against the values the program actually receives. */
    {
        static int printed;
        if (!printed) {
            printed = 1;
            for (unsigned pnum = 0; pnum < 6u; pnum++)
                fprintf(stderr, "[shade] draw #%lu: SPI_PS_INPUT_CNTL_%u = 0x%08x (offset %u, "
                                "default 0x%02x, flat %u)\n",
                        draw_no, pnum, g_xf.ctx[0x191u + pnum], g_xf.ctx[0x191u + pnum] & 0x1Fu,
                        (g_xf.ctx[0x191u + pnum] >> 8) & 0x7Fu,
                        (g_xf.ctx[0x191u + pnum] >> 5) & 0x1u);
        }
    }
    unsigned uva = xf_param_slot(ps.uv_attr[0]);
    unsigned uvb = xf_param_slot(ps.uv_attr[1]);
    unsigned uvc0 = ps.uv_chan[0] < 4u ? ps.uv_chan[0] : 0u;
    unsigned uvc1 = ps.uv_chan[1] < 4u ? ps.uv_chan[1] : 1u;
    /* The attribute the program's multiplies take their second operand from: their vsrc1
     * registers are the ones V_INTRP fills, and a parameter index p selects attribute slot p
     * (measured: the sample's coordinates name parameter 1 and resolve to the UV attribute in
     * slot 1). Recorded from the program, with slot 2 - the engine's vertex colour - kept only
     * as the fallback when a multiply names no interpolant. */
    /* Which pixel-program parameter the multiply consumes. The pixel program names it in its own
     * V_INTERP records (attr field); the value of that parameter is what the VERTEX program exports
     * at EXP target 12, not a vertex attribute slot, and the vertex program's own sources for it
     * are the VS user-data window (SH 0x50..0x53, the S_LOAD base pair) and SGPR 32 (SH 0x6c, the
     * S# its first S_BUFFER_LOAD names). Those are read here, from the guest's own registers. */
    unsigned tint_param[4] = {0u, 0u, 0u, 0u};
    unsigned cattr = 0u;
    int param_sources_bound = 0;
    {
        int found = 0;
        for (unsigned m = 0; m < 4u && m < ps.muls; m++) {
            for (unsigned k = 0; k < ps.interp_count; k++) {
                if (ps.interp_vgpr[k] == ps.mul_vgpr[m]) {
                    tint_param[m] = ps.interp_attr[k];
                    if (!found) {
                        cattr = xf_param_slot(ps.interp_attr[k]);
                        found = 1;
                    }
                    break;
                }
            }
        }
        /* The vertex program's own S_LOAD instructions name their pointer pair with sbase = 1,
         * i.e. SGPR 2:3 = SH 0x4e/0x4f (the descriptor table the vertex fetches read), and its
         * fetches read the attributes from there. There is no external colour constant: the
         * parameter is a function of the fetched attributes, computed by the vertex program. */
        uint32_t vs_pair_lo = g_xf.sh[0x4e], vs_pair_hi = g_xf.sh[0x4f], vs_sharp = g_xf.sh[0x6c];
        param_sources_bound = (vs_pair_lo | vs_pair_hi) != 0u;
        /* The value at that target is computed by the vertex program; xf_vs_param0 evaluates
         * the guest's own program bytes for it below, so the export is never an attribute
         * substitution. */
        /* The whole vertex-program window on the draws that matter, at a few spread points: if the
         * engine ever binds these constants it is visible here, and if it never does the window is
         * genuinely unbound for this pipeline. */
        static unsigned long checked;
        checked++;
        if (checked == 1ul || checked == 100ul || checked == 500ul) {
            fprintf(stderr, "[shade] draw #%lu: VS user data 0x4c..0x6f at sample %lu:", draw_no,
                    checked);
            for (unsigned r = 0x4cu; r <= 0x6fu; r++)
                fprintf(stderr, " %02x:%08x", r, g_xf.sh[r]);
            fprintf(stderr, "\n");
        }
        fprintf(stderr,
                "[shade] draw #%lu: the multiply reads pixel-program parameter %u (V_INTERP attr "
                "field), whose value is the vertex program's EXP target 12; its sources in the "
                "guest's state name SH 0x4e..0x4f = %08x %08x (SH 0x6c, the S# of its first S_BUFFER_LOAD, is %08x) -> %s\n",
                draw_no, tint_param[0], vs_pair_lo, vs_pair_hi, vs_sharp,
                param_sources_bound ? "bound" : "unbound (the guest supplies no value here)");
    }
    {
        xf_vsharp d0 = {0, 0, 0, 0, {0, 0, 0, 0}, 0}, d1 = {0, 0, 0, 0, {0, 0, 0, 0}, 0},
                   dc = {0, 0, 0, 0, {0, 0, 0, 0}, 0};
        float t0[4] = {0.0f, 0.0f, 0.0f, 0.0f}, t1[4] = {0.0f, 0.0f, 0.0f, 0.0f},
              tc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        if (!xf_vsharp_at(tab, uva, &d0) || !xf_vsharp_at(tab, cattr, &dc) ||
            !xf_fetch(tab, uva, 0, t0) || !xf_fetch(tab, uvb, 0, t1) ||
            !xf_fetch(tab, cattr, 0, tc)) {
            fprintf(stderr,
                    "[shade] draw #%lu: the fetch stage cannot read attributes %u/%u/%u from "
                    "the guest's table at 0x%llx (descriptors %d %d %d)\n",
                    draw_no, uva, uvb, cattr, (unsigned long long)g_xf_attr_tab_addr,
                    xf_vsharp_at(tab, uva, &d0), xf_vsharp_at(tab, uvb, &d1),
                    xf_vsharp_at(tab, cattr, &dc));
            return;
        }
        fprintf(stderr,
                "[shade] draw #%lu: fetch: attr%u base 0x%llx stride %u dfmt %u nfmt %u sel "
                "%u,%u,%u,%u -> (%.6g %.6g %.6g %.6g); attr%u dfmt %u nfmt %u -> (%.6g %.6g "
                "%.6g %.6g); attr%u (vertex colour) dfmt %u nfmt %u -> (%.6g %.6g %.6g %.6g)\n",
                draw_no, uva, (unsigned long long)(d0.base | xf_map_tag()), d0.stride, d0.dfmt,
                d0.nfmt, d0.sel[0], d0.sel[1], d0.sel[2], d0.sel[3], (double)t0[0],
                (double)t0[1], (double)t0[2], (double)t0[3], uvb, d1.dfmt, d1.nfmt,
                (double)t1[0], (double)t1[1], (double)t1[2], (double)t1[3], cattr, dc.dfmt,
                dc.nfmt, (double)tc[0], (double)tc[1], (double)tc[2], (double)tc[3]);
    }
    /* Every attribute the draw's table holds, as vertex 0 fetches it, next to the
     * program's own interpolant and multiply records: which slot carries the vertex
     * colour is decided by this data rather than by a slot number this file assumes. */
    if (xform_scanout_of((uint64_t)g_xf.ctx[0x318]) >= 0) {
        for (unsigned slot = 0; slot < 4u; slot++) {
            xf_vsharp ds = {0, 0, 0, 0, {0, 0, 0, 0}, 0};
            float fv[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            if (!xf_vsharp_at(tab, slot, &ds) || !xf_fetch(tab, slot, 0, fv)) {
                fprintf(stderr, "[shade] draw #%lu: attr%u: no descriptor\n", draw_no, slot);
                continue;
            }
            fprintf(stderr,
                    "[shade] draw #%lu: attr%u dfmt %u nfmt %u sel %u,%u,%u,%u stride %u -> "
                    "(%.6g %.6g %.6g %.6g)\n",
                    draw_no, slot, ds.dfmt, ds.nfmt, ds.sel[0], ds.sel[1], ds.sel[2], ds.sel[3],
                    ds.stride, (double)fv[0], (double)fv[1], (double)fv[2], (double)fv[3]);
        }
        fprintf(stderr, "[shade] draw #%lu: interps:", draw_no);
        for (unsigned k = 0; k < 4u; k++)
            fprintf(stderr, " v%u<-param%u.%u", ps.interp_vgpr[k], ps.interp_attr[k],
                    ps.interp_chan[k]);
        fprintf(stderr, "; muls:");
        for (unsigned k = 0; k < 4u && k < ps.muls; k++)
            fprintf(stderr, " v%u*s%u", ps.mul_vgpr[k], ps.mul_sgpr[k]);
        fprintf(stderr, "; uv param %u.%u / %u.%u\n", ps.uv_attr[0], ps.uv_chan[0],
                ps.uv_attr[1], ps.uv_chan[1]);
        /* The interpolation instructions as the guest encoded them, so the field layout can be
         * checked against the vendored decoder (gpu/gcn_decode.cpp decodeVINTRP: vdst bits[15:8],
         * vsrc0 bits[7:0], ssrc0 bits[22:16]) instead of assumed. */
        for (unsigned k = 0; k < ps.interp_count && k < 8u; k++)
            fprintf(stderr, "\n[shade] draw #%lu: interp raw %08x -> vdst %u, vsrc0 %u, ssrc0 %u "
                            "(this file read attr %u chan %u into v%u)\n",
                    draw_no, ps.interp_raw[k], (ps.interp_raw[k] >> 8) & 0xFFu,
                    ps.interp_raw[k] & 0xFFu, (ps.interp_raw[k] >> 16) & 0x7Fu,
                    ps.interp_attr[k], ps.interp_chan[k], ps.interp_vgpr[k]);
    }

    uint32_t w = 0, h = 0, pitch = 0;
    if (p2_vo_surface(&w, &h, &pitch) != 0 || !w || !h)
        return;
    /* The draw's target, by the same routing the raster stage uses. */
    uint8_t *dst = NULL;
    uint64_t dstaddr = 0;
    int presented = xform_scanout_of((uint64_t)g_xf.ctx[0x318]);
    if (presented >= 0) {
        uint64_t reg = 0;
        if (p2_vo_buffer_address(presented, &reg) == 0 && reg) {
            dst = (uint8_t *)(uintptr_t)reg;
            dstaddr = reg;
        }
    }
    if (!dst) {
        dst = (uint8_t *)(uintptr_t)xf_resolve_gcn(g_xf.ctx[0x318], (uint64_t)pitch * h);
        if (!dst)
            dst = (uint8_t *)(uintptr_t)xf_resolve_gcn(g_xf.ctx[0x318], 0x1000u);
        if (dst)
            dstaddr = ((uint64_t)g_xf.ctx[0x318] << 8) | xf_map_tag();
    }
    if (!dst) {
        fprintf(stderr, "[shade] draw #%lu: CB_COLOR0_BASE 0x%08x does not resolve\n", draw_no,
                g_xf.ctx[0x318]);
        return;
    }
    /* For a draw that names the scanout surface: every attribute the guest's table holds, its
     * descriptor and the value it yields for two vertices, plus the interpolant and multiply
     * records the pixel program declares. Which slot the program's PARAM0 is comes from this
     * data, not from a slot number this file assumes. */
    if (xform_scanout_of((uint64_t)g_xf.ctx[0x318]) >= 0) {
        static int shown;
        if (shown < 40) {
            shown++;
            for (unsigned slot = 0; slot < 4u; slot++) {
                xf_vsharp ds;
                float f0[4], f1[4];
                memset(&ds, 0, sizeof(ds));
                if (!xf_vsharp_at(tab, slot, &ds)) {
                    fprintf(stderr, "[shade] draw #%lu: slot%u: no descriptor\n", draw_no, slot);
                    continue;
                }
                memset(f0, 0, sizeof(f0));
                memset(f1, 0, sizeof(f1));
                int a = xf_fetch(tab, slot, 0, f0);
                fprintf(stderr,
                        "[shade] draw #%lu: slot%u base 0x%llx stride %u dfmt %u nfmt %u sel "
                        "%u,%u,%u,%u%s%s\n",
                        draw_no, slot, (unsigned long long)ds.base, ds.stride, ds.dfmt, ds.nfmt,
                        ds.sel[0], ds.sel[1], ds.sel[2], ds.sel[3],
                        a ? "" : " (v0 read failed)", "");
                /* Every vertex this draw fetches, with the address each value came from: the
                 * multiply's operand is decided from these bytes, not from a slot number. */
                for (unsigned v = 0; v < 4u; v++) {
                    float fv[4];
                    memset(fv, 0, sizeof(fv));
                    if (!xf_fetch(tab, slot, v, fv))
                        break;
                    fprintf(stderr,
                            "[shade] draw #%lu: slot%u vertex %u at 0x%llx: (%.6g %.6g %.6g %.6g)\n",
                            draw_no, slot, v,
                            (unsigned long long)(ds.base + (uint64_t)v * ds.stride), (double)fv[0],
                            (double)fv[1], (double)fv[2], (double)fv[3]);
                }
                /* The raw record, so the bytes the attribute is read from are on the record
                 * next to the value that came out of them. */
                {
                    const uint8_t *raw = xf_fetch_record(&ds, 0);
                    if (raw) {
                        uint32_t w[8];
                        memcpy(w, raw, sizeof(w));
                        fprintf(stderr,
                                "[shade] draw #%lu: slot%u v0 record bytes %08x %08x %08x %08x "
                                "%08x %08x %08x %08x\n",
                                draw_no, slot, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
                    }
                }
                (void)f1;
            }
            fprintf(stderr,
                    "[shade] draw #%lu: SPI_PS_INPUT_CNTL_0 = %08x (slot %u) CNTL_1 = %08x (slot %u)\n",
                    draw_no, g_xf.sh[0x191], g_xf.sh[0x191] & 0x1Fu, g_xf.sh[0x192],
                    g_xf.sh[0x192] & 0x1Fu);
            fprintf(stderr, "[shade] draw #%lu: V_INTRP records:", draw_no);
            for (unsigned k = 0; k < 8u; k++)
                fprintf(stderr, " v%u<-p%u.%u", ps.interp_vgpr[k], ps.interp_attr[k],
                        ps.interp_chan[k]);
            /* The vertex program's own scale constants: its first instructions are
             * S_LOAD_DWORDX4 from SGPR 32 (VS user data word 32 = SH 0x6c) at dword offsets
             * 0/4/8/12, so these are the words that turn the fetched positions into whatever the
             * parameter the pixel program interpolates actually is. Printed as float and as bits. */
            for (unsigned w = 0x6cu; w < 0x70u; w += 4u) {
                fprintf(stderr,
                        "[shade] draw #%lu: VS constant SH 0x%02x = %08x %08x %08x %08x | as float "
                        "%.9g %.9g %.9g %.9g\n",
                        draw_no, w, g_xf.sh[w], g_xf.sh[w + 1u], g_xf.sh[w + 2u], g_xf.sh[w + 3u],
                        (double)xf_ctx_float_of(g_xf.sh[w]), (double)xf_ctx_float_of(g_xf.sh[w + 1u]),
                        (double)xf_ctx_float_of(g_xf.sh[w + 2u]),
                        (double)xf_ctx_float_of(g_xf.sh[w + 3u]));
            }
            /* Every SH register the guest has set, once: the constant buffers the vertex and
             * pixel programs read are delivered through this window, and the descriptor the vertex
             * program names (SGPR 32) has to be somewhere in it. Dumping the whole shadow is how
             * that address is found rather than assumed. */
            static int dumped_sh;
            if (dumped_sh < 1) {
                dumped_sh = 1;
                fprintf(stderr, "[shade] draw #%lu: SH shadow, non-zero registers:", draw_no);
                for (unsigned r = 0; r < 0x100u; r++)
                    if (g_xf.sh[r])
                        fprintf(stderr, " %02x:%08x", r, g_xf.sh[r]);
                fprintf(stderr, "\n");
            }
            /* The vertex program's constant buffer, as its own user data names it: words 2 and 3
             * (SH 0x4e/0x4f) hold a guest pointer, and the values behind it are what turn the
             * fetched positions into the parameter the pixel program interpolates. Printed as
             * float and as bits, so the parameter is read rather than assumed. */
            {
                uint64_t cptr = ((uint64_t)g_xf.sh[0x4fu] << 32) | g_xf.sh[0x4eu];
                const uint8_t *cp = cptr ? xf_resolve(cptr, 0x40u) : NULL;
                if (cp) {
                    const uint32_t *cw = (const uint32_t *)(const void *)cp;
                    fprintf(stderr,
                            "[shade] draw #%lu: VS constants at 0x%llx: %08x %08x %08x %08x %08x "
                            "%08x %08x %08x | as float %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g\n",
                            draw_no, (unsigned long long)cptr, cw[0], cw[1], cw[2], cw[3], cw[4],
                            cw[5], cw[6], cw[7], (double)xf_ctx_float_of(cw[0]),
                            (double)xf_ctx_float_of(cw[1]), (double)xf_ctx_float_of(cw[2]),
                            (double)xf_ctx_float_of(cw[3]), (double)xf_ctx_float_of(cw[4]),
                            (double)xf_ctx_float_of(cw[5]), (double)xf_ctx_float_of(cw[6]),
                            (double)xf_ctx_float_of(cw[7]));
                } else {
                    fprintf(stderr, "[shade] draw #%lu: VS constant pointer 0x%llx does not resolve\n",
                            draw_no, (unsigned long long)cptr);
                }
            }
            fprintf(stderr, "\n[shade] draw #%lu: VOP2 mul dst/src:", draw_no);
            for (unsigned k = 0; k < 4u; k++)
                fprintf(stderr, " [v%u<=v%u*s%u]%s", ps.mul_vdst[k], ps.mul_vgpr[k],
                        ps.mul_sgpr[k], k + 1u < ps.muls ? "" : "");
            fprintf(stderr, "; pak ops %u; uv p%u.%u/p%u.%u\n", ps.paks, ps.uv_attr[0],
                    ps.uv_chan[0], ps.uv_attr[1], ps.uv_chan[1]);
        }
    }
    /* Viewport, as the guest wrote it (and as the raster stage reads it). */
    float xs = xf_ctx_float(0x10Fu), xo = xf_ctx_float(0x110u);
    float ys = xf_ctx_float(0x111u), yo = xf_ctx_float(0x112u);
    if (xs == 0.0f) xs = (float)w * 0.5f;
    if (ys == 0.0f) ys = -(float)h * 0.5f;
    if (xo == 0.0f) xo = (float)w * 0.5f;
    if (yo == 0.0f) yo = (float)h * 0.5f;
    float sx[P2_XF_MAX_VERTICES], sy[P2_XF_MAX_VERTICES], u0[P2_XF_MAX_VERTICES],
        v0[P2_XF_MAX_VERTICES], tint[P2_XF_MAX_VERTICES][4];
    for (uint32_t v = 0; v < vcount; v++) {
        sx[v] = clip[v][0] * xs + xo;
        sy[v] = clip[v][1] * ys + yo;
        float fa[4] = {0.0f, 0.0f, 0.0f, 0.0f}, fb[4] = {0.0f, 0.0f, 0.0f, 0.0f},
              fc[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        if (!xf_fetch(tab, uva, v, fa) || !xf_fetch(tab, uvb, v, fb) ||
            !xf_fetch(tab, cattr, v, fc)) {
            fprintf(stderr, "[shade] draw #%lu: vertex %u: the fetch stage cannot load "
                            "attribute %u/%u/%u\n", draw_no, v, uva, uvb, cattr);
            vcount = v;
            break;
        }
        u0[v] = uvc0 < 4u ? fa[uvc0] : 0.0f;
        v0[v] = uvc1 < 4u ? fb[uvc1] : 0.0f;
        /* PARAM0 is the fetched colour attribute, converted by the descriptor's own
         * number format (UNORM for the 8_8_8_8 this engine binds), not a byte offset
         * this file assumes. */
        {
            /* Parameter 0, as the draw's own vertex program computes it (EXP target 12). Every
             * shaded draw runs its own program through the evaluator: the content draws and the
             * present copies are the same mechanism, and the multiply's second operand is this
             * value for all of them, not the vertex-colour attribute. */
            float p0[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            char trace[900];
            trace[0] = 0;
            if (!xf_vs_param0(tab, v, p0, trace, sizeof(trace))) {
                unbacked_pixels++;
                if (trace_reported < 6) {
                    trace_reported++;
                    fprintf(stderr, "[shade] draw #%lu: vertex %u: parameter 0 not evaluable: %s\n",
                            draw_no, v, trace);
                }
                continue;
            }
            if (trace_reported < 6) {
                trace_reported++;
                fprintf(stderr, "[shade] draw #%lu: vertex %u parameter 0: %s\n", draw_no, v, trace);
            } else {
                fprintf(stderr, "[shade] draw #%lu: vertex %u parameter 0 = (%g %g %g %g)\n",
                        draw_no, v, (double)p0[0], (double)p0[1], (double)p0[2], (double)p0[3]);
            }
            for (unsigned c = 0; c < 4u; c++)
                tint[v][c] = p0[c];
        }
    }
    /* The parameters the program interpolates, fetched from the attribute slots the guest's own
     * SPI_PS_INPUT_CNTL maps them to - the same fetch the per-pixel export path performs. The
     * composition used to hand the program a null parameter table, so a program that multiplies
     * its sample by an interpolated parameter exported zero for every pixel whatever the surface
     * held (measured in (kc): draw #8's texel (0.501961 1 0 1) exported (0 0 0 0)). */
    float parm[8][4][4];
    memset(parm, 0, sizeof(parm));
    for (unsigned par = 0; par < 8u; par++) {
        unsigned slot = xf_param_slot(par);
        for (unsigned v = 0; v < 4u && v < vcount; v++)
            if (!xf_fetch(tab, slot, v, parm[par][v]))
                memset(parm[par][v], 0, sizeof(parm[par][v]));
    }
    /* The program's own scales: the four multiplies' SGPR sources, read from the window
     * the pixel stage's user data starts at. */
    /* The multiply's source field names SGPR s2/s3/s4/s5 (bit 8 set, index in the low
     * byte), and the guest's own state says that is not what this program reads. Its
     * pixel user block is descriptors only - s4..s7 the T#, s8..s11 the V#, s12..s15 the
     * S# - and s0..s3 are the zero the engine writes once per draw, so reading the field
     * as an SGPR would multiply by zero, or by a texture-descriptor word; the solid
     * program the same engine ships declares two user SGPRs in SPI_SHADER_PGM_RSRC2_PS
     * and so cannot address s2 or s4 at all. The instruction's other source (v6,v7,v8,v0)
     * is PARAM0 and the sample writes v2..v5, so the multiply is texel x PARAM0: the
     * composition is its texture modulated by the vertex colour. Both readings are
     * printed with their numbers, so the rejected one stays visible. */
    int mul_reads_texel = 1;
    float scale[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    uint32_t sg[P2_PS_SGPRS];
    xf_ps_scalars(ps_code, 0x100u, sg);
    int scales_known = 0;
    for (unsigned c = 0; c < 4u; c++) {
        if (ps.mul_sgpr[c] == ~0u || ps.mul_sgpr[c] >= P2_PS_SGPRS)
            continue;
        float f;
        memcpy(&f, &sg[ps.mul_sgpr[c]], 4u);
        scale[c] = f;
        scales_known++;
    }
    /* Measured (eq): reading the multiply's source field as an SGPR and executing the
     * program's own S_LOAD instructions for it yields the user-data descriptor words
     * (-2.4e-34, 4.6e-41, ...), not a scale, and composing with them turns the surface
     * black; the operand field is not an SGPR index in these programs. The sample stays
     * modulated by the fetched vertex colour PARAM0, which is what produced the measured
     * 2,069,760 non-black pixels. */
    (void)scales_known;
    (void)sg;
    fprintf(stderr,
            "[shade] draw #%lu: pixel arithmetic from the program: %u colour multiply(ies) "
            "read the sampled texel (the SGPR reading of the same field would multiply by "
            "%g %g %g %g, the user-data words s%u/%u/%u/%u, which the engine writes as "
            "descriptors and zeros); coordinates from attr%u.%u and attr%u.%u\n",
            draw_no, ps.muls, (double)scale[0], (double)scale[1], (double)scale[2],
            (double)scale[3], ps.mul_sgpr[0] == ~0u ? 0u : ps.mul_sgpr[0],
            ps.mul_sgpr[1] == ~0u ? 0u : ps.mul_sgpr[1],
            ps.mul_sgpr[2] == ~0u ? 0u : ps.mul_sgpr[2],
            ps.mul_sgpr[3] == ~0u ? 0u : ps.mul_sgpr[3], uva, uvc0, uvb, uvc1);
    /* The words the multiply's operand field names, read straight out of the shader's user
     * data (SH 0x00..0x0b is s0..s11 there): this is what the hardware would have in those
     * registers, without this runtime executing any load instruction for them. */
    /* PS user data register 0 is SPI_SHADER_USER_DATA_PS_0 at SH 0x0c, so SGPR sN is sh[0x0c+N].
     * (An earlier line here printed sh[0..5], which are SPI configuration registers, not the
     * shader's user data, and drew a wrong "everything is zero" conclusion from them.) */
    fprintf(stderr,
            "[shade] draw #%lu: user data s0..s7 = %08x %08x %08x %08x %08x %08x %08x %08x\n",
            draw_no, g_xf.sh[0x0c], g_xf.sh[0x0d], g_xf.sh[0x0e], g_xf.sh[0x0f], g_xf.sh[0x10],
            g_xf.sh[0x11], g_xf.sh[0x12], g_xf.sh[0x13]);
    /* The quad's own colour attribute, from the guest's vertex records: when every vertex
     * carries opaque black, the program's texel x PARAM0 export can only ever write black,
     * which no display path does for a frame. That is a contradiction inside the data this
     * runtime holds (the records are the blit quad's), so the present path is taken to be
     * what the program's other half says: the sampled texel is what is exported, and the
     * multiply operand is the quad's geometry attribute, not a tint. Both readings are
     * counted so the choice stays visible in the log. */
    int tint_black = 1;
    for (uint32_t v = 0; v < vcount; v++)
        if (tint[v][0] > 0.0f || tint[v][1] > 0.0f || tint[v][2] > 0.0f)
            tint_black = 0;
    (void)tint_black; /* reported, not used to choose an export */
    unsigned long present_copies = 0;
    int present_counted = 0;
    unsigned long covered = 0, sampled = 0, sampled_nonblack = 0, composed_nonblack = 0;
    unsigned long prog_pixels = 0, prog_nonblack = 0;
    unsigned long readback = 0;
    int minx = (int)w, miny = (int)h, maxx = -1, maxy = -1;
    int uv_pixels = 0; /* whether the coordinates are in pixels or normalised */
    for (uint32_t v = 0; v < vcount; v++)
        if (fabsf(u0[v]) > 1.5f || fabsf(v0[v]) > 1.5f)
            uv_pixels = 1;
    for (uint32_t t = 0; t + 2u < vcount; t++) {
        uint32_t i0 = t, i1 = t + 1, i2 = t + 2;
        float ax = sx[i0], ay = sy[i0], bx = sx[i1], by = sy[i1], cx2 = sx[i2], cy2 = sy[i2];
        float area = (bx - ax) * (cy2 - ay) - (by - ay) * (cx2 - ax);
        if (area == 0.0f)
            continue;
        int x0 = (int)floorf(fminf(ax, fminf(bx, cx2)));
        int x1 = (int)ceilf(fmaxf(ax, fmaxf(bx, cx2)));
        int y0 = (int)floorf(fminf(ay, fminf(by, cy2)));
        int y1 = (int)ceilf(fmaxf(ay, fmaxf(by, cy2)));
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > (int)w) x1 = (int)w;
        if (y1 > (int)h) y1 = (int)h;
        for (int y = y0; y < y1; y++) {
            for (int x = x0; x < x1; x++) {
                float px = (float)x + 0.5f, py = (float)y + 0.5f;
                float e0 = ((cx2 - bx) * (py - by) - (cy2 - by) * (px - bx)) / area;
                float e1 = ((ax - cx2) * (py - cy2) - (ay - cy2) * (px - cx2)) / area;
                float e2 = ((bx - ax) * (py - ay) - (by - ay) * (px - ax)) / area;
                if ((e0 < 0.0f || e1 < 0.0f || e2 < 0.0f) &&
                    (e0 > 0.0f || e1 > 0.0f || e2 > 0.0f))
                    continue;
                covered++;
                /* Barycentrics in the order the edge functions use: e0 belongs to i0. */
                float b0 = e0, b1 = e1, b2 = e2;
                float u = b0 * u0[i0] + b1 * u0[i1] + b2 * u0[i2];
                float vv = b0 * v0[i0] + b1 * v0[i1] + b2 * v0[i2];
                float tu = uv_pixels ? u : u * (float)width;
                float tv = uv_pixels ? vv : vv * (float)height;
                int ix = (int)floorf(tu), iy = (int)floorf(tv);
                if (ix < 0) ix = 0;
                if (iy < 0) iy = 0;
                if (ix > (int)width - 1) ix = (int)width - 1;
                if (iy > (int)height - 1) iy = (int)height - 1;
                float tex[4];
                if (!xf_texel(dfmt, tile, surf, width, height, ix, iy, tex))
                    continue;
                uint32_t w0tex = 0;
                if (dfmt == 10u)
                    memcpy(&w0tex, surf + ((size_t)iy * width + (size_t)ix) * 4u, 4u);
                sampled++;
                if (tex[0] > 0.0f || tex[1] > 0.0f || tex[2] > 0.0f)
                    sampled_nonblack++;
                /* The composition's four multiplies: the sampled texel channel times the
                 * interpolated PARAM0. See the note at the multiply report above for the
                 * evidence that rejects the SGPR reading of the same operand field. */
                /* The program's dataflow, instruction by instruction: four V_MUL_F32 of the
                 * sampled register by an interpolated parameter, then two
                 * V_CVT_PKRTZ_F16_F32 packs whose results the compressed EXP exports. The
                 * multiply's sampled operand is src0 read as the VGPR the sample wrote: the
                 * nine-bit reading names an SGPR that the guest's own user data holds as a
                 * descriptor word (s2 = 0x6ec00980, s4 = the T# base), and only the register
                 * reading leaves the four multiplies hazard-free (v1<=v2, v2<=v3, v3<=v4,
                 * v0<=v5: each reads the sample before overwriting it). */
                float ct[4];
                float prog_out[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                int prog_ok = 0;
                float pin[32];
                memset(pin, 0, sizeof(pin));
                if (prog_on) {
                    float uv2[2] = {u, vv};
                    for (unsigned par = 0; par < 8u; par++)
                        for (unsigned c2 = 0; c2 < 4u; c2++)
                            pin[par * 4u + c2] = b0 * parm[par][i0][c2] +
                                                 b1 * parm[par][i1][c2] +
                                                 b2 * parm[par][i2][c2];
                    prog_ok = xf_ps_pixel(&ps, sg_ps, uv2, uv_pixels, pin, prog_out);
                    if (prog_ok) {
                        prog_pixels++;
                        if (prog_out[0] > 0.0f || prog_out[1] > 0.0f || prog_out[2] > 0.0f)
                            prog_nonblack++;
                    }
                }
                for (unsigned c = 0; c < 4u; c++) {
                    float tint_c = b0 * tint[i0][c] + b1 * tint[i1][c] + b2 * tint[i2][c];
                    if (prog_ok) {
                        ct[c] = prog_out[c];
                        continue;
                    }
                    /* The pack to f16 with round-toward-zero, then back: the quantisation the
                     * program's V_CVT_PKRTZ_F16_F32 applies before EXP writes the target. */
                    ct[c] = mul_reads_texel ? xf_f16_rtz(tint_c * tex[c])
                                            : xf_f16_rtz(tex[c] * scale[c]);
                }
                if (presented >= 0 && !present_counted) {
                    present_counted = 1;
                    /* The presented draw's own state and the value the program exports for
                     * this pixel: what the flip buffer will hold, before any total hides it. */
                    fprintf(stderr,
                            "[shade] draw #%lu: params at pixel (%d,%d): p0 (%g %g %g %g) p1 (%g %g %g %g) "
                            "p2 (%g %g %g %g) p3 (%g %g %g %g)\n",
                            draw_no, x, y, (double)pin[0], (double)pin[1], (double)pin[2],
                            (double)pin[3], (double)pin[4], (double)pin[5], (double)pin[6],
                            (double)pin[7], (double)pin[8], (double)pin[9], (double)pin[10],
                            (double)pin[11], (double)pin[12], (double)pin[13], (double)pin[14],
                            (double)pin[15]);
                    fprintf(stderr,
                            "[shade] draw #%lu: presented export at pixel (%d,%d): program "
                            "0x%llx, sg s0..s7 %08x %08x %08x %08x %08x %08x %08x %08x, "
                            "texel (%g %g %g %g) uv (%g,%g) -> (%g %g %g %g)\n",
                            draw_no, x, y, (unsigned long long)ps_addr, sg_ps[0], sg_ps[1],
                            sg_ps[2], sg_ps[3], sg_ps[4], sg_ps[5], sg_ps[6], sg_ps[7],
                            (double)tex[0], (double)tex[1], (double)tex[2], (double)tex[3],
                            (double)u, (double)vv, (double)prog_out[0], (double)prog_out[1],
                            (double)prog_out[2], (double)prog_out[3]);
                    /* One composition is enough to open the dump; empty buffers are skipped
                     * by the dump itself, so a ping-pong buffer that has not been composed yet
                     * is never reported as a frame. */
                    if (++g_present_writes >= 1) {
                        g_present_composed = 1;
                        g_present_seq++;
                        g_present_buffer = presented;
                    }
                }
                if (presented >= 0) {
                    present_copies++;
                    xf_present_learn(saddr);
                    g_shade_wrote = 1;
                }
                uint8_t out[4];
                for (unsigned c = 0; c < 4u; c++) {
                    float f = ct[c];
                    if (!(f > 0.0f))
                        f = 0.0f;
                    if (f > 1.0f)
                        f = 1.0f;
                    out[c] = (uint8_t)(f * 255.0f + 0.5f);
                }
                uint8_t *dstp = dst + (size_t)y * pitch + (size_t)x * 4u;
                memcpy(dstp, out, 4u);
                /* Three named pixels, side by side: the texel the one shared decode read from the
                 * sampled surface, the program's output for it, and the word that lands in the
                 * registered flip buffer. */
                if (presented >= 0 && ((x == 0 && y == 0) || (x == (int)(w / 2u) && y == (int)(h / 2u)) ||
                                       (x == (int)w - 1 && y == (int)h - 1))) {
                    uint32_t fw;
                    memcpy(&fw, dstp, 4u);
                    fprintf(stderr,
                            "[pixel] draw #%lu (%d,%d): sample surface 0x%llx at (%d,%d) = %08x -> texel (%g %g %g %g); parameter 0 (%g %g %g %g); flip word %08x\n",
                            draw_no, x, y, (unsigned long long)saddr, ix, iy, w0tex, (double)tex[0],
                            (double)tex[1], (double)tex[2], (double)tex[3], (double)pin[0],
                            (double)pin[1], (double)pin[2], (double)pin[3], fw);
                }
                if (out[0] | out[1] | out[2])
                    composed_nonblack++;
                if (x < minx) minx = x;
                if (x > maxx) maxx = x;
                if (y < miny) miny = y;
                if (y > maxy) maxy = y;
            }
        }
    }
    /* The frame the composition has just written, measured and written out from the
     * composition itself: the painted draw sequence decides which frames those are, so the
     * same draws produce the same measurement in every run. */
    if (presented >= 0) {
        const char *via = getenv("P2_FRAME_COMPOSE");
        if (via && via[0] && via[0] != '0') {
            static unsigned composed_dumps;
            unsigned cap = 2u;
            const char *c = getenv("P2_FRAME_DUMP");
            if (c && c[0])
                cap = (unsigned)strtoul(c, NULL, 0);
            const char *at_env = getenv("P2_FRAME_AT");
            unsigned long at = (at_env && at_env[0]) ? strtoul(at_env, NULL, 0) : 0ul;
            if (composed_dumps < cap && g_xf.draws >= at) {
                if (p2_vo_dump_composition(presented, surf, width, height, width * 4u,
                                           g_xf.draws) >= 0)
                    composed_dumps++;
            }
        }
    }
    /* Cross-check: what is in the surface at the sampled coordinates is the same memory
     * the sample read, and what was written is what the arithmetic produced. Both are
     * counted from memory, not asserted. */
    {
        uint32_t top[2];
        unsigned long top_n[2];
        xf_value_histogram(surf, (size_t)width * height, 4u, &sampled_nonblack, top, top_n);
        fprintf(stderr,
                "[shade] draw #%lu: surface 0x%llx %ux%u holds %lu non-black pixel(s), top "
                "%08x x%lu then %08x x%lu\n",
                draw_no, (unsigned long long)saddr, width, height, sampled_nonblack, top[0],
                top_n[0], top[1], top_n[1]);
        (void)readback;
    }
    fprintf(stderr,
            "[shade] draw #%lu: %lu pixel(s) covered bbox (%d,%d)-(%d,%d), %lu sampled (%lu "
            "with a non-black texel); surface 0x%llx, %u-byte records from 0x%llx; %lu "
            "composed pixel(s) non-black written to 0x%llx\n",
            draw_no, covered, minx, miny, maxx, maxy, sampled, sampled_nonblack,
            (unsigned long long)saddr, vstride, (unsigned long long)(uintptr_t)vbase,
            composed_nonblack, (unsigned long long)dstaddr);
    /* What the registered flip buffer now holds, read back from the same memory the copy wrote,
     * attributed to the registry region that holds it: the pixel the sampled texel was read for
     * and one more, so the value in the presented surface can be compared with the sample. */
    if (presented >= 0 && present_copies) {
        char hold[320];
        p2_direct_describe_host((uintptr_t)dst, (uint64_t)pitch * h, hold, sizeof(hold));
        uint32_t w00 = 0, wmid = 0;
        memcpy(&w00, dst, 4u);
        memcpy(&wmid, dst + (size_t)(h / 2u) * pitch + (size_t)(w / 2u) * 4u, 4u);
        fprintf(stderr,
                "[present] draw #%lu: flip buffer %d, CB 0x%08x, host 0x%llx [%s]; words at "
                "(0,0) %08x and (%u,%u) %08x written by this draw\n",
                draw_no, presented, g_xf.ctx[0x318], (unsigned long long)dstaddr, hold, w00,
                w / 2u, h / 2u, wmid);
    }
    if (unbacked_pixels)
        fprintf(stderr,
                "[shade] draw #%lu: %lu pixel(s) left unwritten: the export's operand is the value the "
                "vertex program writes to EXP target 12, and this runtime does not execute vertex "
                "programs, so that value is not reproduced here\n",
                draw_no, unbacked_pixels);
    if (present_copies)
        fprintf(stderr,
                "[shade] draw #%lu: present composition: %lu pixel(s) of the program's own "
                "arithmetic (texel x interpolated parameter %u, packed to f16 toward zero and "
                "exported compressed) written to registered buffer %d\n",
                draw_no, present_copies, tint_param[0], presented);
    if (prog_pixels)
        fprintf(stderr,
                "[shade] draw #%lu: the program's own arithmetic ran on %lu pixel(s), %lu of them "\
                "non-black (packed export from its %u sample(s))\n",
                draw_no, prog_pixels, prog_nonblack, ps.nmimg);
    fprintf(stderr,
            "[shade] draw #%lu: %s\n", draw_no,
            composed_nonblack
                ? "the guest's own program left colour in the presented buffer"
                : "the guest's own arithmetic writes black here (its colour multiplies "
                  "take zero scales and the vertex colour is the black the stream carries); "
                  "the texels sampled above are what the surface holds, not a colour chosen "
                  "by this runtime");
    (void)indices;
    (void)instances;
}

/* Per-draw state, for the question "why does this draw not reach a colour target":
 * the target it names, the programs it binds, the three SH windows the engine fills,
 * the attribute descriptors its own table holds and the first records behind them.
 * Off unless P2_GPU_DRAWSTATE is set. */
/* Whether the draw dump has already captured a draw that names the presented surface. */
static int g_psdump_to_screen;


static int psdump_to_screen(void)
{
    return g_psdump_to_screen;
}

static void psdump_mark_to_screen(void)
{
    g_psdump_to_screen = 1;
}

static int drawstate_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("P2_GPU_DRAWSTATE");
        enabled = v && v[0] && v[0] != '0';
    }
    return enabled;
}

static void xf_draw_state(unsigned long draw_no, uint32_t indices, uint32_t instances)
{
    if (!drawstate_enabled() || draw_no > 24u)
        return;
    uint64_t ptrs[2];
    xf_pointers(ptrs);
    const uint8_t *tab = ptrs[1] ? xf_resolve(ptrs[1], 48u) : NULL;
    uint64_t vs = 0, ps = 0;
    const uint8_t *vsc = xform_program(0x48u, &vs);
    const uint8_t *psc = xform_program(0x08u, &ps);
    fprintf(stderr,
            "[state] draw #%lu: %u index(es) x %u inst; CB_COLOR0_BASE 0x%08x CB_COLOR0_INFO 0x%08x CB_COLOR0_ATTRIB 0x%08x; "
            "VS 0x%llx%s PS 0x%llx%s\n",
            draw_no, indices, instances, g_xf.ctx[0x318], g_xf.ctx[0x0A0], g_xf.ctx[0x31C],
            (unsigned long long)vs, vsc ? "" : " (unresolved)", (unsigned long long)ps,
            psc ? "" : " (unresolved)");
    if (draw_no == 1u && drawstate_enabled() && ptrs[1]) {
        const uint8_t *full = xf_resolve(ptrs[1], 256u);
        if (full) {
            fprintf(stderr, "[state]  attribute table @0x%llx, 32 dword(s):\n", (unsigned long long)ptrs[1]);
            for (unsigned k = 0; k < 8u; k++) {
                const uint32_t *d = (const uint32_t *)(full + k * 16u);
                fprintf(stderr, "[state]    V#[%u] = {%08x %08x %08x %08x}\n", k, d[0], d[1], d[2],
                        d[3]);
            }
        }
    }
    if (draw_no == 1u && drawstate_enabled()) {
        /* One-shot: every non-zero SH and context register the guest had programmed by the
         * first draw. The fetch/ES program bind, the vertex-buffer table and the attribute
         * count all live in this image, so it is printed whole rather than guessed at. */
        fprintf(stderr, "[state]  non-zero SH regs:");
        for (unsigned r = 0; r < P2_XF_SHREGS; r++)
            if (g_xf.sh[r])
                fprintf(stderr, " %02x=%08x", r, g_xf.sh[r]);
        fprintf(stderr, "\n[state]  non-zero CTX regs:");
        for (unsigned r = 0; r < 0x400u; r++)
            if (g_xf.ctx[r])
                fprintf(stderr, " %03x=%08x", r, g_xf.ctx[r]);
        fprintf(stderr, "\n");
    }
    for (unsigned k = 0; k < 3u; k++) {
        unsigned w0 = g_xf_windows[k];
        xf_sharp s = xf_read_sharp(&g_xf.sh[w0]);
        const uint8_t *p = s.base ? xf_resolve(s.base, 64u) : NULL;
        fprintf(stderr,
                "[state]  SH %02x = {%08x %08x %08x %08x} base 0x%llx rec %u fmt %08x %s\n", w0,
                g_xf.sh[w0], g_xf.sh[w0 + 1u], g_xf.sh[w0 + 2u], g_xf.sh[w0 + 3u],
                (unsigned long long)s.base, s.num_records, s.format,
                p ? "resolves" : "no memory");
    }
    fprintf(stderr, "[state]  PS s0..s15 =");
    for (unsigned r = 0x0cu; r < 0x1cu; r++)
        fprintf(stderr, " %08x", g_xf.sh[r]);
    fprintf(stderr, "\n");
    {
        xf_sharp c = xf_read_sharp(&g_xf.sh[0x54]);
        const uint8_t *p = c.base ? xf_resolve(c.base, 64u) : NULL;
        fprintf(stderr, "[state]  const window SH 54 base 0x%llx rec %u: %s\n",
                (unsigned long long)c.base, c.num_records, p ? "resolves" : "no memory");
        if (p)
            fprintf(stderr, "[state]    matrix: %08x %08x %08x %08x %08x %08x %08x %08x "
                            "%08x %08x %08x %08x %08x %08x %08x %08x\n",
                    *(const uint32_t *)(p + 0), *(const uint32_t *)(p + 4),
                    *(const uint32_t *)(p + 8), *(const uint32_t *)(p + 12),
                    *(const uint32_t *)(p + 16), *(const uint32_t *)(p + 20),
                    *(const uint32_t *)(p + 24), *(const uint32_t *)(p + 28),
                    *(const uint32_t *)(p + 32), *(const uint32_t *)(p + 36),
                    *(const uint32_t *)(p + 40), *(const uint32_t *)(p + 44),
                    *(const uint32_t *)(p + 48), *(const uint32_t *)(p + 52),
                    *(const uint32_t *)(p + 56), *(const uint32_t *)(p + 60));
    }
    for (unsigned k = 0; tab && k < 3u; k++) {
        uint32_t d[4];
        memcpy(d, tab + k * 16u, 16u);
        const uint8_t *p = d[0] ? xf_resolve(d[0], 64u) : NULL;
        fprintf(stderr, "[state]  attr[%u] = {%08x %08x %08x %08x} %s\n", k, d[0], d[1], d[2],
                d[3], p ? "resolves" : "no memory");
        if (p)
            fprintf(stderr, "[state]    +0: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                    *(const uint32_t *)(p + 0), *(const uint32_t *)(p + 4),
                    *(const uint32_t *)(p + 8), *(const uint32_t *)(p + 12),
                    *(const uint32_t *)(p + 16), *(const uint32_t *)(p + 20),
                    *(const uint32_t *)(p + 24), *(const uint32_t *)(p + 28));
    }
}

/* Run-wide tallies over every draw the walker sees, so "does the guest ever name a
 * colour other than black" is answered from all of a run's draws rather than from the
 * first command buffer. Printed every 500 draws and at the twentieth, so a run that
 * draws 6,000 times reports what its later command buffers carry. */
static unsigned long g_xf_tally_n;
/* Draws the position heuristic could not place: they are counted, not silently dropped, so
 * the share of the guest's draws this instrument actually sees is a reading of the run. */
static unsigned long g_xf_nofetch;
static unsigned g_xf_table_n;
static uint32_t g_xf_table_seen[8];
static unsigned g_xf_colour_n;
static uint32_t g_xf_colour[8];
static unsigned long g_xf_colour_count[8];
/* The first vertex's position, bucketed the same way. "Every draw is a full-screen pass" and
 * "every draw is a sprite quad" have the same 4/6-vertex signature, and they mean opposite
 * things: one is a picture with no content, the other a picture whose content samples empty
 * textures. A distinct first vertex per draw settles which (2026-12-07, em). */
static unsigned g_xf_pos_n;
static float g_xf_pos[8][2];
static unsigned long g_xf_pos_count[8];

static void xf_const_note(unsigned long draw_no, const char *why)
{
    static unsigned shown;
    if (shown++ >= 10u)
        return;
    fprintf(stderr, "[xform] draw #%lu: constants from %s\n", draw_no, why);
}

static void xf_tally(const uint8_t *tab, const uint8_t *vbase, unsigned long draw_no)
{
    if (tab) {
        uint32_t t;
        memcpy(&t, tab, 4u);
        unsigned k = 0;
        while (k < g_xf_table_n && g_xf_table_seen[k] != t)
            k++;
        if (k == g_xf_table_n && g_xf_table_n < 8u)
            g_xf_table_seen[g_xf_table_n++] = t;
    }
    if (vbase) {
        uint32_t c;
        memcpy(&c, vbase + 16, 4u);
        unsigned k = 0;
        while (k < g_xf_colour_n && g_xf_colour[k] != c)
            k++;
        if (k == g_xf_colour_n && g_xf_colour_n < 8u) {
            g_xf_colour[g_xf_colour_n] = c;
            g_xf_colour_count[g_xf_colour_n] = 0;
            g_xf_colour_n++;
        }
        if (k < 8u)
            g_xf_colour_count[k]++;
        float px = 0.0f, py = 0.0f;
        memcpy(&px, vbase, 4u);
        memcpy(&py, vbase + 4, 4u);
        /* One ulp of slack so the same quad seen twice buckets together. */
        unsigned j = 0;
        while (j < g_xf_pos_n && (fabsf(g_xf_pos[j][0] - px) > 1e-6f ||
                                  fabsf(g_xf_pos[j][1] - py) > 1e-6f))
            j++;
        if (j == g_xf_pos_n && g_xf_pos_n < 8u) {
            g_xf_pos[g_xf_pos_n][0] = px;
            g_xf_pos[g_xf_pos_n][1] = py;
            g_xf_pos_count[g_xf_pos_n] = 0;
            g_xf_pos_n++;
        }
        if (j < 8u)
            g_xf_pos_count[j]++;
    }
    g_xf_tally_n++;
    if (g_xf_tally_n == 20u || g_xf_tally_n % 500u == 0u) {
        fprintf(stderr, "[tally] %9.3f ms after %lu draw(s) (%lu tallied, %lu with no vertex fetch): "
                        "%u attribute table(s):", xform_now_ms(), g_xf.draws, g_xf_tally_n,
                g_xf_nofetch, g_xf_table_n);
        for (unsigned k = 0; k < g_xf_table_n; k++)
            fprintf(stderr, " %08x", g_xf_table_seen[k]);
        fprintf(stderr, "; colour dwords at +16:");
        for (unsigned k = 0; k < g_xf_colour_n; k++)
            fprintf(stderr, " %08x x%lu", g_xf_colour[k], g_xf_colour_count[k]);
        fprintf(stderr, "; first vertex:");
        for (unsigned k = 0; k < g_xf_pos_n; k++)
            fprintf(stderr, " (%.3f,%.3f) x%lu", (double)g_xf_pos[k][0], (double)g_xf_pos[k][1],
                    g_xf_pos_count[k]);
        fprintf(stderr, "\n");
    }
    (void)draw_no;
}

/* The software paint path is a measurement instrument, not the renderer: a full-screen
 * draw costs 2,073,600 shaded pixels, and this engine submits about ninety of them per
 * frame into some forty-five targets, so painting an unbounded number of them takes about
 * a second per frame and starves the guest. Every draw still resolves its own target and
 * is routed there; this budget bounds how many draws the instrument measures, and says
 * when it stops. P2_GPU_PAINT_MAX sets it (0 = no limit). */
static int vertdbg_enabled(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("P2_GPU_VERTDBG");
        v = e && *e && *e != '0';
    }
    return v;
}

static int paint_budget(void)
{
    static long left = -2;
    if (left == -2) {
        const char *v = getenv("P2_GPU_PAINT_MAX");
        left = (v && v[0]) ? strtol(v, NULL, 0) : 48;
    }
    if (left == 0)
        return 0;
    /* P2_GPU_PAINT_AFTER=<flips>: hold the instrument back until the guest has finished
     * loading, so a long run reaches its content pass instead of spending its time on the
     * loading screen's full-screen clears. */
    {
        static long after = -2;
        if (after == -2) {
            const char *v = getenv("P2_GPU_PAINT_AFTER");
            after = (v && v[0]) ? strtol(v, NULL, 0) : 0;
        }
        if (after > 0 && (long)p2_vo_flips() < after)
            return 0;
    }
    if (left > 0) {
        left--;
        if (left == 0)
            fprintf(stderr, "[xform] paint budget exhausted: every draw resolved its own target "
                            "from now on, but this instrument measures only the first ones "
                            "(P2_GPU_PAINT_MAX lifts the bound; a full-screen draw costs "
                            "2,073,600 pixels)\n");
    }
    return 1;
}

/* ---- P2_GPU_MEMSCAN: did the guest ever put bytes into the GPU pool? -------
 *
 * The composition samples a surface that this runtime's own solid stage painted, and
 * the question the next step depends on is whether the guest itself ever wrote the
 * texture and target bytes it reads. Every GPU allocation this guest makes comes from
 * sceKernelMapDirectMemory pools (src/runtime/modules/libkernel.c), so the pools are
 * the whole of GPU memory here: a page that is still zero after the guest has uploaded
 * its resources means the engine never uploaded, and a pool dense with non-zero pages
 * means the bytes are there and the sample reads the wrong place. The probe samples
 * eight dwords per 4 KiB page (the first one and every 512 bytes) so a page counts as
 * non-zero only when it holds real content, and reports the first and last such page
 * with the GPU (low-32) word beside the host pointer, which is the form the guest's
 * descriptors carry. Off unless P2_GPU_MEMSCAN is set.
 */
/* `P2_GPU_MEM_DUMP=<gpu>[,<gpu>...]` writes 1 MiB from each GPU address (given as the low-32
 * word a descriptor carries, hex) to out/memdump/<word>.bin, once, at the same point as the
 * memscan. It exists because "the sampler says zero" and "the pool holds bytes" disagreed:
 * the bytes have to be read and looked at, not inferred from a decode. */
static void xf_mem_dump(void)
{
    static int done;
    if (done)
        return;
    const char *list = getenv("P2_GPU_MEM_DUMP");
    if (!list || !list[0])
        return;
    done = 1;
    mkdir("work", 0777);
    mkdir("work/memdump", 0777);
    const char *p = list;
    while (*p) {
        while (*p == ',' || *p == ' ')
            p++;
        if (!*p)
            break;
        const uint32_t word = (uint32_t)strtoul(p, (char **)&p, 16);
        const uint64_t want = 0x100000ull;
        const uint8_t *bytes = xf_resolve_gcn(word, want);
        if (!bytes) {
            fprintf(stderr, "[memdump] 0x%08x does not resolve\n", word);
            continue;
        }
        char path[256];
        snprintf(path, sizeof(path), "work/memdump/%08x.bin", word);
        FILE *f = fopen(path, "wb");
        if (!f) {
            fprintf(stderr, "[memdump] cannot write %s\n", path);
            continue;
        }
        fwrite(bytes, 1, (size_t)want, f);
        fclose(f);
        unsigned long nz = 0;
        for (uint64_t k = 0; k < want; k++)
            if (bytes[k])
                nz++;
        fprintf(stderr, "[memdump] 0x%08x -> %s: %lu of %llu byte(s) non-zero, first %08x %08x "
                        "%08x %08x\n",
                word, path, nz, (unsigned long long)want, bytes[0] | (bytes[1] << 8) |
                (bytes[2] << 16) | ((uint32_t)bytes[3] << 24),
                bytes[4] | (bytes[5] << 8) | (bytes[6] << 16) | ((uint32_t)bytes[7] << 24),
                bytes[8] | (bytes[9] << 8) | (bytes[10] << 16) | ((uint32_t)bytes[11] << 24),
                bytes[12] | (bytes[13] << 8) | (bytes[14] << 16) | ((uint32_t)bytes[15] << 24));
    }
}

static void xf_memscan_report(void)
{
    static int done;
    if (done)
        return;
    done = 1;
    const char *gate = getenv("P2_GPU_MEMSCAN");
    if (!gate || !gate[0] || gate[0] == '0')
        return;
    {
        unsigned long allocs = 0, maps = 0, failures = 0;
        uint64_t mapped = 0, used = 0;
        p2_direct_stats(&allocs, &maps, &failures, &mapped, &used);
        fprintf(stderr,
                "[memscan] direct memory: %lu allocation(s) totalling 0x%llx byte(s), %lu "
                "mapping(s) of 0x%llx byte(s), %lu allocation(s) with no block record\n",
                allocs, (unsigned long long)used, maps, (unsigned long long)mapped, failures);
    }
    /* The guest arena as well: the engine decompresses a group into guest heap buffers
     * before anything could be uploaded, so the two scans together say whether the bytes
     * exist anywhere (heap) or never arrive at all. Bounded to the first 512 MiB of the
     * arena so the probe stays a measurement, not a benchmark. */
    uint64_t glo = 0, ghi = 0;
    p2_hle_guest_range(&glo, &ghi);
    if (ghi > glo) {
        uint64_t glen = ghi - glo;
        if (glen > 0x20000000ull)
            glen = 0x20000000ull;
        unsigned long pages = (unsigned long)(glen >> 12), nz = 0;
        for (unsigned long pg = 0; pg < pages; pg++) {
            const uint8_t *p = (const uint8_t *)(uintptr_t)(glo + (pg << 12));
            int any = 0;
            for (unsigned w = 0; w < 1024u && !any; w++) {
                uint32_t d;
                memcpy(&d, p + (size_t)w * 4u, 4u);
                any = d != 0;
            }
            if (any)
                nz++;
        }
        fprintf(stderr, "[memscan] guest arena 0x%llx..0x%llx: %lu of %lu page(s) non-zero "
                        "(%.2f%%) over the first 512 MiB\n",
                (unsigned long long)glo, (unsigned long long)ghi, nz, pages,
                pages ? 100.0 * (double)nz / (double)pages : 0.0);
    }
    for (unsigned pool = 0; pool < 16u; pool++) {
        uint64_t base = 0, len = 0;
        if (!p2_direct_pool_host(pool, &base, &len) || !len)
            continue;
        unsigned long pages = (unsigned long)((len + 0xFFFu) >> 12);
        unsigned long nz = 0, first = 0, last = 0;
        int have = 0;
        for (unsigned long pg = 0; pg < pages; pg++) {
            const uint8_t *p = (const uint8_t *)(uintptr_t)(base + (pg << 12));
            int any = 0;
            for (unsigned w = 0; w < 1024u && !any; w++) {
                uint32_t d;
                memcpy(&d, p + (size_t)w * 4u, 4u);
                any = d != 0;
            }
            if (!any)
                continue;
            nz++;
            if (!have) {
                first = pg;
                have = 1;
            }
            last = pg;
        }
        uint64_t fhost = base + (first << 12), lhost = base + (last << 12);
        fprintf(stderr,
                "[memscan] pool %u: mapped 0x%llx, %lu of %lu page(s) non-zero (%.2f%%), "
                "first 0x%llx (gpu 0x%08llx), last 0x%llx (gpu 0x%08llx)\n",
                pool, (unsigned long long)len, nz, pages,
                pages ? 100.0 * (double)nz / (double)pages : 0.0,
                (unsigned long long)fhost, (unsigned long long)(fhost & 0xFFFFFFFFull),
                (unsigned long long)lhost, (unsigned long long)(lhost & 0xFFFFFFFFull));
        if (have) {
            const uint8_t *p = (const uint8_t *)(uintptr_t)fhost;
            fprintf(stderr, "[memscan]   first non-zero page:");
            for (unsigned i = 0; i < 8u; i++) {
                uint32_t d;
                memcpy(&d, p + i * 4u, 4u);
                fprintf(stderr, " %08x", d);
            }
            fprintf(stderr, "\n");
        }
    }
}

static void xf_paint_note(unsigned long draw_no)
{
    (void)draw_no;
}

static void xform_draw(unsigned op, uint32_t index_count, uint32_t draw_initiator)
{
    /* The instance count is the guest's VGT_NUM_INSTANCES (uconfig 0x243), not the draw
     * initiator payload word (see the decoder's note). An unset register means one
     * instance, and instance data is not fetched by this runtime, so a draw that really
     * does name several instances is reported rather than duplicated. */
    uint32_t instance_count = g_xf.uc[0x243];
    if (instance_count == 0u)
        instance_count = 1u;
    g_xf_it = op;
    g_xf_icount = index_count;
    g_xf.draws++;
    xf_watch_footprint(g_xf.draws);
    passes_draw(index_count, instance_count);
    /* The paint stages need the register image and this per-draw path whatever the debug printer
     * is set to: gating them on P2_GPU_XFORM made P2_GPU_SHADE=1 dispatch no draw at all (measured
     * in (kc): a 40 s shade run decoded 201,121 draws and executed none). P2_GPU_XFORM only adds
     * the first draw's description. */
    if (!xform_enabled() && !shade_mode() && !raster_mode() && !passes_enabled() &&
        !compose_mode())
        return;
    xform_note_target(g_xf.draws);
    xf_frame_target_add(g_xf.ctx[0x318]);
    xf_draw_state(g_xf.draws, index_count, instance_count);
    drawlog_note(g_xf.draws, index_count, instance_count);
    int first = !g_xf.done;
    g_xf.done = 1;
    uint64_t ptrs[2];
    xf_pointers(ptrs);
    const uint8_t *tab = ptrs[1] ? xf_resolve(ptrs[1], 256u) : NULL;
    g_xf_attr_tab = tab;
    g_xf_attr_tab_addr = ptrs[1];
    /* The composition runs before the vertex fetch, which bails out for these draws ("no
     * descriptor carries positions"): it needs the register image and the attribute table only.
     *
     * It used to run only while neither P2_GPU_SHADE nor P2_GPU_RASTER was set, which made the
     * frame chain impossible to execute in one pass: the engine fills the surface the present copy
     * samples with solid draws (no T#), those are what the raster stage paints, and the textured
     * draws above them are what this copies. With either instrument on, the copies were skipped and
     * the chain stayed empty above the fills (measured (mp): the painted surface reached the flip,
     * the 37 textured draws over it did not). Both now run for the same draw, in stream order. */
    (void)compose_try(g_xf.draws, index_count);
    if (first && xform_enabled()) {
        fprintf(stderr,
                "[xform] %s draw #%lu: %u index(es), initiator %08x, %u instance(s); primitive "
                "%08x\n",
                op == 0x2Du ? "IT_DRAW_INDEX_AUTO" : "draw", g_xf.draws, index_count,
                draw_initiator, instance_count, g_xf.uc[0x242]);
        fprintf(stderr, "[xform] SH 4c..4f = %08x %08x %08x %08x\n", g_xf.sh[0x4c], g_xf.sh[0x4d],
                g_xf.sh[0x4e], g_xf.sh[0x4f]);
        fprintf(stderr, "[xform] SH 50..53 = %08x %08x %08x %08x\n", g_xf.sh[0x50], g_xf.sh[0x51],
                g_xf.sh[0x52], g_xf.sh[0x53]);
        fprintf(stderr, "[xform] SH 54..57 = %08x %08x %08x %08x\n", g_xf.sh[0x54], g_xf.sh[0x55],
                g_xf.sh[0x56], g_xf.sh[0x57]);
        /* Every descriptor window the guest wrote is resolved and printed, so which one
         * is the constant buffer and which one holds vertices is a reading of the bytes
         * rather than an assumption about the register map. */
        for (unsigned k = 0; k < 3; k++) {
            unsigned w0 = g_xf_windows[k];
            xf_sharp s = xf_read_sharp(&g_xf.sh[w0]);
            const uint8_t *p = s.base ? xf_resolve(s.base, 64) : NULL;
            fprintf(stderr,
                    "[xform] window SH %02x = sharp{base %08llx, records %u, format %08x}: %s\n",
                    w0, (unsigned long long)s.base, s.num_records, s.format,
                    p ? "resolves" : "not guest memory");
            if (!p)
                continue;
            char what[64];
            snprintf(what, sizeof(what), "  first 16 dwords at %08llx",
                     (unsigned long long)s.base);
            xf_print_dwords(p, 16, what);
            snprintf(what, sizeof(what), "  first 4 as floats");
            xf_print_floats(p, 4, what);
        }
        /* The pixel stage's own user data: the texture and sampler descriptors the
         * textured program samples. PS user data starts at SH 0x0c, so its first four
         * SGPR pairs are printed and the 8-dword T# resolved. */
        fprintf(stderr, "[xform] PS SH 0c..17 =");
        for (unsigned r = 0x0c; r < 0x18; r++)
            fprintf(stderr, " %08x", g_xf.sh[r]);
        fprintf(stderr, "\n");
        {
            xf_sharp t = xf_read_sharp(&g_xf.sh[0x0c]);
            const uint8_t *p = t.base ? xf_resolve(t.base, 64u) : NULL;
            fprintf(stderr,
                    "[xform] PS T# = {base %08llx, records %u, format %08x}: %s\n",
                    (unsigned long long)t.base, t.num_records, t.format,
                    p ? "resolves" : "not guest memory");
            if (p)
                xf_print_dwords(p, 16, "  first 16 texel dwords");
        }
        for (unsigned k = 0; k < 2; k++) {
            const uint8_t *p = ptrs[k] ? xf_resolve(ptrs[k], 64) : NULL;
            fprintf(stderr, "[xform] user-data pointer s%u:s%u = %08llx: %s\n", k * 2u, k * 2u + 1u,
                    (unsigned long long)ptrs[k], p ? "resolves" : "not guest memory");
            if (!p)
                continue;
            xf_print_dwords(p, 16, "  first 16 dwords");
            xf_print_floats(p, 16, "  first 16 as floats");
        }
        for (unsigned k = 0; tab && k < 3u; k++) {
            uint32_t d[4];
            memcpy(d, tab + k * 16u, 16u);
            const uint8_t *p = d[0] ? xf_resolve(d[0], 64u) : NULL;
            fprintf(stderr,
                    "[xform] desc[%u] at %08llx+%02x = {%08x %08x %08x %08x}: base %s\n", k,
                    (unsigned long long)ptrs[1], k * 16u, d[0], d[1], d[2], d[3],
                    p ? "resolves" : "not guest memory");
            if (!p)
                continue;
            xf_print_dwords(p, 16, "  base +0 dwords");
            xf_print_floats(p, 16, "  base +0 floats");
        }
    }
    static const unsigned *windows = g_xf_windows;

    /* Which of the three descriptors is the position attribute is decided from the
     * bytes: the position stream's records carry w == 1.0 at +12 for every vertex the
     * draw can touch. The record size is the distance between consecutive vertices as
     * the data itself lays them out (0x20 bytes: float4 position, packed colour, three
     * unused floats). */
    const uint8_t *vbase = NULL;
    unsigned vstride = 0;
    uint32_t vcount = index_count ? index_count : 1u;
    if (vcount > P2_XF_MAX_VERTICES)
        vcount = P2_XF_MAX_VERTICES;
    for (unsigned k = 0; tab && k < 3u && !vbase; k++) {
        uint32_t d0;
        memcpy(&d0, tab + k * 16u, 4u);
        const uint8_t *p = d0 ? xf_resolve(d0, 0x100u) : NULL;
        if (!p)
            continue;
        for (unsigned stride = 16; stride <= 64 && !vbase; stride += 16) {
            int ok = 1;
            for (uint32_t i = 0; i < vcount && ok; i++) {
                float w;
                memcpy(&w, p + i * stride + 12u, 4u);
                if (w != 1.0f)
                    ok = 0;
            }
            if (ok) {
                vbase = p;
                vstride = stride;
            }
        }
    }
    if (!vbase) {
        g_xf_nofetch++;
        if (g_xf.draws <= 24u)
            fprintf(stderr, "[xform] draw #%lu: no descriptor carries positions (w == 1) at a "
                            "16..64 byte stride: no vertex fetch\n", g_xf.draws);
        /* A draw that binds a registered flip buffer, or one of the first draws of the frame, is
         * reported whether or not its position stream was found: those are exactly the draws the
         * paint stages used to lose without a line (measured in (kc): from draw 1, every draw of
         * the first frame returned here and the composition at draw #8 sampled an empty surface). */
        if (shade_mode() || raster_mode()) {
            static unsigned long told_nofetch;
            int scanout = xform_scanout_of((uint64_t)g_xf.ctx[0x318]) >= 0;
            if ((scanout || g_xf.draws <= 12u) && told_nofetch < 24ul) {
                told_nofetch++;
                uint64_t ps_addr2 = 0;
                const uint8_t *psc = xform_program(0x08u, &ps_addr2);
                fprintf(stderr,
                        "[nofetch] draw #%lu: %u index(es), %u instance(s), target CB 0x%08x %s; "
                        "ps %s 0x%llx: no descriptor carries positions, so neither paint stage was "
                        "reached for this draw\n",
                        g_xf.draws, index_count, instance_count, g_xf.ctx[0x318],
                        scanout ? "(a registered flip buffer)" : "", psc ? "" : "none at",
                        (unsigned long long)ps_addr2);
            }
        }
        xf_paint_note(g_xf.draws);
        return;
    }
    xf_tally(tab, vbase, g_xf.draws);
    /* Opt-in reading of the bytes the guest actually wrote: every record of the
     * fetched stream, the three descriptor windows, the colour target as written and
     * shifted, and the pixel stage's T# both ways. P2_GPU_VERTDBG=1, first draws only. */
    if (vertdbg_enabled() && g_xf.draws == 1u) {
        fprintf(stderr, "[vdbg] context registers at draw #1 (non-zero):\n");
        for (unsigned r = 0; r < 0x400u; r++)
            if (g_xf.ctx[r])
                fprintf(stderr, "[vdbg]   ctx %03x = %08x\n", r, g_xf.ctx[r]);
        fprintf(stderr, "[vdbg] shader registers at draw #1 (non-zero):\n");
        for (unsigned r = 0; r < P2_XF_SHREGS; r++)
            if (g_xf.sh[r])
                fprintf(stderr, "[vdbg]   sh %03x = %08x\n", r, g_xf.sh[r]);
    }
    if (vertdbg_enabled() && (g_xf.draws <= 6u || g_xf.draws == 500u || g_xf.draws == 2000u)) {
        fprintf(stderr, "[vdbg] draw #%lu: vbase 0x%llx stride %u count %u instance(s) %u\n",
                g_xf.draws, (unsigned long long)(uintptr_t)vbase, vstride, vcount,
                instance_count);
        for (unsigned k = 0; k < 3u; k++) {
            xf_sharp s = xf_read_sharp(&g_xf.sh[g_xf_windows[k]]);
            fprintf(stderr, "[vdbg]   SH %02x: base %08llx records %u format %08x\n",
                    g_xf_windows[k], (unsigned long long)s.base, s.num_records, s.format);
        }
        for (uint32_t v = 0; v < vcount && v < 8u; v++) {
            const uint32_t *r = (const uint32_t *)(vbase + v * vstride);
            fprintf(stderr, "[vdbg]   v%u: %08x %08x %08x %08x %08x %08x %08x %08x\n", v,
                    r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
            fprintf(stderr, "[vdbg]        floats %g %g %g %g | %g %g %g %g\n",
                    (double)*(const float *)(r + 0), (double)*(const float *)(r + 1),
                    (double)*(const float *)(r + 2), (double)*(const float *)(r + 3),
                    (double)*(const float *)(r + 4), (double)*(const float *)(r + 5),
                    (double)*(const float *)(r + 6), (double)*(const float *)(r + 7));
        }
        /* The vertex program's body, which the fetch trampoline reaches through
         * S_SWAPPC s[0:1]: dump it so the exports that build PARAM0/PARAM4 can be
         * decoded instead of inferred. */
        {
            /* The body often sits near the end of the direct pool, so a 512-byte
             * window from its own address crosses the mapping even though the page
             * that holds it resolves. Start at the page and slice at the offset. */
            uint64_t page = ptrs[0] & ~(uint64_t)0xffu;
            const uint8_t *pg = ptrs[0] ? xf_resolve(page, 256u) : NULL;
            const uint8_t *body = pg ? pg + (size_t)(ptrs[0] - page) : NULL;
            if (body) {
                char name[64];
                snprintf(name, sizeof(name), "vsbody-%08llx.bin",
                         (unsigned long long)(ptrs[0] & 0xffffffffu));
                xf_write(name, body, (size_t)(256u - (ptrs[0] - page)));
                fprintf(stderr, "[vdbg]   VS body 0x%llx -> out/xform/%s\n",
                        (unsigned long long)ptrs[0], name);
            } else {
                fprintf(stderr, "[vdbg]   VS body 0x%llx does not resolve\n",
                        (unsigned long long)ptrs[0]);
            }
        }
        uint32_t cbr = g_xf.ctx[0x318];
        uint64_t cb_shift = ((uint64_t)cbr << 8) & 0xffffffffu;
        fprintf(stderr, "[vdbg]   CB_COLOR0_BASE %08x as written=%s shifted(0x%llx)=%s info %08x\n",
                cbr, xf_resolve(cbr, 64) ? "resolves" : "no",
                (unsigned long long)cb_shift,
                xf_resolve(cb_shift, 64) ? "resolves" : "no", g_xf.ctx[0x31c]);
        const uint8_t *a = xf_resolve(cbr, 64);
        const uint8_t *b = xf_resolve(cb_shift, 64);
        if (a) xf_print_dwords(a, 8, "  target as written");
        if (b) xf_print_dwords(b, 8, "  target shifted");
        xf_sharp t = xf_read_sharp(&g_xf.sh[0x0c]);
        uint64_t ts = ((uint64_t)t.base << 8) & 0xffffffffu;
        fprintf(stderr, "[vdbg]   T# base %08llx records %u format %08x: as written=%s shifted 0x%llx=%s\n",
                (unsigned long long)t.base, t.num_records, t.format,
                xf_resolve(t.base, 64) ? "resolves" : "no", (unsigned long long)ts,
                xf_resolve(ts, 64) ? "resolves" : "no");
        const uint8_t *ta = xf_resolve(t.base, 64);
        const uint8_t *tb = xf_resolve(ts, 64);
        if (ta) xf_print_dwords(ta, 8, "  T# as written");
        if (tb) xf_print_dwords(tb, 8, "  T# shifted");
    }
    /* Whether the guest ever names a colour other than black, and when. This is the
     * question a black frame raises, so it is answered from the draw's own records
     * rather than from a guess about the frame. */
    {
        static uint32_t last_nonblack;
        uint32_t c = 0;
        memcpy(&c, vbase + 16, 4u);
        if ((c & 0x00FFFFFFu) && c != last_nonblack) {
            last_nonblack = c;
            fprintf(stderr, "[attr] draw #%lu: colour attribute %08x (first non-black value)\n",
                    g_xf.draws, c);
        }
    }
    /* The constant buffer. The engine writes a V# at SH 0x54 for every draw it submits -
     * measured on draws #1..#9 of the first command buffer: draw #1's V# has 16 records
     * and draws #2..#9 have 4, and every one of them puts the same 4x4 at the base of the
     * buffer it names. So the matrix is the first 16 dwords at SH 0x54's base, and the
     * record count is not what decides whether a draw has constants. The program-derived
     * address and the 16-record window are still resolved and reported, so the three
     * readings are compared instead of one of them being assumed. */
    const uint8_t *m = NULL;
    const char *mwhy = NULL;
    {
        xf_sharp c = xf_read_sharp(&g_xf.sh[0x54]);
        if (c.base) {
            m = xf_resolve(c.base, 64u);
            if (m)
                mwhy = "the first 16 dwords at SH 0x54's base (the V# the engine writes "
                       "for this draw)";
        }
    }
    uint64_t body_addr = 0, caddr = 0;
    unsigned cbase = 0, coff = 0;
    char cwhat[96];
    unsigned have_c = xf_vs_constants(&body_addr, &cbase, &coff, cwhat, sizeof(cwhat), &caddr);
    if (have_c && g_xf.draws <= 24u)
        fprintf(stderr,
                "[xform] draw #%lu: the program names its constants through %s, dword %u -> "
                "0x%llx (body 0x%llx)\n",
                g_xf.draws, cwhat, coff, (unsigned long long)caddr,
                (unsigned long long)body_addr);
    if (!m) {
        for (unsigned k = 0; k < 3 && !m; k++) {
            xf_sharp s = xf_read_sharp(&g_xf.sh[windows[k]]);
            if (s.base && s.num_records == 16u) {
                m = xf_resolve(s.base, 64u);
                if (m)
                    mwhy = "the 16-record descriptor (no SH 0x54 base resolved)";
            }
        }
    }
    if (!m) {
        fprintf(stderr, "[xform] draw #%lu: no constant window resolves\n", g_xf.draws);
        return;
    }
    xf_const_note(g_xf.draws, mwhy);
    float mat[16];
    memcpy(mat, m, sizeof(mat));
    /* The per-draw narration is bounded: the walk sees tens of thousands of draws in a
     * run, and printing each one costs more than the transform it describes. The
     * counters (xf_tally) still see every draw. */
    int talk = g_xf.draws <= 24u;
    if (talk) {
        xf_print_floats(m, 16, "constant buffer (4 rows x float4)");
        fprintf(stderr, "[xform] vertex stream at %08llx: %u record(s) of %u byte(s)\n",
                (unsigned long long)(uintptr_t)vbase, vcount, vstride);
    }

    /* The guest program: v0..v3 = s0*w + s4*z + s12*y + s8*x in the order the twelve
     * V_MAC_F32 issue, with the four S_BUFFER_LOAD_DWORDX4 having filled s0, s4, s12 and
     * s8 from dwords 0, 4, 8 and 12 of the constant buffer. Each load is one matrix row,
     * so output component j is sum over i of row[i][j] * input[i] — a column-vector
     * transform. The two V_MOV_B32 that follow write v4/v5 after their last use. */
    float clip[P2_XF_MAX_VERTICES][4];
    unsigned inside = 0;
    for (uint32_t v = 0; v < vcount; v++) {
        float in[4];
        memcpy(in, vbase + v * vstride, sizeof(in));
        for (unsigned j = 0; j < 4; j++)
            clip[v][j] = mat[0 * 4 + j] * in[0] + mat[1 * 4 + j] * in[1] + mat[2 * 4 + j] * in[2] +
                         mat[3 * 4 + j] * in[3];
        if (clip[v][0] >= -1.0f && clip[v][0] <= 1.0f && clip[v][1] >= -1.0f &&
            clip[v][1] <= 1.0f && clip[v][2] >= 0.0f && clip[v][2] <= 1.0f && clip[v][3] > 0.0f)
            inside++;
        if (first)
            fprintf(stderr,
                    "[xform] vertex %u: in (%g, %g, %g, %g) -> clip (%g, %g, %g, %g)%s\n", v,
                    (double)in[0], (double)in[1], (double)in[2], (double)in[3], (double)clip[v][0],
                    (double)clip[v][1], (double)clip[v][2], (double)clip[v][3],
                    (clip[v][0] >= -1.0f && clip[v][0] <= 1.0f && clip[v][1] >= -1.0f &&
                     clip[v][1] <= 1.0f)
                        ? "  inside the view volume"
                        : "  OUTSIDE the view volume");
    }
    if (talk)
        fprintf(stderr,
            "[xform] draw #%lu: %u index(es), %u vertex(es) fetched, %u inside the view volume; "
            "primitive %u; colour attribute %08x %08x %08x %08x\n",
            g_xf.draws, index_count, vcount, inside, g_xf.uc[0x242],
            vcount ? *(const uint32_t *)(vbase + 16) : 0u,
            vcount ? *(const uint32_t *)(vbase + 20) : 0u,
            vcount ? *(const uint32_t *)(vbase + 24) : 0u,
            vcount ? *(const uint32_t *)(vbase + 28) : 0u);
    if (first) {
        /* The vertex program this draw's bind names: SPI_SHADER_PGM_LO_VS (0x48) and its
         * high byte (0x49), the same pair the bind dump reads. */
        uint64_t prog = ((uint64_t)g_xf.sh[0x48] << 8) | ((uint64_t)(g_xf.sh[0x49] & 0xFFu) << 40);
        xf_dump_artifacts(vbase, vcount, vstride, m, prog, index_count, instance_count);
    }
    /* Every draw executes into the colour target its own CB_COLOR0_BASE names. The
     * routing is the guest's register, not the draw's ordinal: a draw whose target
     * resolves is rasterised wherever it points (offscreen surfaces included), because
     * the composition draw samples the surfaces the earlier draws of the frame paint. */
    /* A draw that names the presented surface is the one the screen shows, and a draw
     * whose records carry a non-black colour is content rather than a clear, so both are
     * measured whether or not the paint budget has run out; the budget only bounds the
     * black offscreen clears. */
    int to_screen = xform_scanout_of((uint64_t)g_xf.ctx[0x318]) >= 0;
    int has_colour = 0;
    for (uint32_t v = 0; v < vcount && !has_colour; v++) {
        float fc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        if (!xf_fetch(tab, 2u, v, fc))
            break;
        has_colour = fc[0] > 0.0f || fc[1] > 0.0f || fc[2] > 0.0f;
    }
    /* One frame is enough to prove the chain, and the software paint is far too slow to
     * run every frame: painting the whole stream held presentation to 0.1 flips/s. Once
     * the frame's composition (the draw naming the presented surface) has been measured,
     * painting stops and the guest's next flip dumps the buffer that draw wrote. */
    static int paint_done;
    static int paint_left = -1; /* frames still to paint, -1 before content is seen */
    int budget = paint_budget();
    /* Every draw of the measured frames is painted, including the ones whose vertex
     * colour is black: those are the passes that fill the surface the composition
     * samples, and skipping them left that surface at zero. P2_GPU_PAINT_AFTER holds the
     * whole stage back until the guest has presented that many flips, so the frame it
     * paints is a loaded one rather than the first loading-screen clear. */
    static long paint_after = -2;
    if (paint_after == -2) {
        const char *v = getenv("P2_GPU_PAINT_AFTER");
        paint_after = (v && v[0]) ? strtol(v, NULL, 0) : 0;
    }
    /* One frame early: the engine ping-pongs its colour targets, so the surface a flip
     * composition samples is filled by the *previous* frame's content draws. Starting at
     * the gate itself painted the partner target after the composition had already read
     * it, and the flip then copied an empty surface (measured in (es): 0 non-black texels
     * sampled by the only draw that wrote a flip buffer). */
    /* The window opens when the guest's present path becomes active, which is the first draw
     * naming a registered buffer, or at the flip gate if that comes first: the present copy is the
     * only reliable "a frame is playing" signal, and it is exactly the draw the measurement
     * needs its source painted for. */
    /* Only the software paint stages act on this, so it is not resolved at all when neither is
     * engaged: the default run must keep its draw throughput (resolving it per draw cost 970 draws
     * per 45 s, measured). */
    int scanout_target =
        (shade_mode() || raster_mode()) && xform_scanout_of((uint64_t)g_xf.ctx[0x318]) >= 0;
    /* P2_GPU_PAINT_FROM=<draw>: open the window at a draw number instead of a flip count. The
     * draw sequence is the guest's own and is identical in every run, a flip's position in it is
     * not, so this is what makes a painted frame reproducible. */
    static long paint_from = -2;
    if (paint_from == -2) {
        const char *v = getenv("P2_GPU_PAINT_FROM");
        paint_from = (v && v[0]) ? strtol(v, NULL, 0) : -1;
    }
    int started = scanout_target || (paint_after > 0 && (long)p2_vo_flips() + 1 >= paint_after) ||
                  (paint_from > 0 && (long)g_xf.draws >= paint_from);

    /* A draw that samples something other than one of this frame's colour targets is a
     * content draw: the engine's clear/copy chain samples only surfaces the frame itself
     * wrote. The stage paints a frame from its first content draw through that same
     * frame's composition, so what is measured and presented is a frame with content
     * rather than a clear; frames before the first one cost nothing, because a black
     * full-screen clear into an unread target changes no pixel this reads back. */
    /* Resolved only by the paint stages: the default run must not pay a per-draw lookup. */
    int content_draw = 0;
    if (shade_mode() || raster_mode())
        content_draw = g_xf.sh[0x10] && !xf_frame_target_has(g_xf.sh[0x10]);
    /* Two frames, not one: the engine ping-pongs its render targets, so the frame that
     * composes to the presentation surface samples what the *previous* frame's content
     * draws wrote. Painting only the content frame would compose an empty partner, which
     * is what the first attempts at this measurement did. */
    if (paint_left < 0 && content_draw)
        paint_left = 4; /* both compositions of two frames: the partner target and the flip */
    /* Paint until the present composition has actually run: the copy that fills a registered
     * buffer lands at a different flip in each run, so a fixed window either misses it (the
     * (ec)/(ed) attempts dumped empty buffers) or paints far past it. The hard cap bounds the
     * cost when a run never presents a composed surface. */
    /* The present copy lands at a different draw in each run, and a flip-count window kept
     * missing it (five attempts dumped an empty buffer). The window is therefore bounded by wall
     * clock from the moment the gate opens, so it covers every draw of the frames that follow the
     * gate regardless of where the copy falls; P2_GPU_PAINT_MS sets its length. */
    static double paint_open_ms;
    static double paint_close_ms = -1.0;
    /* P2_GPU_PAINT_DRAWS bounds the window by painted draw count instead of wall clock, so a dump
     * run paints exactly the same draws every time: the guest's command stream is deterministic,
     * a clock is not. Counting starts when the gate opens. */
    static unsigned long paint_draws_budget;
    static unsigned long painted_draws;
    if (paint_draws_budget == 0ul) {
        const char *v = getenv("P2_GPU_PAINT_DRAWS");
        paint_draws_budget = (v && v[0]) ? strtoul(v, NULL, 10) : 0ul;
    }
    if (started && paint_open_ms == 0.0) {
        paint_open_ms = xform_now_ms();
        painted_draws = 0ul;
        /* A window opened by a present draw stays open: from then on the engine is composing frames,
         * the surface each copy samples is filled by ordinary draws earlier in the same frame, and
         * those are exactly the draws that have to be painted for the copy to have a frame. A window
         * opened by the flip gate alone keeps its bound, because it may never reach the present
         * path. */
        double ms = scanout_target ? 1.0e9 : 8000.0;
        const char *v = getenv("P2_GPU_PAINT_MS");
        if (v && v[0])
            ms = strtod(v, NULL);
        paint_close_ms = paint_open_ms + ms;
    }
    int draws_over = paint_draws_budget > 0ul && painted_draws >= paint_draws_budget;
    int hard_over = (paint_close_ms > 0.0 && xform_now_ms() >= paint_close_ms) || draws_over;
    /* A draw that names a registered scanout buffer is always painted: it is the present copy
     * itself (one or two per frame, cheap), and skipping it is how earlier attempts measured an
     * empty flip buffer even though the window was open. */
    /* CB_COLOR0_BASE is in 256-byte units. Painting the draws that fill the surface the present
     * program samples is what gives the copy a frame to compose; the register target alone is not
     * enough, because that surface is produced by ordinary draws rather than by the present copy. */
    int present_source = xf_present_source((uint64_t)g_xf.ctx[0x318] << 8);
    int paint_now = scanout_target || present_source || (!paint_done && started && !hard_over);
    /* A draw-count bound on the paint itself, so the instrumented set is the guest's own draw
     * indices and not whatever a wall-clock timeout or a late present draw added: with
     * P2_GPU_TRACE_MAX_DRAW set, two runs paint and print exactly the same draws. */
    if (paint_now && xf_trace_max_draw() && g_xf.draws > xf_trace_max_draw())
        paint_now = 0;
    if (paint_now)
        painted_draws++;
    /* The comparison the gate mode question needs: for every draw whose target maps to a
     * registered flip buffer, the guest draw index, that buffer, and whether each stage of the
     * instrument ran for it. Both gate modes must print the same list for the same draws; the
     * counter a gate uses is not an attribution. */
    if (scanout_target) {
        static unsigned target_logs;
        if (target_logs++ < 12u)
            fprintf(stderr,
                    "[target] draw #%lu: CB 0x%08x -> buffer %d, paint_now %d (scanout %d present "
                    "source %d window %d), paint_done %d, painted %lu, started %d, hard_over %d\n",
                    g_xf.draws, g_xf.ctx[0x318], scanout_target, paint_now, scanout_target,
                    present_source, !paint_done && started && !hard_over, paint_done,
                    painted_draws, started, hard_over);
    }
    (void)budget;
    (void)has_colour;
    g_shade_wrote = 0;
    if (paint_now && shade_mode())
        xf_shade_draw(g_xf.draws, vstride, vcount, vbase, clip, index_count, instance_count, tab);
    /* The draw that samples the watched surface is named by the stream, so whether this stage
     * executed it - and whether its output landed - is reported here instead of being inferred. */
    if (g_sample_hit) {
        g_sample_hit = 0;
        fprintf(stderr,
                "[sample] draw #%lu dispatch: executed %d (paint_now %d, P2_GPU_SHADE %d, "
                "P2_GPU_RASTER %d), wrote %d pixel(s) of its target\n",
                g_xf.draws, g_shade_wrote, paint_now, shade_mode(), raster_mode(), g_shade_wrote);
    }
    /* The vertex-colour raster is the fallback for a draw whose program this stage cannot
     * execute; it must not paint over what the program itself wrote. */
    if (paint_now && raster_mode() && !g_shade_wrote) {
        xf_raster_draw(g_xf.draws, vstride, vcount, vbase, clip, index_count, instance_count);
        /* A draw that really names more than one instance is painted once, and said to
         * be: the per-instance fetch (step rate and the offset it adds to each attribute)
         * is not measured, so reading the bytes behind the vertex records and calling the
         * result "instance 1" is not the guest's geometry. That reading produced the
         * white quad at z=0.5 in earlier passes; it is removed rather than kept as a
         * plausible-looking picture. */
        static int multi_named;
        if (instance_count > 1u && multi_named++ < 4)
            fprintf(stderr,
                    "[raster] draw #%lu names %u instances; only instance 0 is painted "
                    "(the per-instance fetch is not measured)\n",
                    g_xf.draws, instance_count);
    }
    /* The composition is the frame's first draw and samples the surface the preceding
     * frame's content draws painted, so one composition samples an empty surface. Paint
     * a few frames' chains, then stop and let the guest flip at full speed. */
    /* `paint_left` is -1 until the first content draw opens the window at 4, so the present
     * copy can arrive first and the bare `--paint_left` then closes the window on that very
     * draw: no content draw was ever painted and every composition sampled an empty surface
     * (measured 2026-12-09: draws #8, #47, #86, #87, #88 were the only draws executed). Only a
     * window that opened may count down, which is what the 4 was for. */
    if (paint_now && to_screen && paint_left > 0 && --paint_left <= 0)
        paint_done = 1;
    /* Measured after the frame chain has been painted, so the scan sees everything
     * the guest uploaded and everything this stage wrote. */
    /* The scan self-gates on P2_GPU_MEMSCAN and runs once, but it used to sit behind the paint
     * stage's completion, so a run with only the scan switch on printed nothing at all (measured
     * (ms)). It now also runs at the first draw after flip 100, which is inside the front-end
     * screen's window and after the guest has had time to upload. */
    if (paint_done || p2_vo_flips() >= 100ul) {
        xf_memscan_report();
        xf_mem_dump();
    }
    xf_paint_note(g_xf.draws);
}


/* The opcode histogram, for the harness report: name and count per opcode that the
 * run carried. Returns how many distinct opcodes were seen; writes up to max
 * (opcode, count) pairs, highest count first. */
unsigned p2_gnm_opcodes(unsigned *op, unsigned long *count, unsigned max)
{
    unsigned n = 0;
    for (unsigned code = 0; code < 256; code++) {
        if (!g_opcodes[code])
            continue;
        if (n < max) {
            op[n] = code;
            count[n] = g_opcodes[code];
        }
        n++;
    }
    for (unsigned i = 0; i + 1 < n && i + 1 < max; i++)
        for (unsigned j = i + 1; j < n && j < max; j++)
            if (count[j] > count[i]) {
                unsigned long c = count[i];
                count[i] = count[j];
                count[j] = c;
                unsigned o = op[i];
                op[i] = op[j];
                op[j] = o;
            }
    return n;
}

const char *p2_gnm_opcode_name(unsigned op);

void p2_gnm_stats(unsigned long *dcbs, unsigned long *packets, unsigned long *draws,
                  unsigned long *unresolved)
{
    if (dcbs)
        *dcbs = g_dcb_decoded + g_ccb_decoded;
    if (packets)
        *packets = g_dcb_packets;
    if (draws)
        *draws = g_dcb_draws;
    if (unresolved)
        *unresolved = g_dcb_unresolved;
}

/* Resolves one submitted buffer at its GPU address and decodes its packets. Every
 * buffer the guest passes in a submission goes through here — each DCB and each CCB,
 * with the size the guest supplied for that entry — so no submitted GPU work is
 * accepted and dropped. */
static void gnm_gpu_submit(uint32_t gpu_addr, const uint8_t *cb, uint32_t len);

static void gnm_submit_buffer(uint32_t gpu_addr, uint32_t len, const char *label, int log_all)
{
    const int dbg_t0 = getenv("P2_GPU_DRAW_COST") != NULL;
    const double res_t0 = dbg_t0 ? xform_now_ms() : 0.0;
    const uint8_t *cb = p2_direct_resolve(gpu_addr, len);
    const char *where = "a direct-memory pool";
    if (!cb) {
        cb = p2_heap_resolve_gpu(gpu_addr, len);
        where = "a guest-heap block";
    }
    if (!cb) {
        g_dcb_unresolved++;
        if (gnm_log())
            fprintf(stderr, "[gnm] %s gpu 0x%08x (%u byte(s)): no memory this runtime holds "
                            "covers it\n", label, gpu_addr, len);
        return;
    }
    if (label[0] == 'c')
        g_ccb_decoded++;
    else
        g_dcb_decoded++;
    if (gnm_log() && log_all)
        fprintf(stderr, "[gnm] %s gpu 0x%08x, %u byte(s), reads from %s\n", label, gpu_addr, len,
                where);
    const double res_t1 = dbg_t0 ? xform_now_ms() : 0.0;
    gpu_dump_cb(cb, len, label);
    const int dbg_cost = dbg_t0;
    const double sw_t0 = dbg_cost ? xform_now_ms() : 0.0;
    gnm_decode_stream(cb, len, label, gnm_log() && log_all);
    const double sw_t1 = dbg_cost ? xform_now_ms() : 0.0;
    /* The same bytes the guest wrote: the backend decodes them and records the draws (opt-in,
     * P2_GPU_BACKEND=1). */
    gnm_gpu_submit(gpu_addr, cb, len);
    if (dbg_cost) {
        static double res_ms, sw_ms, gpu_ms;
        static unsigned long bufs;
        res_ms += res_t1 - res_t0;
        sw_ms += sw_t1 - sw_t0;
        gpu_ms += xform_now_ms() - sw_t1;
        if (++bufs % 200ul == 0ul)
            fprintf(stderr, "[gnm-cost] %lu buffer(s): resolve %.1f ms, software decode %.1f ms, "
                            "gpu backend %.1f ms\n", bufs, res_ms, sw_ms, gpu_ms);
    }
}

/* Decodes one submitted buffer's PM4 stream.
 *
 * The walk is strict about the two things a decoder can get wrong: the packet count
 * comes from the header (bits 29:16, plus one, for type-3 and type-0; the count field
 * itself for type-2 fill), and a zero dword at a packet boundary is *not* treated as
 * the end of the stream — a zero header is a legal type-0 register write (register 0,
 * one word). A buffer whose remainder is entirely zero is reported as zero padding;
 * any other stop is reported with the offset, type, opcode and word count of the exact
 * packet that stopped it, so a truncated stream names its cause instead of going quiet.
 */
const char *p2_gnm_opcode_name(unsigned op)
{
    return gnm_it_name(op);
}

/* ---- G0 evidence: the guest's own command buffers and shader binaries -------- *
 *
 * A renderer cannot be written from a guess about what the guest's shaders contain.
 * `P2_GPU_DUMP=1` writes what the guest actually submitted: each decoded command
 * buffer to out/dcb/, and each distinct shader binary a bind packet names to
 * out/shaders/. The bytes come from the user's own dump at run time and are never
 * checked in; tools/gpu_dump.py reads them back and prints the register state, the
 * draws and the per-shader instruction histogram.
 */
static int gpu_dump_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("P2_GPU_DUMP");
        enabled = v && v[0] && v[0] != '0';
    }
    return enabled;
}

static const char *gpu_dump_dir(const char *fallback)
{
    const char *d = getenv("P2_GPU_DUMP_DIR");
    return d && d[0] ? d : fallback;
}

/* A shader binary is resolved at the program address its bind packet names. Only as
 * much as the resolver will hand over is written, so an address near the end of a
 * pool yields a short file rather than a read past it. */
static void gpu_dump_shader(const char *stage, uint64_t prog)
{
    static uint64_t seen[512];
    static unsigned nseen;
    if (!gpu_dump_enabled() || !prog)
        return;
    for (unsigned i = 0; i < nseen; i++)
        if (seen[i] == prog)
            return;
    if (nseen == sizeof(seen) / sizeof(seen[0]))
        return;
    seen[nseen++] = prog;
    uint64_t want = 0x2000;
    const uint8_t *code = p2_direct_resolve(prog, want);
    if (!code)
        code = p2_heap_resolve_gpu(prog, want);
    while (!code && want > 0x100) {
        want >>= 1;
        code = p2_direct_resolve(prog, want);
        if (!code)
            code = p2_heap_resolve_gpu(prog, want);
    }
    if (!code) {
        fprintf(stderr, "[gnm] P2_GPU_DUMP: %s program 0x%llx does not resolve\n", stage,
                (unsigned long long)prog);
        return;
    }
    const char *dir = gpu_dump_dir("work/shaders");
    mkdir(dir, 0777);
    char path[512];
    snprintf(path, sizeof(path), "%s/%s-%08llx.bin", dir, stage, (unsigned long long)(uint32_t)prog);
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "[gnm] P2_GPU_DUMP: cannot write %s\n", path);
        return;
    }
    size_t wrote = fwrite(code, 1, (size_t)want, f);
    fclose(f);
    uint32_t h[4] = {0, 0, 0, 0};
    memcpy(h, code, want >= sizeof(h) ? sizeof(h) : (size_t)want);
    fprintf(stderr, "[gnm] P2_GPU_DUMP: %s program 0x%llx -> %s (%zu byte(s), header %08x %08x %08x %08x)\n",
            stage, (unsigned long long)prog, path, wrote, h[0], h[1], h[2], h[3]);
}

/* The submitted buffer itself, so the state the guest built around its draws can be
 * read back offline at packet level instead of from a 400-line log prefix.
 *
 * `P2_GPU_DUMP_CAP` (default 64) bounds how many submissions are written, and
 * `P2_GPU_DUMP_SKIP` (default 0) skips that many first. The skip is what makes a late
 * window measurable: the front-end screen appears at flip 47 and the run submits about
 * two command buffers per flip, so the default cap covers roughly the first 32 flips and
 * never reaches the screen. `P2_GPU_DUMP_SKIP=200` starts at about flip 100. The file
 * name keeps the submission index, so the window's position in the run is unambiguous. */
static void gpu_dump_cb(const uint8_t *bytes, uint32_t len, const char *label)
{
    static unsigned long seen;
    static unsigned long written;
    static long skip = -1, cap = -1;
    if (!gpu_dump_enabled())
        return;
    if (skip < 0) {
        const char *s = getenv("P2_GPU_DUMP_SKIP");
        skip = (s && *s) ? strtol(s, NULL, 0) : 0;
        if (skip < 0)
            skip = 0;
    }
    if (cap < 0) {
        const char *c = getenv("P2_GPU_DUMP_CAP");
        cap = (c && *c) ? strtol(c, NULL, 0) : 64;
        if (cap <= 0)
            cap = 1;
    }
    unsigned long idx = seen++;
    if (idx < (unsigned long)skip || written >= (unsigned long)cap)
        return;
    const char *dir = gpu_dump_dir("work/dcb");
    mkdir(dir, 0777);
    char path[512];
    snprintf(path, sizeof(path), "%s/%05lu-%s.bin", dir, idx, label);
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    size_t wrote = fwrite(bytes, 1, len, f);
    fclose(f);
    written++;
    fprintf(stderr, "[gnm] P2_GPU_DUMP: #%lu %s (%u byte(s)) -> %s\n", idx, label, len, path);
    (void)wrote;
}

static void gnm_decode_stream(const uint8_t *bytes, uint32_t len, const char *label, int log)
{
    const uint32_t *w = (const uint32_t *)(const void *)bytes;
    uint32_t dw = len / 4;
    uint32_t at = 0;
    while (at < dw && w[at] == 0)
        at++;
    uint32_t head = at;
    unsigned counts[256];
    memset(counts, 0, sizeof(counts));
    unsigned packets = 0, type0 = 0, type2 = 0, type3 = 0, shown = 0, draws = 0, resyncs = 0;
    unsigned strays = 0;
    uint64_t pad = 0;
    uint32_t stop_at = 0, stop_words = 0;
    unsigned stop_type = 0, stop_op = 0;
    int stopped = 0; /* 0 = exact end, 1 = zero padding, 2 = packet past the end */
    while (at < dw) {
        uint32_t d0 = w[at];
        if (d0 == 0) {
            /* A zero header is a legal type-0 register write, but the engine also uses
             * zero dwords as the padding of the block it reserves for the driver
             * (+0xbc in every buffer). Distinguish the two by what follows: zeros to
             * the end are padding; a non-zero dword later is not a packet boundary, so
             * the walk stops and names both offsets instead of decoding padding as
             * commands. */
            uint32_t rest = at;
            while (rest < dw && w[rest] == 0)
                rest++;
            if (rest == dw) {
                pad = (uint64_t)(dw - at) * 4u;
                stopped = 1;
                stop_at = at;
                break;
            }
            /* Not padding: there is more command data after the zeros. Report the gap
             * and continue the walk at the first non-zero dword, so a stream whose
             * commands sit behind a zero block is decoded instead of truncated. */
            if (log)
                fprintf(stderr,
                        "[gnm] %s +0x%04x: zero dword, resuming at +0x%04x after %u byte(s) of "
                        "zeros\n",
                        label, at * 4u, rest * 4u, (rest - at) * 4u);
            if (log && shown < 400) {
                fprintf(stderr, "[gnm] %s +0x%04x bytes:", label, rest * 4u);
                for (uint32_t k = rest; k < rest + 16 && k < dw; k++)
                    fprintf(stderr, " %08x", w[k]);
                fprintf(stderr, "\n");
            }
            resyncs++;
            at = rest;
            continue;
        }
        unsigned type = d0 >> 30;
        unsigned top_op = type == 3 ? ((d0 >> 8) & 0xFFu) : 0u;
        uint32_t count = (d0 >> 16) & 0x3FFFu;
        uint32_t n;
        if (type == 3 || type == 0)
            /* Every type-3 packet, NOP included, stores `payload dwords - 1` in its
             * count field: header + count + 2 dwords.  The guest's NOP blocks carry
             * inline data in the body and the CP skips it; see Pm4Walker::next. */
            n = count + 1u;
        else if (type == 2)
            n = count;
        else
            n = count + 1u;
        /* A type-0 register write wider than 256 dwords is not a register write; the
         * stream has stale words in reused regions, so the walk resyncs one dword at a
         * time and counts what it skipped instead of accepting a length that swallows
         * real packets. */
        /* PM4 has no type-1 packet; type-0 wider than 256 dwords and unknown type-3
         * opcodes are data, skipped one dword at a time.  NOP is an ordinary known
         * type-3 opcode whose count gives the body length. */
        if (type == 1u || (type == 0 && n > 256u) ||
            (type == 3 && !gnm_it_known(top_op))) {
            strays++;
            at++;
            continue;
        }
        /* A candidate that would run past the buffer is a word of data that happens to
         * start with a plausible header, not the end of the stream: skip the dword and
         * keep looking, and count it with the other strays. The walk only ends where the
         * data ends (all remaining dwords zero) or at the buffer size. */
        if (at + 1u + n > dw) {
            strays++;
            at++;
            continue;
        }
        g_packet_seq++;
        if (type == 3) {
            counts[top_op]++;
            g_opcodes[top_op]++;
            type3++;
            xform_track(top_op, w + at + 1, n);
            if (top_op == 0x47u)
                gnm_event_write("IT_EVENT_WRITE_EOP", w + at + 1, n);
            else if (top_op == 0x48u)
                gnm_event_write("IT_EVENT_WRITE_EOS", w + at + 1, n);
            else if (top_op == 0x37u)
                gnm_write_data(w + at + 1, n);
            else if (top_op == 0x40u)
                gnm_copy_data(w + at + 1, n);
            else if (top_op == 0x41u)
                gnm_move_packet("cpdma", w + at + 1, n, &g_cp_dma_packets, &g_cp_dma_in_fp,
                                &cpdma_shown);
            else if (top_op == 0x50u)
                gnm_move_packet("dmadata", w + at + 1, n, &g_dma_data_packets, &g_dma_data_in_fp,
                                &dmadata_shown);
            if (top_op == 0x27u || top_op == 0x2Du || top_op == 0x2Eu || top_op == 0x35u) {
                draws++;
                /* `P2_GPU_DRAW_ADDR` (probe, 2026-12-12 (ih)): the packet this draw was decoded
                 * from, as (buffer label, dword offset). Two consecutive draws that name the same
                 * packet are one guest packet executed twice - the duplicate a byte-identical pair
                 * of draws would otherwise be blamed on the guest for. */
                if (getenv("P2_GPU_DRAW_ADDR"))
                    fprintf(stderr, "[drawaddr] draw #%lu op %02x %s +0x%04x count %u\n", (unsigned long)draws,
                            top_op, label, at * 4u, count);
                /* The write watch is armed from the guest's first draw, not from a checkpoint: the
                 * bytes it is watching have to be watched before anything can upload them, and the
                 * draw count is the same in every run. */
                xf_watch_arm(xf_watch_word(), draws);
                /* The two payload words of a draw are the index count and the draw
                 * initiator (`VGT_DRAW_INITIATOR`, payload word 1). The initiator is not
                 * an instance count: every draw of this guest carries 0x2, which is its
                 * DI_SRC_SEL field, and reading it as "2 instances" made the paint stage
                 * fetch a second quad from the bytes behind the vertex records - geometry
                 * the guest never submitted (2026-12-07, ep). The instance count is the
                 * guest's own VGT_NUM_INSTANCES (uconfig 0x243), which is 0 when the
                 * engine leaves the register alone, i.e. one instance. */
                {
                    /* A draw whose payload word 0 cannot be a vertex count is reported with its own
                     * words, because the count decides how many records the quad and the UV rect are
                     * read from (measured (ff): the surface copies carry 0xc0000000). */
                    static unsigned bogus_told;
                    if (n > 0u && w[at + 1] > 4096u && bogus_told < 8u) {
                        bogus_told++;
                        fprintf(stderr, "[drawpkt] draw #%lu: op %02x n %u at %u:",
                                g_xf.draws + 1u, top_op, n, at);
                        for (long k = -4; k <= 6; k++) {
                            const long j = (long)at + k;
                            if (j >= 0 && j < (long)dw)
                                fprintf(stderr, " %s%08x", k == 0 ? "[" : "", w[j]);
                        }
                        fprintf(stderr, "\n");
                    }
                }
                xform_draw(top_op, n > 0u ? w[at + 1] : 0u, n > 1u ? w[at + 2] : 0u);
                xf_scan_draw(g_xf.draws);
                xf_targetscan_draw(g_xf.draws);
                xf_sample_draw(g_xf.draws);
            }
            /* SET_SH_REG 0x48 binds SPI_SHADER_PGM_LO/HI_VS, 0x08 the PS pair; the
             * program address is (LO << 8) | ((HI & 0xFF) << 40). */
            /* A program bind is register + two address dwords: three payload words. */
            if (top_op == 0x76u && n >= 3u && (w[at + 1] == 0x48u || w[at + 1] == 0x08u)) {
                uint64_t prog = ((uint64_t)w[at + 2] << 8) | ((uint64_t)(w[at + 3] & 0xFFu) << 40);
                gpu_dump_shader(w[at + 1] == 0x48u ? "vs" : "ps", prog);
            }
        } else if (type == 2) {
            type2++;
        } else {
            type0++;
        }
        if (log && shown < 400) {
            fprintf(stderr,
                    "[gnm] %s +0x%04x %s (type %u, opcode 0x%02x, %u word(s)): %08x %08x %08x\n",
                    label, at * 4u, type == 3 ? gnm_it_name((d0 >> 8) & 0xFFu) : "", type,
                    (d0 >> 8) & 0xFFu, n, d0, at + 1 < dw ? w[at + 1] : 0,
                    at + 2 < dw ? w[at + 2] : 0);
            shown++;
        }
        packets++;
        at += 1u + n;
    }
    g_dcb_packets += packets;
    g_dcb_draws += draws;
    if (!log)
        return;
    fprintf(stderr,
            "[gnm] %s %u byte(s): first packet at +0x%x, %u packet(s) = %u type-0, %u type-2, "
            "%u type-3, %u draw(s), %u zero gap(s), %u stray dword(s) walked through\n",
            label, len, head * 4u, packets, type0, type2, type3, draws, resyncs, strays);
    if (stopped == 1)
        fprintf(stderr, "[gnm] %s +0x%04x..+0x%04x (%llu byte(s)) is zero padding\n", label,
                stop_at * 4u, len, (unsigned long long)pad);
    else if (stopped == 2)
        fprintf(stderr,
                "[gnm] %s +0x%04x stops the walk: type-%u packet %s opcode 0x%02x with %u word(s) "
                "runs past the %u-byte buffer\n",
                label, stop_at * 4u, stop_type, stop_type == 3 ? gnm_it_name(stop_op) : "", stop_op,
                stop_words, len);
    else if (stopped == 3)
        fprintf(stderr, "[gnm] %s +0x%04x: a zero dword stopped the walk\n", label, stop_at * 4u);
    else
        fprintf(stderr, "[gnm] %s stream ends exactly at the buffer size\n", label);
    for (unsigned op = 0; op < 256; op++) {
        if (!counts[op])
            continue;
        fprintf(stderr, "[gnm] %s   %-22s 0x%02x x %u\n", label, gnm_it_name(op), op, counts[op]);
    }
}

/* ---- the rest of the driver the guest calls every frame --------------------- *
 *
 * These were answered by the unimplemented default (a bare 0) until the corrected
 * NIDs made the calls visible: sceGnmDrawInitDefaultHardwareState and
 * sceGnmInsertWaitFlipDone are called once per presented frame, the shader setters
 * thousands of times, and sceGnmIsUserPaEnabled hundreds of thousands of times.
 */

/* sceGnmDeleteEqEvent(equeue, ident): the inverse of sceGnmAddEqEvent, so the
 * subscription has to go, not just return success. */
static uint64_t h_gnm_delete_eq_event(uint64_t eq, uint64_t ident, uint64_t c, uint64_t d,
                                      uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    p2_equeue_unsubscribe(eq, ident);
    pthread_mutex_lock(&g_eq_lock);
    for (unsigned i = 0; i < g_eq_count; i++) {
        if (g_eq[i].eq == eq && g_eq[i].id == ident) {
            g_eq[i] = g_eq[g_eq_count - 1];
            g_eq_count--;
            break;
        }
    }
    pthread_mutex_unlock(&g_eq_lock);
    if (gnm_log())
        fprintf(stderr, "[gnm] sceGnmDeleteEqEvent(queue 0x%llx, ident 0x%llx)\n",
                (unsigned long long)eq, (unsigned long long)ident);
    return 0;
}

/* sceGnmGetEqEventType(equeue, ident, uint32_t *type): the type the driver registered
 * for that ident. The two kinds this runtime registers are the submit completion
 * (0x40, SCE_GNM_SUBMIT_DONE) and the video-out flip (0x6); anything else was never
 * subscribed and is reported as an error rather than a made-up type. */
static uint64_t h_gnm_get_eq_event_type(uint64_t eq, uint64_t ident, uint64_t out, uint64_t d,
                                        uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    int known = p2_equeue_subscribed(eq, ident);
    if (known && p2_hle_guest_writable(out, 4))
        *(uint32_t *)(uintptr_t)out = ident == P2_GNM_SUBMIT_DONE_ID ? 1u : 2u;
    if (gnm_log())
        fprintf(stderr, "[gnm] sceGnmGetEqEventType(queue 0x%llx, ident 0x%llx) -> %s\n",
                (unsigned long long)eq, (unsigned long long)ident,
                known ? "registered" : "not subscribed on this queue");
    return known ? 0 : (uint64_t)-1;
}

/* sceGnmDingDong(queue, offset, size): the ring kick. Submissions in this runtime are
 * decoded and presented synchronously inside the submit call, so there is no queued
 * work left for a kick to start; accepting it is what keeps the guest's ring protocol
 * working, and the log says so. */
static uint64_t h_gnm_ding_dong(uint64_t queue, uint64_t offset, uint64_t size, uint64_t d,
                                uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    if (gnm_log())
        fprintf(stderr, "[gnm] sceGnmDingDong(queue %llu, offset 0x%llx, 0x%llx byte(s)): "
                        "nothing queued, submissions complete inside the submit call\n",
                (unsigned long long)queue, (unsigned long long)offset, (unsigned long long)size);
    return 0;
}

/* sceGnmFlushGarlic(): a writeback barrier for the garlic (compute) aperture. Host
 * memory is coherent for the guest's own stores, so the barrier is already satisfied
 * by the time the guest asks for it. */
static uint64_t h_gnm_flush_garlic(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                   uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    return 0;
}

/* sceGnmValidateCommandBuffers(count, dcbAddr, dcbSize): a debug validation of the
 * stream. This runtime decodes every buffer it is given on the submission path, so
 * the answer here is the result of that decode: 0 when every buffer resolved. */
static uint64_t h_gnm_validate_command_buffers(uint64_t count, uint64_t dcbs, uint64_t sizes,
                                               uint64_t d, uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    if (!count || !dcbs || !sizes)
        return 0;
    if (!p2_hle_guest_pointer(dcbs, count * 4) || !p2_hle_guest_pointer(sizes, count * 4))
        return 1;
    const uint32_t *a = (const uint32_t *)(uintptr_t)dcbs;
    const uint32_t *s = (const uint32_t *)(uintptr_t)sizes;
    for (uint64_t i = 0; i < count; i++) {
        if (!s[i])
            continue;
        if (!p2_direct_resolve(a[i], s[i]) && !p2_heap_resolve_gpu(a[i], s[i]))
            return 1;
    }
    return 0;
}

/* sceGnmIsUserPaEnabled(): whether the guest may use the performance analyser. This
 * runtime does not implement the PA counters, so the answer is 0 (disabled); the
 * guest calls it once per frame and only uses it to decide whether to insert PA
 * packets. */
static uint64_t h_gnm_is_user_pa_enabled(uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                                         uint64_t e, uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    return 0;
}

/* sceGnmMapComputeQueue / UnmapComputeQueue: the ring the guest will ding. Every
 * submission is completed inside the submit call, so the mapping is recorded (and
 * logged) rather than used to drive a queue. */
static uint64_t h_gnm_map_compute_queue(uint64_t queue_id, uint64_t pipe_id, uint64_t ring,
                                        uint64_t d, uint64_t e, uint64_t f)
{
    (void)d; (void)e; (void)f;
    if (gnm_log())
        fprintf(stderr, "[gnm] sceGnmMapComputeQueue(queue %llu, pipe %llu, ring 0x%llx)\n",
                (unsigned long long)queue_id, (unsigned long long)pipe_id,
                (unsigned long long)ring);
    return 0;
}

static uint64_t h_gnm_unmap_compute_queue(uint64_t queue_id, uint64_t b, uint64_t c, uint64_t d,
                                          uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (gnm_log())
        fprintf(stderr, "[gnm] sceGnmUnmapComputeQueue(queue %llu)\n",
                (unsigned long long)queue_id);
    return 0;
}

/* sceGnmLogicalCuIndexToPhysicalCuIndex / LogicalCuMaskToPhysicalCuMask: Liverpool has
 * 18 compute units and the guest's logical order is the physical order on it, so both
 * maps are the identity. The observation that justifies it is that the guest uses the
 * results only to size its dispatch grid. */
static uint64_t h_gnm_logical_cu_index(uint64_t index, uint64_t b, uint64_t c, uint64_t d,
                                       uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    return index;
}

static uint64_t h_gnm_logical_cu_mask(uint64_t mask, uint64_t b, uint64_t c, uint64_t d,
                                      uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    return mask;
}

/* ---- shader stage state, markers and the remaining submit calls ------------- *
 *
 * The engine names its shaders by GPU address (the same 32-bit addresses its
 * command buffers use); those calls used to fall through to the unimplemented list,
 * so nothing recorded where the guest's own shader code lives. They are recorded
 * here — stage, address, modReg and offset — so a decoder can fetch the guest's
 * shader binary out of guest memory instead of substituting a lookalike. Nothing is
 * executed yet.
 */
/* ---- PM4 emission for the shader setters ----------------------------------- *
 *
 * sceGnmSetPsShader(cmdbuf, size_in_dwords, const uint32_t *ps_regs) and
 * sceGnmSetVsShader(cmdbuf, size_in_dwords, const uint32_t *vs_regs, modifier) are not
 * queries: they *write the shader-bind packets into the guest's command buffer* and the
 * guest then continues at a fixed offset after them. This runtime used to answer them
 * with 0 and write nothing, which is why every command buffer had a zero hole of exactly
 * the size of these packets (116 bytes before a VS bind, 160 before a PS bind - measured
 * on every submitted DCB) and why the stream never contained SPI_SHADER_PGM_LO/HI: the
 * program registers were the part the driver was supposed to write.
 *
 * The packet layout below is the driver's, from the reference implementation:
 *
 *   PS: SET_SH_REG 8  (SPI_SHADER_PGM_LO/HI_PS), SET_SH_REG 10 (PGM_RSRC1/2_PS),
 *       SET_CONTEXT_REG 0x1c4 (Z/COL_FORMAT), 0x1b3 (PS_INPUT_ENA/ADDR), 0x1b6
 *       (PS_IN_CONTROL), 0x1b8 (BARYC_CNTL), 0x203 (DB_SHADER_CONTROL), 0x8f
 *       (CB_SHADER_MASK), then one NOP packet with 11 body dwords (12 dwords)
 *                                                          = 40 dwords = 160 bytes
 *   VS: SET_SH_REG 0x48 (SPI_SHADER_PGM_LO/HI_VS), SET_SH_REG 0x4a (PGM_RSRC1/2_VS),
 *       SET_CONTEXT_REG 0x207 (PA_CL_VS_OUT_CNTL), 0x1b1 (SPI_VS_OUT_CONFIG), 0x1c3
 *       (SPI_SHADER_POS_FORMAT), then one NOP packet with 11 body dwords (12 dwords)
 *                                                          = 29 dwords = 116 bytes
 *
 * A NULL register array is the driver's "unbind" form: the program address and the
 * shader control registers are written as zero.
 */
typedef struct {
    uint64_t gpu_addr, mod_reg, offset;
    unsigned long calls;
} gnm_shader_slot;

static gnm_shader_slot g_shader[7];
static const char *const g_shader_stage[7] = {"ps", "vs", "es", "hs", "ls", "cs", "gs"};

/* The count field of a type-3 packet is `payload dwords - 1`, i.e. the walker's total
 * is `header + count + 2`.  The guest reserves 40 dwords (160 bytes) for a PS bind and
 * 29 dwords (116 bytes) for a VS bind (measured before the (pi) fix: its next packet
 * started at +0xA0 / +0x74).  The NOP trailing block is one packet with 11 body dwords
 * (12 dwords), not 11 separate zero-count NOP headers: the old emitter wrote 39/28
 * dwords and left the last dword of the guest's slot unwritten.  That stale dword was
 * decoded as a packet and swallowed the SH 0x4c/0x08 binds, which made present frames
 * white (B77). */
static uint32_t *gnm_emit_reg(uint32_t *at, unsigned opcode, unsigned reg, unsigned nvals,
                              const uint32_t *vals)
{
    *at++ = (3u << 30) | (nvals << 16) | ((opcode & 0xFFu) << 8);
    *at++ = reg;
    for (unsigned i = 0; i < nvals; i++)
        *at++ = vals ? vals[i] : 0u;
    return at;
}

static uint32_t *gnm_emit_reg2(uint32_t *at, unsigned opcode, unsigned reg, uint32_t a, uint32_t b)
{
    uint32_t v[2] = {a, b};
    return gnm_emit_reg(at, opcode, reg, 2, v);
}

/* One type-3 NOP packet with `payload_words` body dwords (header count = payload - 1).
 * The CP skips the whole body; zero it so no stale packet-shaped word survives. */
static uint32_t *gnm_emit_nops(uint32_t *at, unsigned payload_words)
{
    const unsigned count = payload_words ? payload_words - 1u : 0u;
    *at++ = (3u << 30) | ((count & 0x3FFFu) << 16) | (0x10u << 8);
    for (unsigned i = 0; i < payload_words; i++)
        *at++ = 0u;
    return at;
}

/* Returns the number of dwords written, or 0 when the guest's buffer cannot hold them. */
static unsigned gnm_emit_ps(uint32_t *at, const uint32_t *ps)
{
    uint32_t *start = at;
    at = gnm_emit_reg2(at, 0x76u, 8u, ps ? ps[0] : 0u, ps ? ps[1] : 0u);
    if (ps) {
        at = gnm_emit_reg2(at, 0x76u, 10u, ps[2], ps[3]);
        at = gnm_emit_reg2(at, 0x69u, 0x1c4u, ps[4], ps[5]);
        at = gnm_emit_reg2(at, 0x69u, 0x1b3u, ps[6], ps[7]);
        at = gnm_emit_reg(at, 0x69u, 0x1b6u, 1, &ps[8]);
        at = gnm_emit_reg(at, 0x69u, 0x1b8u, 1, &ps[9]);
        at = gnm_emit_reg(at, 0x69u, 0x203u, 1, &ps[10]);
        at = gnm_emit_reg(at, 0x69u, 0x8fu, 1, &ps[11]);
    } else {
        at = gnm_emit_reg(at, 0x69u, 0x203u, 1, NULL);
    }
    at = gnm_emit_nops(at, ps ? 11u : 32u);
    return (unsigned)(at - start);
}

static unsigned gnm_emit_vs(uint32_t *at, const uint32_t *vs)
{
    uint32_t *start = at;
    at = gnm_emit_reg2(at, 0x76u, 0x48u, vs ? vs[0] : 0u, vs ? vs[1] : 0u);
    if (vs) {
        at = gnm_emit_reg2(at, 0x76u, 0x4au, vs[2], vs[3]);
        at = gnm_emit_reg(at, 0x69u, 0x207u, 1, &vs[6]);
        at = gnm_emit_reg(at, 0x69u, 0x1b1u, 1, &vs[4]);
        at = gnm_emit_reg(at, 0x69u, 0x1c3u, 1, &vs[5]);
    }
    at = vs ? gnm_emit_nops(at, 11u) : gnm_emit_nops(at, 24u);
    return (unsigned)(at - start);
}

/* Shared body: bind stage `stage` into the guest's command buffer. */
static uint64_t gnm_set_stage_shader(unsigned stage, uint64_t cmdbuf, uint64_t size_dwords,
                                     uint64_t regs)
{
    gnm_shader_slot *slot = &g_shader[stage];
    slot->calls++;
    slot->gpu_addr = regs;
    slot->mod_reg = size_dwords;
    if (!cmdbuf || !p2_hle_guest_writable(cmdbuf, 64))
        return (uint64_t)-1;
    const uint32_t *src = regs ? (const uint32_t *)(uintptr_t)regs : NULL;
    if (src && !p2_hle_guest_pointer(regs, 32))
        src = NULL;
    uint32_t *at = (uint32_t *)(uintptr_t)cmdbuf;
    uint32_t tmp[16];
    /* The packet size is fixed per stage, so the guest's own "size in dwords" is a cap:
     * refuse rather than write past what it offered. */
    unsigned need = stage == 1 ? 29u : 40u;
    if (size_dwords && size_dwords < need)
        return (uint64_t)-1;
    if (!p2_hle_guest_writable(cmdbuf, need * 4u))
        return (uint64_t)-1;
    if (stage == 1) {
        (void)gnm_emit_vs(at, src);
    } else {
        (void)gnm_emit_ps(at, src);
    }
    (void)tmp;
    if (gnm_log() && slot->calls <= 2) {
        /* SPI_SHADER_PGM_LO carries address bits [39:8] and PGM_HI bits [47:40], so the
         * program address is (LO << 8) | (HI & 0xFF) << 40. */
        uint64_t prog = 0;
        if (src)
            prog = ((uint64_t)src[0] << 8) | ((uint64_t)(src[1] & 0xFFu) << 40);
        const uint8_t *code = prog ? p2_direct_resolve(prog, 4) : NULL;
        if (!code && prog)
            code = p2_heap_resolve_gpu(prog, 4);
        uint32_t h0 = 0, h1 = 0;
        if (code) {
            memcpy(&h0, code, 4);
            memcpy(&h1, code + 4, 4);
        }
        fprintf(stderr,
                "[gnm] sceGnmSet%sShader(cmd 0x%llx, %llu dword(s), regs %s): wrote %u dword(s); "
                "program 0x%llx %s, header %08x %08x (regs %08x %08x %08x %08x)\n",
                g_shader_stage[stage], (unsigned long long)cmdbuf,
                (unsigned long long)size_dwords, src ? "present" : "null", need,
                (unsigned long long)prog,
                code ? "resolves" : (prog ? "does not resolve" : "none"), h0, h1,
                src ? src[0] : 0u, src ? src[1] : 0u, src ? src[2] : 0u, src ? src[3] : 0u);
    }
    return 0;
}

static uint64_t h_gnm_set_ps_shader(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t d, uint64_t e,
                                    uint64_t f)
{
    (void)d; (void)e; (void)f;
    return gnm_set_stage_shader(0u, a1, a2, a3);
}

static uint64_t h_gnm_set_vs_shader(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t d, uint64_t e,
                                    uint64_t f)
{
    (void)d; (void)e; (void)f;
    return gnm_set_stage_shader(1u, a1, a2, a3);
}

static uint64_t h_gnm_set_es_shader(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t d, uint64_t e,
                                    uint64_t f)
{
    (void)d; (void)e; (void)f;
    return gnm_set_stage_shader(2u, a1, a2, a3);
}

static uint64_t h_gnm_set_hs_shader(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t d, uint64_t e,
                                    uint64_t f)
{
    (void)d; (void)e; (void)f;
    return gnm_set_stage_shader(3u, a1, a2, a3);
}

static uint64_t h_gnm_set_ls_shader(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t d, uint64_t e,
                                    uint64_t f)
{
    (void)d; (void)e; (void)f;
    return gnm_set_stage_shader(4u, a1, a2, a3);
}

static uint64_t h_gnm_set_cs_shader(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t d, uint64_t e,
                                    uint64_t f)
{
    (void)d; (void)e; (void)f;
    return gnm_set_stage_shader(5u, a1, a2, a3);
}

static uint64_t h_gnm_set_gs_shader(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t d, uint64_t e,
                                    uint64_t f)
{
    (void)d; (void)e; (void)f;
    return gnm_set_stage_shader(6u, a1, a2, a3);
}

/* Markers delimit a range of commands. The guest passes the label as a guest
 * pointer; the depth is tracked so a pop without a push is visible in the log. */
static unsigned g_marker_depth;
static unsigned long g_marker_calls;

static uint64_t h_gnm_marker(unsigned kind, uint64_t label)
{
    const char *text = NULL;
    if (label && p2_hle_guest_pointer(label, 1))
        text = (const char *)(uintptr_t)label;
    g_marker_calls++;
    if (kind == 0) {
        g_marker_depth++; /* push */
    } else if (kind == 1 && g_marker_depth) {
        g_marker_depth--; /* pop */
    }
    if (gnm_log() && g_marker_calls <= 8)
        fprintf(stderr, "[gnm] marker %s depth %u%s%s\n",
                kind == 0 ? "push" : kind == 1 ? "pop" : "set", g_marker_depth,
                text ? ": " : "", text ? text : "");
    return 0;
}

static uint64_t h_marker_set(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    return h_gnm_marker(2, a);
}

static uint64_t h_marker_push(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                              uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    return h_gnm_marker(0, a);
}

static uint64_t h_marker_pop(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    return h_gnm_marker(1, 0);
}

/* sceGnmInsertWaitFlipDone(handle, buffer): a wait the GPU would insert at this
 * point in the stream. Presentation here completes inside the submit-and-flip call
 * (p2_vo_present_flip presents, advances the flip status and wakes the queue before
 * the call returns), so there is no outstanding flip to wait for; the call succeeds
 * instead of blocking the guest on a wait that would never be signalled. */
static uint64_t h_insert_wait_flip_done(uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                                        uint64_t e, uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    return 0;
}

/* sceGnmRequestFlipAndSubmitDone(handle, buffer, mode, arg): the same two steps the
 * submit-and-flip path performs, without command buffers. */
static uint64_t h_request_flip_and_submit_done(uint64_t handle, uint64_t buf, uint64_t mode,
                                               uint64_t arg, uint64_t e, uint64_t f)
{
    (void)mode; (void)e; (void)f;
    int rc = p2_vo_present_flip(handle, (uint32_t)buf, (int64_t)arg);
    h_gnm_submit_done(0, 0, 0, 0, 0, 0);
    if (gnm_log())
        fprintf(stderr, "[gnm] sceGnmRequestFlipAndSubmitDone(port %llu, buffer %llu) -> %d\n",
                (unsigned long long)handle, (unsigned long long)buf, rc);
    return rc == 0 ? 0 : 0x80D11010ull;
}

/* sceGnmDrawInitDefaultHardwareState(buffer, size): the guest asks for the default
 * hardware state as a command buffer it then appends to. The engine builds the state
 * it needs in the packets it submits (the decoded stream carries its own
 * SET_CONTEXT_REG packets), so this records the buffer the guest offered and returns
 * success rather than writing register values nobody measured. */
static uint64_t h_draw_init_default_state(uint64_t buf, uint64_t size, uint64_t c, uint64_t d,
                                          uint64_t e, uint64_t f)
{
    (void)c; (void)d; (void)e; (void)f;
    static int logged;
    if (gnm_log() && !logged) {
        fprintf(stderr, "[gnm] sceGnmDrawInitDefaultHardwareState(buffer 0x%llx, 0x%llx byte(s)): "
                        "the engine appends its own packets at +0xbc, which is the block the "
                        "driver reserves for this call\n",
                (unsigned long long)buf, (unsigned long long)size);
        logged = 1;
    }
    /* The reference driver writes its default hardware state into the buffer and
     * returns the block size; this runtime has no register-level state to flush into
     * it yet, so it writes nothing and the guest's own packets start at the offset it
     * reserves (+0xbc, measured). Writing invented register values here would put
     * unmeasured state in the guest's own command buffer. */
    return 0;
}

/* A submission as the guest describes it: `count` draw command buffers and, when
 * it is present, `count` constant buffers. The addresses are GPU addresses and the
 * counts are DWORD counts, exactly as the reference validates them. This runtime
 * decodes none of the commands, so retiring a submission means the words were
 * checked against guest memory and nothing else; it never invents an effect.
 * Returns the total size in bytes, or -1 when the guest's own description is not
 * usable (a null list, a zero or oversized buffer). */
#define P2_GNM_MAX_DCB 16
#define P2_GNM_MAX_DCB_BYTES 0x3ffffcu

/* The longest time one submission spent inside this runtime, and which submission it was: the frame
 * path's own cost, measured where the guest waits for it. A texture decode on this thread shows up
 * here at its full size even when no flip gap is visible, because the gaps around it are the guest's
 * own; the same decode on a worker thread leaves this number at the frame's cost (bk). */
static struct {
    double ms;
    unsigned long seq;
    /* What the submission spent its time on, measured on the thread that submitted it. `decode`
     * covers every buffer of the submission (each DCB and CCB); `compose` and `atlas` are inside
     * it, so `decode - compose - atlas` is the packet walk and the register decode. `draws` is how
     * many draws the submission carried, which is what makes a per-draw cost readable. `cpu_ms` is
     * the same submission measured on the thread's own CPU clock: a wall time much larger than this
     * is time the thread was not running, which is what a decode on another thread looks like on a
     * two-core host (measured (bl)). */
    double decode_ms;
    double compose_ms;
    double atlas_ms;
    double cpu_ms;
    unsigned long draws;
} g_retire_top[3];
static unsigned long g_retire_seq;

/* How many times this runtime has written a registered flip buffer from a composed surface, and
 * which buffer the last write went to: the port's own half of "what is in the presented frame".
 * Read at the flip so a black frame can be attributed to a missing write instead of inferred. */
unsigned long p2_gnm_present_writes(void)
{
    return g_present_writes;
}

unsigned long p2_gnm_present_draws(void)
{
    return g_present_draws;
}

unsigned long p2_gnm_present_composed(void)
{
    return g_present_composed_any;
}

/* The guest's own last composed page for a flip buffer: the surface the presenter's copy
 * sampled, as `compose_try()` recorded it. The registered flip buffer itself holds the copy
 * only on the flips the copy ran into it, so a capture that wants the frame's picture has to
 * read this surface. Read-only: it returns the bytes the guest's own draws wrote. */
const void *p2_gnm_present_source(unsigned buffer, uint32_t *w, uint32_t *h)
{
    if (buffer >= 8u || !g_present_src_buf[buffer])
        return NULL;
    const uint64_t need = (uint64_t)g_present_src_w * (uint64_t)g_present_src_h * 4u;
    const uint8_t *src = xf_resolve_gcn((uint32_t)g_present_src_buf[buffer], need);
    if (!src)
        return NULL;
    if (w)
        *w = g_present_src_w;
    if (h)
        *h = g_present_src_h;
    return src;
}

/* Fills a presented buffer from the last source this runtime copied into it, when no copy has run
 * into it since the previous flip. Returns 1 when it wrote. The bytes are the guest's own: the
 * source is the surface the guest's own present draw named, and the copy is the one this pass
 * executed. Presenting it is the guest's last composed frame instead of the cleared target. */
int p2_gnm_present_repair(unsigned buffer, void *dst, unsigned w, unsigned h, unsigned pitch)
{
    if (buffer >= 8u || !dst || !w || !h || !g_present_src_buf[buffer])
        return 0;
    if (g_present_dirty_buf[buffer]) {
        g_present_dirty_buf[buffer] = 0;
        return 0;
    }
    const uint64_t need = (uint64_t)g_present_src_w * (uint64_t)g_present_src_h * 4u;
    const uint8_t *src = xf_resolve_gcn((uint32_t)g_present_src_buf[buffer], need);
    if (!src)
        return 0;
    uint8_t *out = (uint8_t *)dst;
    for (unsigned y = 0; y < h; y++) {
        const unsigned sy = (g_present_src_h == h) ? y : (unsigned)((uint64_t)y * g_present_src_h / h);
        const uint8_t *row = src + (size_t)sy * (size_t)g_present_src_w * 4u;
        if (g_present_src_w == w && pitch == w * 4u) {
            memcpy(out + (size_t)y * pitch, row, (size_t)w * 4u);
        } else {
            for (unsigned x = 0; x < w; x++) {
                const unsigned sx = (g_present_src_w == w) ? x
                                                           : (unsigned)((uint64_t)x * g_present_src_w / w);
                memcpy(out + (size_t)y * pitch + (size_t)x * 4u, row + (size_t)sx * 4u, 4u);
            }
        }
    }
    g_present_writes_buf[buffer]++;
    return 1;
}

void p2_gnm_copy_reason_report(void)
{
    if (!getenv("P2_GPU_COPY_TRACE"))
        return;
    fprintf(stderr,
            "[copy] present copies: %lu aliased (flip reads the source), %lu blended over a transparent "
            "source, %lu a different size\n",
            g_alias_hit, g_alias_blend_not_opaque, g_alias_size_mismatch);
}

void p2_gnm_present_per_buffer(unsigned long *draws, unsigned long *writes, unsigned max)
{
    const unsigned n = max < 8u ? max : 8u;
    for (unsigned k = 0; k < n; k++) {
        draws[k] = g_present_draws_buf[k];
        writes[k] = g_present_writes_buf[k];
    }
}

double p2_gnm_longest_retire_ms(unsigned long *at_seq)
{
    if (at_seq)
        *at_seq = g_retire_top[0].seq;
    return g_retire_top[0].ms;
}

unsigned p2_gnm_top_retires(double *ms, unsigned long *seq, unsigned max)
{
    const unsigned n = max < 3u ? max : 3u;
    for (unsigned k = 0; k < n; k++) {
        if (ms)
            ms[k] = g_retire_top[k].ms;
        if (seq)
            seq[k] = g_retire_top[k].seq;
    }
    return n;
}

/* The same three submissions with the split, so the frame path's cost is attributed rather than
 * named as one number: packet walk, composition and atlas decode. */
unsigned p2_gnm_top_submissions(struct p2_gnm_submission *out, unsigned max)
{
    const unsigned n = max < 3u ? max : 3u;
    for (unsigned k = 0; k < n; k++) {
        if (!out)
            break;
        out[k].ms = g_retire_top[k].ms;
        out[k].seq = g_retire_top[k].seq;
        out[k].decode_ms = g_retire_top[k].decode_ms;
        out[k].compose_ms = g_retire_top[k].compose_ms;
        out[k].atlas_ms = g_retire_top[k].atlas_ms;
        out[k].cpu_ms = g_retire_top[k].cpu_ms;
        out[k].draws = g_retire_top[k].draws;
    }
    return n;
}

/* The submitting thread's own CPU clock, for the same span as the wall clock: the difference
 * between the two is time the thread spent descheduled, not time this runtime spent working. */
static double thread_cpu_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
        return 0.0;
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

/* ---- the Vulkan backend behind the submit exports ------------------------- *
 *
 * The guest's submission names command-buffer GPU addresses and sizes. gnm_submit_buffer()
 * resolves those bytes and the backend decodes exactly them: no host-built stream and no host
 * array of vertices. Addresses inside the stream (V# base at SH 0x54, T# base in SET_RESOURCES)
 * go through gnm_gpu_resolve(), which is the same pool/heap resolution the rest of this file
 * uses. Enabled with P2_GPU_BACKEND=1 so a normal guest run (which retires about 50
 * submissions/s) keeps its measured timing; the headless canvas follows the registered scanout
 * surface (1920x1080 for this title) so the presenter can copy the flip target 1:1, falls back
 * to 320x200 when nothing is registered, and can be set with P2_GPU_BACKEND_WIDTH/HEIGHT. */
#ifdef P2_HAVE_GPU
static p2_gpu *g_gnm_gpu;
static pthread_mutex_t g_gnm_gpu_lock = PTHREAD_MUTEX_INITIALIZER;

static unsigned gnm_gpu_dim(const char *name, unsigned fallback)
{
    const char *v = getenv(name);
    if (!v || !v[0])
        return fallback;
    long n = strtol(v, NULL, 0);
    return (n > 0 && n <= 8192) ? (unsigned)n : fallback;
}

static int gnm_gpu_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("P2_GPU_BACKEND");
        on = e && e[0] && e[0] != '0';
    }
    return on;
}

/* Whether the backend created a real window (P2_GPU_WINDOW=1, which `p2boot --play` sets):
 * the window's swapchain receives each flip's named target straight from the GPU. */
static int g_gnm_gpu_windowed;

static int gnm_gpu_window_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("P2_GPU_WINDOW");
        on = e && e[0] && e[0] != '0';
    }
    return on;
}

static p2_gpu *gnm_gpu_backend(void)
{
    if (!gnm_gpu_enabled())
        return NULL;
    pthread_mutex_lock(&g_gnm_gpu_lock);
    if (!g_gnm_gpu) {
        p2_gpu_config cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.app_name = "Symphony libSceGnmDriver";
        const int windowed = gnm_gpu_window_on();
        unsigned bw = gnm_gpu_dim("P2_GPU_BACKEND_WIDTH", 0u);
        unsigned bh = gnm_gpu_dim("P2_GPU_BACKEND_HEIGHT", 0u);
        if (!bw || !bh) {
            uint32_t sw = 0, sh = 0, sp = 0;
            if (p2_vo_surface(&sw, &sh, &sp) == 0 && sw && sh) {
                if (!bw)
                    bw = sw;
                if (!bh)
                    bh = sh;
            }
            if (!bw)
                bw = windowed ? 1920u : 320u;
            if (!bh)
                bh = windowed ? 1080u : 200u;
        }
        cfg.width = bw;
        cfg.height = bh;
        cfg.headless = windowed ? 0 : 1;
        char err[256] = {0};
        g_gnm_gpu = p2_gpu_create(&cfg, err, sizeof err);
        if (!g_gnm_gpu) {
            g_gnm_gpu_windowed = 0;
            fprintf(stderr, "[gnm] Vulkan backend unavailable: %s\n",
                    err[0] ? err : "no message");
        } else {
            g_gnm_gpu_windowed = windowed;
            fprintf(stderr, "[gnm] Vulkan backend ready: %ux%u %s\n", cfg.width, cfg.height,
                    windowed ? "windowed" : "headless");
        }
    }
    pthread_mutex_unlock(&g_gnm_gpu_lock);
    return g_gnm_gpu;
}

/* The host byte range a GPU address names: the direct pools first (the guest's own 32-bit word
 * and an address widened to the pool's mapping both resolve), then the guest heap, whose blocks
 * answer by the low 32 bits the guest truncates its pointer to.
 *
 * A full 64-bit address is a pool address (the engine passes the pointer sceKernelMapDirectMemory
 * returned for shader code). It must never be truncated to 32 bits and matched against the guest
 * heap: a heap block whose low 32 bits happen to equal the pool address's low bits would answer
 * with unrelated bytes. Measured (pn): the VS trampoline at 0x6001fcffff08, 248 bytes before the
 * end of the type-3 pool, resolved to a guest-heap pointer table (or a zeroed block) when the
 * 4096-byte probe ran past the pool's mapped end, because the truncated word 0xfcffff08 matched
 * a heap block. The caller shrinks the probe length until the pool covers it (128 bytes here),
 * so returning NULL for an unresolvable 64-bit address lets the guest body be read. */
static const uint8_t *gnm_gpu_resolve(void *ctx, uint64_t gpu_addr, size_t len)
{
    (void)ctx;
    if (!len)
        return NULL;
    if (gpu_addr > 0xFFFFFFFFull)
        return p2_direct_resolve(gpu_addr, len);
    const uint8_t *p = p2_direct_resolve(gpu_addr, len);
    if (!p)
        p = p2_heap_resolve_gpu(gpu_addr, len);
    return p;
}

/* Test hook (tests/gnm_test_hooks.h): the resolver the submit path uses. */
const uint8_t *p2_gnm_resolve_for_test(uint64_t gpu_addr, size_t len)
{
    return gnm_gpu_resolve(NULL, gpu_addr, len);
}

static void gnm_gpu_submit(uint32_t gpu_addr, const uint8_t *cb, uint32_t len)
{
    p2_gpu *gpu = gnm_gpu_backend();
    if (!gpu)
        return;
    const int rc = p2_gpu_submit_resolved(gpu, cb, len, gnm_gpu_resolve, NULL);
    if (gnm_log())
        fprintf(stderr, "[gnm] Vulkan backend: buffer gpu 0x%08x (%u byte(s)) %s%s%s%s\n", gpu_addr,
                len, rc == 0 ? "recorded a draw" : "recorded no draw", rc == 0 ? "" : " (",
                rc == 0 ? "" : p2_gpu_last_error(gpu), rc == 0 ? "" : ")");
}

/* The backend context, for a host test that submits through these exports and reads the frame
 * back; NULL when P2_GPU_BACKEND is unset or no device exists. */
void *p2_gnm_gpu_context(void)
{
    return g_gnm_gpu;
}

/* One named translated target (key CB_COLOR0_BASE << 8): whether it exists and its extent,
 * and its pixels copied to the host (BGRA top-down). The presenter reads a flip buffer's
 * target through these; 0 means no such target or no backend. */
int p2_gnm_gpu_target_extent(uint64_t gpu_addr, unsigned *w, unsigned *h)
{
    p2_gpu *gpu = g_gnm_gpu;
    if (!gpu || !gpu_addr)
        return 0;
    return p2_gpu_target_extent(gpu, gpu_addr, w, h) == 0;
}

int p2_gnm_gpu_read_target(uint64_t gpu_addr, void *dst, size_t bytes, unsigned *w, unsigned *h)
{
    p2_gpu *gpu = g_gnm_gpu;
    if (!gpu || !gpu_addr || !dst)
        return 0;
    return p2_gpu_read_target(gpu, gpu_addr, dst, bytes, w, h) == 0;
}

/* Presents the named target on the player window's swapchain. Returns 1 when presented,
 * 0 when the backend is not windowed (the caller keeps its readback path), or -1 when the
 * windowed present failed this flip (the next flip retries; no CPU copy is attempted). */
int p2_gnm_gpu_present_target(uint64_t gpu_addr)
{
    pthread_mutex_lock(&g_gnm_gpu_lock);
    p2_gpu *gpu = g_gnm_gpu;
    const int windowed = g_gnm_gpu_windowed;
    pthread_mutex_unlock(&g_gnm_gpu_lock);
    if (!gpu || !windowed || !gpu_addr)
        return 0;
    return p2_gpu_present_target(gpu, gpu_addr) == 0 ? 1 : -1;
}

/* 1 when the player closed the window (close button or Escape). */
int p2_gnm_gpu_should_close(void)
{
    pthread_mutex_lock(&g_gnm_gpu_lock);
    p2_gpu *gpu = g_gnm_gpu;
    const int windowed = g_gnm_gpu_windowed;
    pthread_mutex_unlock(&g_gnm_gpu_lock);
    if (!gpu || !windowed)
        return 0;
    return p2_gpu_should_close(gpu) ? 1 : 0;
}

void p2_gnm_gpu_profile_take(p2_gnm_gpu_profile *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof *out);
    p2_gpu *gpu = g_gnm_gpu;
    if (!gpu)
        return;
    p2_gpu_profile p;
    if (p2_gpu_profile_take(gpu, &p) != 0)
        return;
    out->draws = p.draws;
    out->draw_wait_ms = p.draw_wait_ms;
    out->draw_record_ms = p.draw_record_ms;
    out->draw_submit_ms = p.draw_submit_ms;
    out->draw_fence_ms = p.draw_fence_ms;
    out->reads = p.reads;
    out->read_alloc_ms = p.read_alloc_ms;
    out->read_record_ms = p.read_record_ms;
    out->read_wait_ms = p.read_wait_ms;
    out->read_copy_ms = p.read_copy_ms;
}

void p2_gnm_gpu_shutdown(void)
{
    pthread_mutex_lock(&g_gnm_gpu_lock);
    if (g_gnm_gpu) {
        p2_gpu_destroy(g_gnm_gpu);
        g_gnm_gpu = NULL;
    }
    g_gnm_gpu_windowed = 0;
    pthread_mutex_unlock(&g_gnm_gpu_lock);
}
#else  /* !P2_HAVE_GPU */
static void gnm_gpu_submit(uint32_t gpu_addr, const uint8_t *cb, uint32_t len)
{
    (void)gpu_addr;
    (void)cb;
    (void)len;
}
void *p2_gnm_gpu_context(void)
{
    return NULL;
}
int p2_gnm_gpu_target_extent(uint64_t gpu_addr, unsigned *w, unsigned *h)
{
    (void)gpu_addr; (void)w; (void)h;
    return 0;
}
int p2_gnm_gpu_read_target(uint64_t gpu_addr, void *dst, size_t bytes, unsigned *w, unsigned *h)
{
    (void)gpu_addr; (void)dst; (void)bytes; (void)w; (void)h;
    return 0;
}
int p2_gnm_gpu_present_target(uint64_t gpu_addr)
{
    (void)gpu_addr;
    return 0;
}
int p2_gnm_gpu_should_close(void)
{
    return 0;
}
void p2_gnm_gpu_profile_take(p2_gnm_gpu_profile *out)
{
    if (out)
        memset(out, 0, sizeof *out);
}
void p2_gnm_gpu_shutdown(void) {}
#endif /* P2_HAVE_GPU */

static long gnm_retire(uint64_t count, uint64_t dcbs, uint64_t dcb_sizes, uint64_t ccbs,
                       uint64_t ccb_sizes)
{
    const double retire_t0 = xform_now_ms();
    const double retire_cpu0 = thread_cpu_ms();
    g_retire_seq++;
    if (count == 0)
        return 0;
    if (count > P2_GNM_MAX_DCB)
        return -1;
    if (!dcbs || !dcb_sizes || !p2_hle_guest_pointer(dcbs, count * 8) ||
        !p2_hle_guest_pointer(dcb_sizes, count * 4))
        return -1;
    if (ccb_sizes && !ccbs)
        return -1;
    /* One atlas slice per submission, which is one per presented frame: the decode is paced by the
     * frame this way, so it completes even in a phase where the draws that sample the texture have
     * stopped arriving (measured (bk): driving it from those draws stopped at row 199 of 1024). */
    compose_atlas_advance();
    t_retire_compose_ms = 0.0;
    t_retire_atlas_ms = 0.0;
    const unsigned long draws_before = g_xf.draws;
    const double decode_t0 = xform_now_ms();
    const uint32_t *addr = (const uint32_t *)(uintptr_t)dcbs;
    const uint32_t *size = (const uint32_t *)(uintptr_t)dcb_sizes;
    long total = 0;
    /* Only the first buffer of the first submission is logged packet by packet; every
     * buffer of every submission is resolved and counted. */
    /* The first four submissions are logged packet by packet: the two buffers of one
     * flip differ (the second carries the frame's closing packets), so one is not
     * enough to describe a frame. */
    static unsigned logged_submits;
    int first_buffer = logged_submits < 4;
    if (first_buffer)
        logged_submits++;
    /* A malformed sibling must not take the well-formed buffers' draws with it. The console answers
     * 0x80D11000 for such a submission and that answer is kept, but the buffers the guest did describe
     * are still decoded: returning here dropped every draw after the bad index without a trace, so a
     * frame could lose geometry the guest had submitted and no counter showed it (measured
     * 2026-12-14 (ll); the contract itself is in docs/MODULES.md). */
    int rejected = -1;
    /* All buffers of one guest submission share one texture-validation epoch. */
    p2_gpu *epoch_gpu = NULL;
#ifdef P2_HAVE_GPU
    epoch_gpu = gnm_gpu_backend();
    if (epoch_gpu)
        p2_gpu_begin_submission(epoch_gpu);
#endif
    for (uint64_t i = 0; i < count; i++) {
        int first_buffer_was_set = first_buffer;
        if (size[i] == 0 || size[i] > P2_GNM_MAX_DCB_BYTES) {
            if (rejected < 0) {
                rejected = (int)i;
                fprintf(stderr,
                        "[gnm] submission %llu: dcb[%llu] size %u is not a command buffer; the other "
                        "%llu buffer(s) of this submission are still decoded, and the call still "
                        "answers 0x80D11000\n",
                        (unsigned long long)g_retire_seq, (unsigned long long)i, (unsigned)size[i],
                        (unsigned long long)count);
            }
            continue;
        }
        char label[24];
        snprintf(label, sizeof(label), "dcb[%llu]", (unsigned long long)i);
        gnm_submit_buffer(addr[i], size[i], label, first_buffer);
        first_buffer = 0;
        if (ccbs && ccb_sizes && p2_hle_guest_pointer(ccbs, (i + 1) * 4) &&
            p2_hle_guest_pointer(ccb_sizes, (i + 1) * 4)) {
            const uint32_t *ca = (const uint32_t *)(uintptr_t)ccbs;
            const uint32_t *cs = (const uint32_t *)(uintptr_t)ccb_sizes;
            if (cs[i]) {
                snprintf(label, sizeof(label), "ccb[%llu]", (unsigned long long)i);
                gnm_submit_buffer(ca[i], cs[i], label, first_buffer_was_set);
            }
        }
        total += (long)size[i];
    }
    if (epoch_gpu)
        p2_gpu_end_submission(epoch_gpu);
    if (rejected >= 0)
        total = -1; /* the malformed buffer still decides the answer, as the console's contract says */
    const double decode_ms = xform_now_ms() - decode_t0;
    const double retire_cpu_ms = thread_cpu_ms() - retire_cpu0;
    {
        const double ms = xform_now_ms() - retire_t0;
        unsigned slot = 3u;
        for (unsigned k = 0; k < 3u; k++)
            if (ms > g_retire_top[k].ms) {
                slot = k;
                break;
            }
        if (slot < 3u) {
            for (unsigned k = 2u; k > slot; k--)
                g_retire_top[k] = g_retire_top[k - 1u];
            g_retire_top[slot].ms = ms;
            g_retire_top[slot].seq = g_retire_seq;
            g_retire_top[slot].decode_ms = decode_ms;
            g_retire_top[slot].compose_ms = t_retire_compose_ms;
            g_retire_top[slot].atlas_ms = t_retire_atlas_ms;
            g_retire_top[slot].cpu_ms = retire_cpu_ms;
            g_retire_top[slot].draws = g_xf.draws - draws_before;
        }
    }
    return total;
}

/* sceGnmSubmitCommandBuffers(uint32_t count, uint32_t *dcbAddr, uint32_t *dcbSize,
 *                           uint32_t *ccbAddr, uint32_t *ccbSize): a submission with
 * no flip. Nothing executes here; the call succeeds because the guest's own
 * description was usable. */
static uint64_t h_gnm_submit_command_buffers(uint64_t count, uint64_t dcbs, uint64_t dcb_sizes,
                                             uint64_t ccbs, uint64_t ccb_sizes, uint64_t f)
{
    (void)f;
    /* The submission path runs guest draws only; a guest function called from inside it has no
     * guest thread context, so `p2_hle_call_guest` refuses while this is set (2026-12-11 (dt)). */
    p2_guest_call_lock(1);
    const int retired = gnm_retire(count, dcbs, dcb_sizes, ccbs, ccb_sizes);
    p2_guest_call_lock(0);
    if (retired < 0)
        return 0x80D11000ull;
    return 0;
}

/* The screen manager of class `0x40c2f000`. The guest never constructs it: the vtable address
 * appears in no byte of the decrypted image, so no constructor is reachable by a static reference,
 * and `[gate] present` shows `mgr_state(0x50)=0` for the whole run - the start `0x402f61d0` that
 * arms it is never entered on a valid instance. The port therefore builds the instance the original
 * build holds at this point and lets the guest's own start arm it. Fields are exactly the ones the
 * start's prologue reads: `+0x00` the class vtable, `+0x10` the app's realm (the object whose
 * `0x402df5d0` lookup resolves a scene type), and the rest zero, which is the state `0x402f61d0`
 * writes before it arms the instance (2026-12-11 (du)).
 *
 * The realm is found, not guessed: `0x402df5d0(realm, type)` needs a realm that resolves a scene
 * type, and only the object holding it answers. The app's own controller (vtable `0x40c37300`,
 * printed by `[gate] present ctl`) keeps it at `+0x10`, so the scan matches that live object by its
 * vtable and reads the field - the same registry-predicate rule the port uses elsewhere. */
#define P2_APP_GLOBAL 0x40ca8330ull
#define P2_APP_CTL_VT 0x40c37300ull
#define P2_CLASS_VT 0x40c2f000ull
#define P2_SCENE_TYPE 0x40c3cfb8ull
#define P2_MANAGER_START 0x402f61d0ull

/* True when [a, a+n) lies inside one readable mapping: the gate probe reads guest structures whose
 * fields are only valid when the guest has filled them, so a read is guarded by the map, not by hope. */
static int front_mapped(uint64_t a, uint64_t n);

/* The boot harness's object write watch (`src/boot/boot.c`). A store into a watched page reports the
 * guest PC that made it. Used here to name the writer of the state-5 name holder's `+0x19`. */
extern void p2_watch_write_obj(uintptr_t addr, uint64_t len);

/* The image's own memory reader for `p2_rtti_class_name()`: an address is readable when the
 * mapping layer says its whole span is. Read-only. */
static int gnm_rtti_read(void *ctx, uint64_t addr, void *dst, size_t n)
{
    (void)ctx;
    if (n && !front_mapped(addr, n))
        return 0;
    memcpy(dst, (const void *)(uintptr_t)addr, n);
    return 1;
}

static int front_mapped(uint64_t a, uint64_t n)
{
    return p2_mem_readable(a, n);
}

static uint64_t front_manager_realm(void)
{
    uint64_t realm = 0;
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps)
        return 0;
    char line[512];
    while (fgets(line, sizeof(line), maps) && !realm) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3)
            continue;
        if (perms[0] != 'r' || perms[1] != 'w')
            continue;
        if (hi <= 0x10000ull)
            continue;
        for (unsigned long long a = lo; a + 16 <= hi; a += 8) {
            const uint64_t vt = *(volatile uint64_t *)(uintptr_t)a;
            if (vt != P2_APP_CTL_VT)
                continue;
            const uint64_t cand = *(volatile uint64_t *)(uintptr_t)(a + 0x10);
            if (cand && cand >= 0x10000ull) {
                realm = cand;
                break;
            }
        }
    }
    fclose(maps);
    return realm;
}

/* Builds the manager instance and enters the guest's own start on it. Called once, from the guest's
 * own submission thread (the flip import runs on the guest thread with its own stack), never from
 * inside the retired submission, so the call has the guest thread's context. */

/* One-line gate-term watch, independent of the manager start's `done` cache: the load completes long
 * after that start has resolved, and `p1` only becomes true then (`record == app`, measured), so the
 * terms have to be re-read afterwards. Throttled to once a second; every value is a plain guest read,
 * and the two calls (`p3`'s slot, `p5`'s lookup + `0x402ac130`) only run when `p2` says the module begin
 * has run (2026-12-11 (eh)). */
static void front_gate_terms_watch(void)
{
    static int on = -1;
    static double next_ms;
    static int last = -1;
    static unsigned calls;
    if (on < 0) {
        const char *e = getenv("P2_GATE_TERMS");
        on = e && *e && *e != '0';
    }
    if (!on)
        return;
    calls++;
    const double now = (double)clock() * 1000.0 / (double)CLOCKS_PER_SEC;
    /* The fields are read on every call (cheap plain loads); the object-graph search behind them is what
     * costs, so the module pointer is cached and rescanned at most twice a second. The first version of this
     * watch throttled the whole body to 100 ms and missed the interval where `p1` and `p3` can hold together
     * (2026-12-11 (ej)). */
    const uint64_t app = *(volatile uint64_t *)(uintptr_t)P2_APP_GLOBAL;
    if (!app || !front_mapped(app + 0xb8e, 1))
        return;
    /* The first instance found is the one the gate is called on (measured in (ee) from `rdi`), and it is
     * the only one this probe touches: scanning several and calling their slots crashed the load thread
     * (2026-12-11 (ei): exit 139, address 0x7f135c1d0000, `where: p2_import_call`). */
    static uint64_t cached;
    static double rescan_ms;
    uint64_t module = 0;
    /* The cache is used for as long as the object it points at is still the module: a pointer, a
     * mapping check and one word. The old form also required `now < rescan_ms`, so the 500 ms timer
     * forced a full walk of `/proc/self/maps` and an 8-byte-stride scan of every writable region every
     * half second, for the whole run, to re-find an object it had already found. That sweep is the
     * per-frame cost removed in this pass; the rescan still happens when the word stops matching, so a
     * guest that retires its module object is still noticed. */
    if (cached && front_mapped(cached, 0x40) &&
        *(volatile uint64_t *)(uintptr_t)cached == 0x40c2ef80ull) {
        module = cached;
    } else if (now >= rescan_ms) {
    FILE *maps = fopen("/proc/self/maps", "r");
    char line[512];
    while (maps && fgets(line, sizeof(line), maps) && !module) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3)
            continue;
        if (perms[0] != 'r' || perms[1] != 'w')
            continue;
        for (unsigned long long a2 = lo; a2 + 0x228 <= hi; a2 += 8) {
            if (*(volatile uint64_t *)(uintptr_t)a2 != 0x40c2fd70ull)
                continue;
            if (*(volatile unsigned int *)(uintptr_t)(a2 + 0x220) > 7u)
                continue;
            const uint64_t m = *(volatile uint64_t *)(uintptr_t)(a2 + 0x80);
            if (!m || !front_mapped(m, 0x40))
                continue;
            if (*(volatile uint64_t *)(uintptr_t)m != 0x40c2ef80ull)
                continue;
            module = m;
            break;
        }
    }
    if (maps)
        fclose(maps);
    cached = module;
    rescan_ms = now + 500.0;
    }
    if (!module)
        return;
    (void)next_ms;
    /* The gate's own p1, read from the address it reads: `0x402ece7d mov 0x10(%r14),%rdi;
     * 0x402ece88 call 0x402df5d0(.., 0x40c1f090); 0x402ece90 call 0x40178c60` and
     * `0x40178c60: mov 0x6ee(%rdi),%al; ret`. The base is the *lookup result*, not the app object, and the
     * two are not the same during the loading screen (2026-12-11 (ek)). */
    uint64_t rec1 = 0;
    if (front_mapped(module + 0x10, 8)) {
        const uint64_t o10 = *(volatile uint64_t *)(uintptr_t)(module + 0x10);
        if (o10 && front_mapped(o10, 8))
            rec1 = p2_hle_call_guest(0x402df5d0ull, o10, 0x40c1f090ull);
    }
    const int p1 = (rec1 && front_mapped(rec1 + 0x6ee, 1))
                       ? (*(volatile unsigned char *)(uintptr_t)(rec1 + 0x6ee) ? 1 : 0)
                       : -1;
    const int p4 = *(volatile unsigned char *)(uintptr_t)(app + 0xb8e) == 0 ? 1 : 0;
    const int p2 = front_mapped(module + 0x3c, 1)
                       ? (*(volatile unsigned char *)(uintptr_t)(module + 0x3c) ? 1 : 0)
                       : -1;
    int p3 = 0, p5 = 0;
    uint64_t slot = 0, ifc = 0;
    if (p2 == 1) {
        /* Both fields belong to the instance, so a mapping guard is required: a stale instance's value
         * must not become a call target (2026-12-11 (ei)). */
        const uint64_t o30 = front_mapped(module + 0x30, 8)
                                 ? *(volatile uint64_t *)(uintptr_t)(module + 0x30)
                                 : 0;
        if (o30 && front_mapped(o30 + 8, 8)) {
            ifc = *(volatile uint64_t *)(uintptr_t)(o30 + 8);
            if (ifc && front_mapped(ifc, 8)) {
                const uint64_t vt = *(volatile uint64_t *)(uintptr_t)ifc;
                if (vt && front_mapped(vt + 0x40, 8))
                    slot = *(volatile uint64_t *)(uintptr_t)(vt + 0x40);
                if (slot >= 0x40000000ull && slot < 0x41000000ull)
                    p3 = p2_hle_call_guest(slot, ifc, 0) ? 1 : 0;
            }
        }
        const uint64_t o28 = front_mapped(module + 0x28, 8)
                                 ? *(volatile uint64_t *)(uintptr_t)(module + 0x28)
                                 : 0;
        if (o28 && front_mapped(o28, 8)) {
            const uint64_t rec5 = p2_hle_call_guest(0x402df5d0ull, o28, 0x40c19318ull);
            if (rec5)
                p5 = p2_hle_call_guest(0x402ac130ull, rec5, 0) ? 1 : 0;
        }
    }
    /* `P2_ROUTER_WALK=1`: name the object the gate's p5 lookup returns and its fields. This is the same
     * value the screen report prints as `[ctl+0x60]` (`ctl60 == R` in one `[gate] present switch+0x80` line),
     * so it answers what the base of that field really is without any memory scan. A full reverse scan for
     * the router was tried and reverted: it stalls the run and two of three attempts ended in
     * `SIGSEGV` inside `p2_import_call` (2026-12-11 (el)). */
    {
        static int rw = -1;
        static unsigned walks;
        if (rw < 0) {
            const char *e = getenv("P2_ROUTER_WALK");
            rw = e && *e && *e != '0';
        }
        if (rw && walks < 3u && p2 == 1) {
            walks++;
            const uint64_t mod28 = front_mapped(module + 0x28, 8)
                                       ? *(volatile uint64_t *)(uintptr_t)(module + 0x28)
                                       : 0;
            const uint64_t r5 = (mod28 && front_mapped(mod28, 8))
                                    ? p2_hle_call_guest(0x402df5d0ull, mod28, 0x40c19318ull)
                                    : 0;
            fprintf(stderr,
                    "[route] R=0x%llx [0x0]=0x%llx +0x88=%d +0xd0=0x%llx (lookup of [module+0x28] for "
                    "0x40c19318; the screen report prints this same address as [ctl+0x60])\n",
                    (unsigned long long)r5,
                    (unsigned long long)(r5 ? *(volatile uint64_t *)(uintptr_t)r5 : 0),
                    (r5 && front_mapped(r5 + 0x88, 1))
                        ? (int)*(volatile unsigned char *)(uintptr_t)(r5 + 0x88)
                        : -1,
                    (unsigned long long)(r5 && front_mapped(r5 + 0xd0, 8)
                                             ? *(volatile uint64_t *)(uintptr_t)(r5 + 0xd0)
                                             : 0));
        }
    }
    const int v = p1 | (p2 << 5) | (p3 << 10) | (p4 << 15) | (p5 << 20);
    if (v == last)
        return;
    last = v;
    fprintf(stderr,
            "[frontmgr] watch: module 0x%llx p1=%d p2=%d p3=%d p4=%d p5=%d slot=0x%llx ifc=0x%llx "
            "gate=%d p1_addr=0x%llx app_6ee=%d 0x3c=%d 0x30=0x%llx 0x28=0x%llx n=%u\n",
            (unsigned long long)module, p1, p2, p3, p4, p5, (unsigned long long)slot,
            (unsigned long long)ifc, (p1 && p2 && (p3 || p4) && p5) ? 1 : 0,
            (unsigned long long)(rec1 ? rec1 + 0x6ee : 0),
            front_mapped(app + 0x6ee, 1)
                ? (int)*(volatile unsigned char *)(uintptr_t)(app + 0x6ee)
                : -1,
            front_mapped(module + 0x3c, 1) ? (int)*(volatile unsigned char *)(uintptr_t)(module + 0x3c) : -1,
            (unsigned long long)(front_mapped(module + 0x30, 8)
                                     ? *(volatile uint64_t *)(uintptr_t)(module + 0x30)
                                     : 0),
            (unsigned long long)(front_mapped(module + 0x28, 8)
                                     ? *(volatile uint64_t *)(uintptr_t)(module + 0x28)
                                     : 0),
            calls);
}

/* The module the screen switch gates on, published by `front_manager_start()` so the lifecycle step
 * below can reach it on the flip path. */
static uint64_t g_front_switch, g_front_module, g_front_app;
static int g_front_begin_state; /* 0 = not called yet, 1 = begin called, 2 = finished or off */

/* What the switch is waiting for, read on the live objects every flip (2026-12-13 (ma)). Called from
 * the submit path, because the gate's terms only settle after the load has finished and the module has
 * begun, both long after the one-shot `front_manager_start()`. The gate is the guest's own
 * `0x402ece70(module)` - its answer is the switch's answer - so it is called rather than re-derived.
 * The five terms are printed when they move, so a run reads "which field is still zero". */
/* Pins or unpins every thread of this process. The page watch lets a store that is *outside* the
 * watched span through with a one-instruction window, and during that window another guest thread can
 * write the watched field without faulting - which is exactly how a store escapes a page watch (measured
 * 2026-12-13 (jm): the value cleared with the page protected and no store reported). With every thread on
 * one CPU that window can only be used by the instruction being stepped, so the field's own store faults.
 * `one` = pin to CPU 0, `!one` = allow every CPU again. Used only by the opt-in driver probe. */
/* The kernel's own view of one page's write permission, read from /proc/self/maps: 'w' when the page
 * is writable, '-' when it is read-only, '?' when the page is not listed. The page watch protects a page,
 * so a store cannot fault there; if the field still changes, the question is whether something in the port
 * put the page back to read/write, which this answers. */
/* Hardware write breakpoints on one guest word, one per thread of the process. The page watch cannot
 * see a store that lands while its own one-instruction pass-through has the page read/write (measured
 * 2026-12-13 (jm)/(jn): the field cleared with the page's kernel permission 'w' and no fault), and a
 * hardware breakpoint has no page granularity and no blind window. Each thread gets its own event, so a
 * counter that rises names the thread that stored; `perf_event_paranoid=2` allows per-thread events but
 * not CPU-wide ones, which is why this is per thread. Read-only: it never writes guest memory. */
#define P2_HW_MAX 96
static struct {
    pid_t tid;
    int fd;
    unsigned long long last;
    void *ring;    /* the sample ring, so a write reports the instruction that performed it */
    size_t ring_sz;
} g_hw[P2_HW_MAX];
static int g_hw_n;

static uint64_t g_hw_target; /* the address the breakpoint was armed on */
static int front_hw_arm(uintptr_t addr, uint64_t len, int bp_type)
{
    g_hw_n = 0;
    DIR *d = opendir("/proc/self/task");
    if (!d)
        return 0;
    struct dirent *e;
    while ((e = readdir(d)) && g_hw_n < P2_HW_MAX) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;
        const pid_t tid = (pid_t)atoi(e->d_name);
        struct perf_event_attr a;
        memset(&a, 0, sizeof(a));
        a.type = PERF_TYPE_BREAKPOINT;
        a.size = sizeof(a);
        a.bp_type = (uint32_t)bp_type; /* 2 = write, 4 = execute */
        a.bp_addr = addr;
        a.bp_len = len;
        a.disabled = 0;
        a.exclude_kernel = 1;
        a.exclude_hv = 1;
        /* One sample per write, carrying the instruction pointer that performed it. */
        a.sample_period = 1;
        /* IP plus the registers needed to name the caller: AX, BX, SI, BP, SP (bit order follows
         * PERF_REG_X86_*). The guest stack is this process's own memory, so [rsp] and the frame chain
         * can be read directly at the sample. */
        /* IP plus the registers needed to name the caller: AX, BX, SI, BP, SP (bit order follows
         * PERF_REG_X86_*). The return address of 0x403b01f0 sits at [rbp+8], because the prologue
         * `push %rbp; mov %rsp,%rbp` makes rbp the frame pointer. Reading [rsp] instead returned
         * 0x100000000, and reading an unmapped guest stack address crashed the probe (exit 139,
         * 2026-12-13 (jo)), so every read is guarded by `front_mapped`. */
        a.sample_type = PERF_SAMPLE_IP | PERF_SAMPLE_REGS_USER;
        a.sample_regs_user = 0xFFull; /* AX, BX, CX, DX, SI, DI, BP, SP in that order */
        a.wakeup_events = 1;
        const int fd = (int)syscall(SYS_perf_event_open, &a, tid, -1, -1, 0);
        if (fd < 0)
            continue;
        const size_t rs = 9u * 4096u;
        void *ring = mmap(NULL, rs, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        g_hw[g_hw_n].tid = tid;
        g_hw[g_hw_n].fd = fd;
        g_hw[g_hw_n].last = 0;
        g_hw[g_hw_n].ring = ring == MAP_FAILED ? NULL : ring;
        g_hw[g_hw_n].ring_sz = ring == MAP_FAILED ? 0 : rs;
        g_hw_n++;
    }
    closedir(d);
    return g_hw_n;
}

/* Reads every thread's counter and reports the ones that moved, with the field's value at that submit. */
static void front_hw_poll(uint64_t field)
{
    for (int i = 0; i < g_hw_n; i++) {
        unsigned long long c = 0;
        if (read(g_hw[i].fd, &c, sizeof(c)) != (ssize_t)sizeof(c))
            continue;
        if (c != g_hw[i].last) {
            /* Walk the ring for the sample that carries the writer's IP. */
            if (g_hw[i].ring) {
                struct perf_event_mmap_page *mh = g_hw[i].ring;
                const char *data = (const char *)g_hw[i].ring + 4096u;
                const unsigned long long ds = g_hw[i].ring_sz - 4096u;
                unsigned long long head = mh->data_head;
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                unsigned long long tail = mh->data_tail;
                while (tail < head) {
                    const unsigned long long off = tail % ds;
                    struct {
                        struct perf_event_header h;
                        uint64_t ip;
                        uint64_t abi;
                        uint64_t reg[8];
                    } rec;
                    memset(&rec, 0, sizeof(rec));
                    const unsigned long long take = sizeof(rec.h) + sizeof(rec.ip) + sizeof(rec.abi) +
                                                    8u * sizeof(uint64_t);
                    for (unsigned long long k = 0; k < take; k++)
                        ((unsigned char *)&rec)[k] = data[(off + k) % ds];
                    if (rec.h.type == PERF_RECORD_SAMPLE) {
                        const uint64_t ip = rec.ip;
                        const uint64_t rax = rec.reg[0], rbx = rec.reg[1], rcx = rec.reg[2];
                        const uint64_t rdx = rec.reg[3], rsi = rec.reg[4], rdi = rec.reg[5];
                        const uint64_t rbp = rec.reg[6], rsp = rec.reg[7];
                        const uint64_t site = p2_hw_store_site(ip, ip == 0x403b0203ull ? 4u : 0u);
                        fprintf(stderr,
                                "[driverfield] sample RIP 0x%llx%s, rax 0x%llx rbx 0x%llx rcx 0x%llx "
                                "rdx 0x%llx rsi 0x%llx rdi 0x%llx rbp 0x%llx rsp 0x%llx\n",
                                (unsigned long long)ip, p2_hw_is_guest(ip) ? " (guest image)" : " (port)",
                                (unsigned long long)rax, (unsigned long long)rbx, (unsigned long long)rcx,
                                (unsigned long long)rdx, (unsigned long long)rsi, (unsigned long long)rdi,
                                (unsigned long long)rbp, (unsigned long long)rsp);
                        if (site)
                            fprintf(stderr, "[driverfield]   (the store instruction is 0x403b01ff)\n");
                        /* Return addresses are the only stack words that point into the image. */
                        for (int d = -4; d < 20; d++) {
                            const uint64_t a = rsp + (uint64_t)(int64_t)d * 8;
                            if (!front_mapped(a, 8))
                                continue;
                            const uint64_t v = *(volatile uint64_t *)(uintptr_t)a;
                            if (!p2_hw_is_guest(v))
                                continue;
                            fprintf(stderr, "[driverfield]   [rsp%+d] = 0x%llx\n", d * 8,
                                    (unsigned long long)v);
                        }
                    }
                    if (!rec.h.size)
                        break;
                    tail += rec.h.size;
                }
                mh->data_tail = tail;
            }
            fprintf(stderr, "[driverfield] hardware write on +0x38 by thread %d (count %llu -> %llu), "
                            "field 0x%llx\n",
                    (int)g_hw[i].tid, g_hw[i].last, c, (unsigned long long)field);
            g_hw[i].last = c;
        }
    }
}

static void front_hw_disarm(void)
{
    for (int i = 0; i < g_hw_n; i++) {
        close(g_hw[i].fd);
        if (g_hw[i].ring)
            munmap(g_hw[i].ring, g_hw[i].ring_sz);
        g_hw[i].ring = NULL;
        g_hw[i].fd = -1;
    }
    g_hw_n = 0;
}

static char front_page_perm(uintptr_t addr)
{
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f)
        return '?';
    char line[512];
    char perm = '?';
    while (fgets(line, sizeof(line), f)) {
        unsigned long lo = 0, hi = 0;
        char p[5] = {0};
        if (sscanf(line, "%lx-%lx %4s", &lo, &hi, p) != 3)
            continue;
        if (addr >= lo && addr < hi) {
            perm = (p[1] == 'w') ? 'w' : '-';
            break;
        }
    }
    fclose(f);
    return perm;
}

static int front_pin_threads(int one)
{
    unsigned long mask[16];
    memset(mask, 0, sizeof(mask));
    if (one)
        mask[0] = 1ul;
    else
        memset(mask, 0xff, sizeof(mask));
    DIR *d = opendir("/proc/self/task");
    if (!d)
        return 0;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;
        const pid_t tid = (pid_t)atoi(e->d_name);
        if (syscall(SYS_sched_setaffinity, tid, sizeof(mask), mask) == 0)
            n++;
    }
    closedir(d);
    return n;
}

static void front_switch_watch(void)
{
    /* Watch the word that installs the profile driver (`[0x40d1d5a8]+0x40`) from the first submit on,
     * chained to the driver's own `+0x38`: the store that publishes the driver then arms the watch on
     * the record field by itself, so the app's own setter at `0x403b01f0`/`0x403b01ff` is caught even
     * when it runs in the same guest call that creates the object (measured 2026-12-13 (hi): an
     * un-chained watch armed after the driver existed saw no store at all). Both watches report the
     * guest instruction and the value that was written. Read-only. */
    {
        /* Off unless asked for: the watches protect a live engine page and single-step the stores into
         * the watched word, which costs guest time (measured 2026-12-13 (iq): 23.2 flips/s with them on
         * against 55+ without). A default run arms nothing. */
        static int dw = -1;
        if (dw < 0) {
            const char *e = getenv("P2_DRIVER_WATCH");
            dw = e && *e && *e != '0';
        }
        const uint64_t s0 = dw ? *(volatile uint64_t *)(uintptr_t)0x40d1d5a8ull : 0;
        static int armed_ptr, armed_rec;
        if (s0 && front_mapped(s0 + 0x40, 8)) {
            const uint64_t m0 = *(volatile uint64_t *)(uintptr_t)(s0 + 0x40);
            if (!armed_ptr) {
                const unsigned a = p2_watch_write_range_chain(
                    ((uintptr_t)s0 + 0x40) & ~(uintptr_t)7, 8, "driver-ptr", 0x38);
                static int told;
                if (!told++)
                    fprintf(stderr, "[writewatch] driver-ptr arm attempt s0=0x%llx driver=0x%llx -> %u\n",
                            (unsigned long long)s0, (unsigned long long)m0, a);
                if (a)
                    armed_ptr = 1;
            }
            /* The record word is not trapped from flip 1: trapping it there costs the whole run
             * (measured 2026-12-13 (is), 0.0 flips/s), and the store that matters fires once at the
             * load-start edge. The flip-window arm below traps exactly that window instead. */
            (void)armed_rec;
            (void)m0;
        }
    }
    /* Cheap, watch-free history of the one field that decides the pump: read `[driver+0x38]` every
     * flip and print only when it changes, with the flip index. Unlike the write watch this costs one
     * load and cannot be blinded by a writable page, so it says exactly when the value the port wrote
     * stops being there (measured 2026-12-13 (is): the watch could not report the clearing store). */
    {
        static unsigned long n;
        static uint64_t last;
        static int have;
        n++;
        const uint64_t s1 = *(volatile uint64_t *)(uintptr_t)0x40d1d5a8ull;
        const uint64_t drv = s1 && front_mapped(s1 + 0x40, 8)
                                 ? *(volatile uint64_t *)(uintptr_t)(s1 + 0x40)
                                 : 0;
        const uint64_t f = drv && front_mapped(drv + 0x38, 8)
                               ? *(volatile uint64_t *)(uintptr_t)(drv + 0x38)
                               : 0;
        if (!have || f != last) {
            const uint64_t vt = drv && front_mapped(drv, 8)
                                    ? *(volatile uint64_t *)(uintptr_t)drv
                                    : 0;
            fprintf(stderr, "[driverfield] flip %lu driver 0x%llx vt 0x%llx +0x38 0x%llx%s\n", n,
                    (unsigned long long)drv, (unsigned long long)vt, (unsigned long long)f,
                    have ? "" : " (first read)");
            have = 1;
            last = f;
        }
        /* Bounded trap of the store that clears the field. The watch re-protects the page after every
         * store, which starves a live run (0.0 flips/s, pass (is)), so it is armed only for the window
         * the poll dates the clear to (flip 390-400, the load-start edge, pass (jl)) and disarmed at
         * 400. Opt-in with P2_DRIVER_WATCH=1, like the other driver watches. */
        static int dw2 = -1;
        if (dw2 < 0) {
            const char *e = getenv("P2_DRIVER_WATCH");
            dw2 = e && *e && *e != '0';
        }
        static int win; /* 0 not yet, 1 armed, 2 disarmed */
        if (win == 1 && drv) {
            /* Read the field, then the kernel's permission for its page, then take the page back to
             * read-only. A value that changed while the permission was '-' was written without a fault,
             * which is the only way this measurement can look: the window's pass-through leaves the page
             * read/write until its trap, and a second thread faulting in that window overwrites the
             * pending step. Re-protecting every flip keeps the window from staying open. */
            static uint64_t lastv;
            static char lastperm;
            const uintptr_t page = ((uintptr_t)drv + 0x38) & ~(uintptr_t)0xfff;
            const char perm = front_page_perm(page);
            if (f != lastv || perm != lastperm) {
                fprintf(stderr,
                        "[driverfield] watched page 0x%llx perm '%c' before re-protect, +0x38 0x%llx, "
                        "flip %lu\n",
                        (unsigned long long)page, perm, (unsigned long long)f, n);
                lastperm = perm;
            }
            lastv = f;
            front_hw_poll(f);
            if (perm != '-')
                mprotect((void *)page, 4096, PROT_READ);
        }

        if (dw2 && drv && !win && n >= 370 &&
            p2_watch_write_repeat((uintptr_t)drv & ~(uintptr_t)0xfff, 4096,
                                  "driver-page-window")) {
            win = 1;
            const int pinned = front_pin_threads(1);
            /* The setter ends in `jmp *%rcx` (`0x403b0232`) with rcx = [[[0x40d1d5a8]+0x900]+0x8]->slot 8:
             * 0x40447c50 is `mov 0x8(%rdi),%rax; ret`, so the notification object is
             * `[[singleton+0x900]+0x8]` and its vtable's slot 0x8 is the entry the tail call enters. Read
             * that address from the guest's own memory (read-only) and break there: because the call is a
             * tail call, the notification's own [rsp] is the return address into whoever called the setter,
             * which the setter's own frame could not give. */
            uint64_t notif = 0;
            {
                const uint64_t sg = *(volatile uint64_t *)(uintptr_t)0x40d1d5a8ull;
                const uint64_t h = (sg && front_mapped(sg + 0x900, 8))
                                       ? *(volatile uint64_t *)(uintptr_t)(sg + 0x900)
                                       : 0;
                const uint64_t o = (h && front_mapped(h + 8, 8))
                                       ? *(volatile uint64_t *)(uintptr_t)(h + 8)
                                       : 0;
                const uint64_t vt = (o && front_mapped(o, 8)) ? *(volatile uint64_t *)(uintptr_t)o : 0;
                notif = (vt && front_mapped(vt + 8, 8)) ? *(volatile uint64_t *)(uintptr_t)(vt + 8) : 0;
            }
            fprintf(stderr,
                    "[driverfield] notification target [[[0x40d1d5a8]+0x900]+0x8]->slot8 = 0x%llx%s\n",
                    (unsigned long long)notif, p2_hw_is_guest(notif) ? " (guest image)" : " (port)");
            g_hw_target = notif;
            const int hw = notif ? front_hw_arm((uintptr_t)notif, 1, 4) : 0;
            fprintf(stderr, "[driverfield] window armed at flip %lu on 0x%llx +0x38 (value 0x%llx), "
                            "%d thread(s) pinned to one CPU, %d hardware write breakpoint(s)\n",
                    n, (unsigned long long)drv, (unsigned long long)f, pinned, hw);
        }
        if (dw2 && win == 1 && n >= 430) {
            win = 2;
            front_hw_poll(f);
            front_hw_disarm();
            p2_watch_write_range_stop();
            const int unpinned = front_pin_threads(0);
            fprintf(stderr, "[driverfield] window disarmed at flip %lu; +0x38 0x%llx, %d thread(s) "
                            "released to all CPUs\n",
                    n, (unsigned long long)f, unpinned);
        }
    }
    if (!g_front_switch || !g_front_module)
        return;
    const uint64_t sw = g_front_switch, module = g_front_module;
    if (!front_mapped(sw + 0x88, 8) || !front_mapped(module + 0x40, 0x40))
        return;
    const unsigned st = front_mapped(sw + 0x220, 4)
                            ? *(volatile unsigned int *)(uintptr_t)(sw + 0x220)
                            : 0xFFFFFFFFu;
    /* Pure reads. The gate `0x402ece70` is *not* called from here: its body dereferences
     * `[module+0x30]+0x8` without a null test, so once the guest detaches that field the call faults
     * at `0x402ecea6` (measured 2026-12-13 (ma), exit 139). Both terms are single bytes and are read
     * where the gate reads them: `p1` through the app global (`0x40178c60` is `[record+0x6ee]`, and the
     * record the gate resolves is the app itself, measured), `p2` from the module. */
    const uint64_t app = *(volatile uint64_t *)(uintptr_t)0x40ca8330ull;
    const int t_p1 = (app && front_mapped(app + 0x6ee, 1))
                         ? (int)*(volatile unsigned char *)(uintptr_t)(app + 0x6ee)
                         : -1;
    const int t_p2 = front_mapped(module + 0x3c, 1) ? (int)*(volatile unsigned char *)(uintptr_t)(module + 0x3c) : -1;
    const uint64_t o88 = *(volatile uint64_t *)(uintptr_t)(sw + 0x88);
    const int f1c = (o88 && front_mapped(o88 + 0x1c, 4)) ? *(volatile int *)(uintptr_t)(o88 + 0x1c) : -1;
    /* State 1 (`0x40300108`) decides the next state from `[switch+0x90]+0x48`: 7 stays, 2 goes to
     * state 3, 3 to 4, 1 to 5, 6 to 6 (`0x40300120`-`0x40300210`). Read it beside the state so the
     * next wait is named by the field the guest itself tests. */
    /* Once, when the switch first reaches a state above 0: the App's own message pump runs only when the
     * scene manager's current scene exists and that scene's `Sexy::OrbisProfileData` answers 1 from its
     * vtable slot 0xc0 (`0x40849c40`: bit 0 of `+0xb0`). The App update asks in this order: `0x40003026`
     * singleton `0x40d1d5a8` -> `[+0x40]` -> vtable slot 0x70 (the current scene, kept in r14) ->
     * `0x400030c0 test %r14,%r14; je 0x40003253` (no scene: the pump is skipped) -> `0x40003102
     * mov 0x58(%r14),%rdi` (the scene's profile object) -> `0x40003109 call *0xc0(%rax)` -> `0x40003111
     * je 0x40003253`. The pump itself is `0x40014030`, which is never reached in this run. Read-only. */
    if (st != 0 && st < 0x100u) {
        /* Print whenever the driver's own field changes, not once: the port and the guest both write
         * that word, and a one-shot line can show a value from before either write (measured
         * 2026-12-13 (io): the one-shot read 0 before the port's own key write was reported). */
        static uint64_t pump_last;
        static int pump_have;
        {
            const uint64_t now_field = front_mapped(sw + 0x88, 8) ? 0ull : 0ull;
            (void)now_field;
        }
        {
            const uint64_t s1 = *(volatile uint64_t *)(uintptr_t)0x40d1d5a8ull;
            const uint64_t m1 = s1 && front_mapped(s1 + 0x40, 8)
                                    ? *(volatile uint64_t *)(uintptr_t)(s1 + 0x40)
                                    : 0;
            const uint64_t v1 = m1 && front_mapped(m1 + 0x38, 8)
                                    ? *(volatile uint64_t *)(uintptr_t)(m1 + 0x38)
                                    : 0;
            if (pump_have && v1 == pump_last)
                goto pump_skip;
            pump_have = 1;
            pump_last = v1;
        }
        {
            const uint64_t single = *(volatile uint64_t *)(uintptr_t)0x40d1d5a8ull;
            const uint64_t mgr = single && front_mapped(single + 0x40, 8)
                                     ? *(volatile uint64_t *)(uintptr_t)(single + 0x40)
                                     : 0;
            const uint64_t mvt = mgr && front_mapped(mgr, 8)
                                     ? *(volatile uint64_t *)(uintptr_t)mgr
                                     : 0;
            const uint64_t slot70 = mvt && front_mapped(mvt + 0x70, 8)
                                        ? *(volatile uint64_t *)(uintptr_t)(mvt + 0x70)
                                        : 0;
            /* The scene the App update would hold in r14: the slot's own return value. It is not called
             * here; the slot address is what the update jumps to, and the port reads the chain only. */
            /* `0x403afda0` (the manager's scene getter) is `mov 0x38(%rdi),%rax; ret`, so the current
             * scene is a plain field of the manager and can be read without calling anything. */
            const uint64_t scene = mgr && front_mapped(mgr + 0x38, 8)
                                       ? *(volatile uint64_t *)(uintptr_t)(mgr + 0x38)
                                       : 0;
            const uint64_t prof = scene && front_mapped(scene + 0x58, 8)
                                      ? *(volatile uint64_t *)(uintptr_t)(scene + 0x58)
                                      : 0;
            const unsigned b0 = prof && front_mapped(prof + 0xb0, 1)
                                    ? *(volatile unsigned char *)(uintptr_t)(prof + 0xb0)
                                    : 0;
            /* The manager's own class and slot table: the push that would fill `+0x38` is one of its
             * methods, so the class is named and its table printed instead of guessing which function
             * stores the field. Read-only, once. */
            if (mvt && front_mapped(mvt, 8)) {
                uint64_t ti = 0;
                char nm[96];
                if (!p2_rtti_class_name(gnm_rtti_read, NULL, mvt, &ti, nm, sizeof(nm)))
                    snprintf(nm, sizeof(nm), "?");
                fprintf(stderr, "[mgrvt] mgr=0x%llx vtable=0x%llx rtti=0x%llx name \"%s\"\n",
                        (unsigned long long)mgr, (unsigned long long)mvt, (unsigned long long)ti, nm);
                for (unsigned slot = 0; slot < 0x30; slot++) {
                    const uint64_t at = mvt + (uint64_t)slot * 8;
                    if (!front_mapped(at, 8))
                        break;
                    fprintf(stderr, "[mgrvt] slot 0x%03x = 0x%llx\n", slot * 8,
                            (unsigned long long)*(volatile uint64_t *)(uintptr_t)at);
                }
            }
            const unsigned gate = p2_pump_gate(b0);
            /* The whole state table, not only states 0 and 1: state 2 reads the current screen's
             * own `+0x48` and state 3 the single-player mode state's `+0x118`, so both fields are
             * read here and the line names which one the app is still waiting for. */
            const int m118 = (b0 && front_mapped(b0 + 0x118, 4))
                                 ? *(volatile int *)(uintptr_t)(b0 + 0x118)
                                 : -1;
            const uint64_t scr_probe =
                front_mapped(sw + 0x90, 8) ? *(volatile uint64_t *)(uintptr_t)(sw + 0x90) : 0;
            const int vres48 = (scr_probe && front_mapped(scr_probe + 0x48, 4))
                                   ? *(volatile int *)(uintptr_t)(scr_probe + 0x48)
                                   : -1;
            const int reason = p2_switch_wait_reason(st, f1c, (int)gate, vres48, m118);
            /* The three fields the guest's own thread start `0x403afa6e` reads before it will run the
             * network-privileges body `0x403b0ea0` (whose `0x403b1470` is the only writer of `+0xb0`
             * bit 0): `+0xb4` must be non-zero and the running-thread handle `+0x30` must be null.
             * Read-only, printed beside the gate so the refusal names its own predicate. */
            int pbd[4] = {-1, -1, -1, -1};
            uint64_t p30 = 0;
            if (prof && front_mapped(prof + 0xb0, 0x10)) {
                pbd[0] = *(volatile unsigned char *)(uintptr_t)(prof + 0xb0);
                pbd[1] = *(volatile unsigned char *)(uintptr_t)(prof + 0xb4);
                pbd[2] = *(volatile unsigned char *)(uintptr_t)(prof + 0xbc);
            } else if (prof) {
                pbd[0] = *(volatile unsigned char *)(uintptr_t)(prof + 0xb0);
            }
            if (prof && front_mapped(prof + 0x30, 8))
                p30 = *(volatile uint64_t *)(uintptr_t)(prof + 0x30);
            fprintf(stderr,
                    "[pump] singleton=0x%llx [singleton+0x40]=0x%llx vt=0x%llx scene-slot(0x70)=0x%llx "
                    "scene(mgr+0x38)=0x%llx profile(scene+0x58)=0x%llx +0xb0=0x%02x pump_gate=%u "
                    "pump_would=%d wait=%s (state %u, ctl+0x1c=%d, screen+0x48=%d, mode+0x118=0x%x) "
                    "profile+0xb0=%d +0xb4=%d +0xbc=%d +0x30=0x%llx\n",
                    (unsigned long long)single, (unsigned long long)mgr,
                    (unsigned long long)mvt, (unsigned long long)slot70,
                    (unsigned long long)scene, (unsigned long long)prof, b0, gate,
                    p2_scene_present(scene),
                    reason == P2_SWITCH_WAIT_GATE            ? "gate"
                    : reason == P2_SWITCH_WAIT_CTL_PHASE     ? "ctl+0x1c==1"
                    : reason == P2_SWITCH_WAIT_SCREEN_RESULT ? "screen+0x48 in {1,2,3,6,7}"
                    : reason == P2_SWITCH_WAIT_MODE_PHASE    ? "mode+0x118==0x12"
                                                             : "none",
                    st, f1c, vres48, (unsigned)m118, pbd[0], pbd[1], pbd[2],
                    (unsigned long long)p30);
        }
        pump_skip:;
    }
    const uint64_t o90 = front_mapped(sw + 0x90, 8) ? *(volatile uint64_t *)(uintptr_t)(sw + 0x90) : 0;
    const int v48 = (o90 && front_mapped(o90 + 0x48, 4)) ? *(volatile int *)(uintptr_t)(o90 + 0x48) : -1;
    /* State 3's whole body is `mov 0xb0(%rbx),%rcx; cmpl $0x12,0x118(%rcx)` (0x4030013e), so
     * the object at [sw+0xb0], its class and those two fields are the gate's own terms. */
    const uint64_t b0 = front_mapped(sw + 0xb0, 8) ? *(volatile uint64_t *)(uintptr_t)(sw + 0xb0) : 0;
    const uint64_t b0vt = b0 && front_mapped(b0, 8) ? *(volatile uint64_t *)(uintptr_t)b0 : 0;
    const int b0_118 =
        b0 && front_mapped(b0 + 0x118, 4) ? *(volatile int *)(uintptr_t)(b0 + 0x118) : -1;
    const int b0_19 =
        b0 && front_mapped(b0 + 0x19, 1) ? *(volatile unsigned char *)(uintptr_t)(b0 + 0x19) : -1;
    char b0name[96] = "?";
    if (b0vt) {
        uint64_t b0ti = 0;
        if (!p2_rtti_class_name(gnm_rtti_read, NULL, b0vt, &b0ti, b0name, sizeof(b0name)))
            snprintf(b0name, sizeof(b0name), "?");
    }
    /* State 5's own body (`0x403001a4`) is `mov 0x98(%rbx),%rcx; mov $2,%eax; cmpb $0,0x19(%rcx)`:
     * the switch goes back to state 2 while `[[switch+0x98]+0x19] != 0`, and stays in 5 while it is 0.
     * The object at `+0x98` is the holder the state-4 push writes a `std::string` name into at `+0x78`
     * (`0x4034aae0` is `string::assign(this+0x78, other)`), so its class, that flag and that name are
     * read beside the state. States 6 and 7 read the same flag on `[switch+0xc0]` and `[switch+0xa8]`,
     * and state 4's fallback reads `[switch+0xb8]+0x1c`; all three are printed too. Read-only. */
    const uint64_t s98 = front_mapped(sw + 0x98, 8) ? *(volatile uint64_t *)(uintptr_t)(sw + 0x98) : 0;
    const uint64_t s98vt = s98 && front_mapped(s98, 8) ? *(volatile uint64_t *)(uintptr_t)s98 : 0;
    const int s98_19 =
        s98 && front_mapped(s98 + 0x19, 1) ? (int)*(volatile unsigned char *)(uintptr_t)(s98 + 0x19) : -1;
    const uint64_t s_c0 = front_mapped(sw + 0xc0, 8) ? *(volatile uint64_t *)(uintptr_t)(sw + 0xc0) : 0;
    const int c0_19 =
        s_c0 && front_mapped(s_c0 + 0x19, 1) ? (int)*(volatile unsigned char *)(uintptr_t)(s_c0 + 0x19) : -1;
    const uint64_t s_b8 = front_mapped(sw + 0xb8, 8) ? *(volatile uint64_t *)(uintptr_t)(sw + 0xb8) : 0;
    const int b8_1c =
        s_b8 && front_mapped(s_b8 + 0x1c, 4) ? (int)*(volatile int *)(uintptr_t)(s_b8 + 0x1c) : -1;
    char s98name[96] = "?";
    if (s98vt) {
        uint64_t s98ti = 0;
        if (!p2_rtti_class_name(gnm_rtti_read, NULL, s98vt, &s98ti, s98name, sizeof(s98name)))
            snprintf(s98name, sizeof(s98name), "?");
    }
    /* The name the state-4 push assigned: an MSVC `std::string` (`data +0`, `size +0x10`), small when
     * the size is under 16, heap-backed otherwise. */
    char scrname[64] = {0};
    if (s98 && front_mapped(s98 + 0x78, 0x20)) {
        const uint64_t ssz = *(volatile uint64_t *)(uintptr_t)(s98 + 0x78 + 0x10);
        const uint64_t sdata = ssz >= 16 ? *(volatile uint64_t *)(uintptr_t)(s98 + 0x78)
                                         : (s98 + 0x78);
        for (int i = 0; i < 63 && front_mapped(sdata + (uint64_t)i, 1); i++) {
            scrname[i] = *(volatile char *)(uintptr_t)(sdata + (uint64_t)i);
            if (!scrname[i])
                break;
        }
    }
    /* The current screen `[switch+0x90]` is what state 2's body reads (`[0x90]+0x48`: 7 -> state 1,
     * 2 -> 3, 3 -> 4, 1 -> 5, 6 -> 6). Name its class, so the phase beingread belongs to a named
     * object instead of "the current screen". Read-only. */
    char s90name[96] = "?";
    const uint64_t s90vt = o90 && front_mapped(o90, 8) ? *(volatile uint64_t *)(uintptr_t)o90 : 0;
    if (s90vt) {
        uint64_t s90ti = 0;
        if (!p2_rtti_class_name(gnm_rtti_read, NULL, s90vt, &s90ti, s90name, sizeof(s90name)))
            snprintf(s90name, sizeof(s90name), "?");
    }
    static int last_p1 = -2, last_p2 = -2, last_st = -2, last_1c = -2, last_48 = -2, last_b118 = -2,
               last_b19 = -2, last_s98 = -2, last_c0 = -2, last_b8 = -2;
    if (t_p1 == last_p1 && t_p2 == last_p2 && (int)st == last_st && f1c == last_1c &&
        v48 == last_48 && b0_118 == last_b118 && b0_19 == last_b19 && s98_19 == last_s98 &&
        c0_19 == last_c0 && b8_1c == last_b8)
        return;
    last_p1 = t_p1;
    last_p2 = t_p2;
    last_st = (int)st;
    last_1c = f1c;
    last_48 = v48;
    last_b118 = b0_118;
    last_b19 = b0_19;
    last_s98 = s98_19;
    last_c0 = c0_19;
    last_b8 = b8_1c;
    fprintf(stderr,
            "[frontmgr] screen switch 0x%llx state(0x220)=%u p1(app+0x6ee)=%d p2(module+0x3c)=%d "
            "+0x88=0x%llx +0x1c=%d +0x90=0x%llx [0x90]+0x48=%d b0=0x%llx vt=0x%llx \"%s\" "
            "b0+0x19=%d b0+0x118=0x%x | name98=0x%llx vt=0x%llx \"%s\" [+0x19]=%d scr98=\"%s\" "
            "c0+0x19=%d b8+0x1c=%d\n",
            (unsigned long long)sw, st, t_p1, t_p2, (unsigned long long)o88, f1c,
            (unsigned long long)o90, v48, (unsigned long long)b0, (unsigned long long)b0vt,
            b0name, b0_19, b0_118, (unsigned long long)s98, (unsigned long long)s98vt, s98name,
            s98_19, scrname, c0_19, b8_1c);
    fprintf(stderr, "[frontmgr] current screen 0x%llx vt=0x%llx \"%s\" +0x48=%d\n",
            (unsigned long long)o90, (unsigned long long)s90vt, s90name, v48);
    /* The profile job body `0x402f7d80` tests `[app+0x900]` (Sexy::ProfileManager) -> the scene at
     * `[PM+0x38]` -> that scene's `vt[0x88]`, which forwards to `[singleton+0x40]`
     * (Sexy::OrbisProfileDriver) `vt[0x88]` = `0x403b0430`, a function that returns 1 unconditionally.
     * So any non-null scene makes the job take the `0x402f7ec5` path, which reports NP status
     * `0x80550006` (SIGNED_OUT) and never runs the step that would set the phase to 3 (the value the
     * switch maps to state 4, the screen install). Print that scene and its class beside the phase. */
    {
        const uint64_t pm = app && front_mapped(app + 0x900, 8)
                                ? *(volatile uint64_t *)(uintptr_t)(app + 0x900)
                                : 0;
        const uint64_t pmsc = pm && front_mapped(pm + 0x38, 8)
                                  ? *(volatile uint64_t *)(uintptr_t)(pm + 0x38)
                                  : 0;
        char pmname[96] = "?";
        if (pmsc) {
            const uint64_t pvt = front_mapped(pmsc, 8) ? *(volatile uint64_t *)(uintptr_t)pmsc : 0;
            uint64_t pti = 0;
            if (pvt && !p2_rtti_class_name(gnm_rtti_read, NULL, pvt, &pti, pmname, sizeof(pmname)))
                snprintf(pmname, sizeof(pmname), "?");
        }
        fprintf(stderr, "[frontmgr] profile manager 0x%llx scene(+0x38)=0x%llx class \"%s\"\n",
                (unsigned long long)pm, (unsigned long long)pmsc, pmname);
    }
    /* The parent's message handler `0x402f7130` (slot `0x68` of the vtable at `0x40c2f8f0`) is the
     * only code that writes the phase 3 state 2 needs for the installer. It walks the container at
     * `parent+0x58` (`_Mysize` at `+0x60`, node `+0x20` = result code, `+0x30` = payload) and only
     * reaches the phase-3 store `0x402f7426` when that walk sees a node; it also skips the insert on
     * a negative status at `+0x68` (`js`). The child it forwards messages to is `parent+0x98`, and
     * its activation entry `0x402f61a0` is the `je` at `0x402f717f`. All of that is printed here so
     * the empty walk is read field by field instead of inferred. Read-only. */
    if (o90 && front_mapped(o90 + 0x50, 0x20)) {
        const uint64_t q50 = *(volatile uint64_t *)(uintptr_t)(o90 + 0x50);
        const uint64_t q58 = *(volatile uint64_t *)(uintptr_t)(o90 + 0x58);
        const uint64_t q60 = *(volatile uint64_t *)(uintptr_t)(o90 + 0x60);
        const int i68 = *(volatile int *)(uintptr_t)(o90 + 0x68);
        const uint64_t ch = *(volatile uint64_t *)(uintptr_t)(o90 + 0x98);
        unsigned ch18 = 0, ch50 = 0;
        int ch6c = 0;
        uint64_t chvt = 0;
        char chname[96] = "?";
        if (ch && front_mapped(ch, 0x58)) {
            chvt = *(volatile uint64_t *)(uintptr_t)ch;
            ch18 = *(volatile unsigned char *)(uintptr_t)(ch + 0x18);
            ch50 = *(volatile unsigned char *)(uintptr_t)(ch + 0x50);
            ch6c = *(volatile int *)(uintptr_t)(ch + 0x6c);
            if (chvt) {
                uint64_t cti = 0;
                if (!p2_rtti_class_name(gnm_rtti_read, NULL, chvt, &cti, chname, sizeof(chname)))
                    snprintf(chname, sizeof(chname), "?");
            }
        }
        fprintf(stderr,
                "[frontmgr] parent queue +0x50=0x%llx +0x58=0x%llx size(0x60)=%llu status(0x68)=%d "
                "| child(0x98)=0x%llx vt=0x%llx \"%s\" active(0x18)=%u load(0x50)=%u +0x6c=%d\n",
                (unsigned long long)q50, (unsigned long long)q58, (unsigned long long)q60, i68,
                (unsigned long long)ch, (unsigned long long)chvt, chname, ch18, ch50, ch6c);
    }
    /* The walk's own record, read once: `0x402f7349` takes `[parent+0x58]` as the map head, starts at
     * `[head+0]` (child 0) and dispatches on `[node+0x20]`, so dumping the first node's eight qwords
     * settles the record layout (where the done byte and the result code live) from the live object
     * instead of from an assumed MSVC node header. Read-only, one line per run. */
    if (o90 && front_mapped(o90 + 0x58, 8)) {
        const uint64_t head = *(volatile uint64_t *)(uintptr_t)(o90 + 0x58);
        /* Printed whenever the ring's first node or its ready flag changes, so the log carries the
         * state at the press and not only the first one seen (a once-only dump caught an empty ring
         * in work/logs/lr2.log, one flip before the node arrived). Capped. */
        if (head && front_mapped(head, 0x20)) {
            /* The container is a node ring whose sentinel is the object at `[parent+0x58]`, not a
             * list with a head pointer there: `0x402f7349` takes `[parent+0x58]` as the sentinel and
             * starts at `[sentinel]` (`first`), and the walk ends when the next pointer comes back to
             * the sentinel (`0x402f73c0: cmp 0x58(%r13),%rbx`). The two extra words the earlier line
             * read at `+0x60`/`+0x68` are the screen controller's own counters, and calling them a
             * size and a status produced the wrong (lp) conclusion of a "null head with size 6".
             *
             * The dispatch predicate is named now too: `0x402f7360: mov 0x30(%rbx),%rdi;
             * call 0x403630e0` is `mov (%rdi),%al; ret` - the message payload's *ready* flag - and
             * only a set flag reaches `0x402f73cc` (which clears it through `0x403630f0`) and the
             * result-code table at `0x402f77f4`. So each node is printed with its ready flag and its
             * result code, and the walk stops at the sentinel. Read-only, one line per run. */
            uint64_t node = *(volatile uint64_t *)(uintptr_t)head;
            unsigned walked = 0;
            char payload[128];
            const uint64_t pl0 = (node && node != head && front_mapped(node, 0x38))
                                     ? *(volatile uint64_t *)(uintptr_t)(node + 0x30)
                                     : 0;
            const int ready0 = pl0 && front_mapped(pl0, 1)
                                   ? (int)*(volatile unsigned char *)(uintptr_t)pl0
                                   : -1;
            static uint64_t last_node;
            static int last_ready = -2;
            static int lines;
            if ((node == last_node && ready0 == last_ready) || lines >= 12)
                goto ring_done;
            last_node = node;
            last_ready = ready0;
            lines++;
            while (node && node != head && walked < 8u && front_mapped(node, 0x40)) {
                const uint64_t pl = *(volatile uint64_t *)(uintptr_t)(node + 0x30);
                const int ready = pl && front_mapped(pl, 1)
                                      ? (int)*(volatile unsigned char *)(uintptr_t)pl
                                      : -1;
                snprintf(payload, sizeof(payload), "?");
                if (pl && front_mapped(pl, 8)) {
                    const uint64_t pvt = *(volatile uint64_t *)(uintptr_t)pl;
                    uint64_t cti = 0;
                    if (pvt && !p2_rtti_class_name(gnm_rtti_read, NULL, pvt, &cti, payload,
                                                   sizeof(payload)))
                        snprintf(payload, sizeof(payload), "?");
                }
                /* Who posted it: the node's `+0x38` word and the payload's own `+0x08`/`+0x10`
                 * words, named by RTTI when they point at a polymorphic object. The message class
                 * is what says which subsystem queued it, and that is the producer to chase. */
                char n38[96], p08[96], p10[96];
                snprintf(n38, sizeof(n38), "?");
                snprintf(p08, sizeof(p08), "?");
                snprintf(p10, sizeof(p10), "?");
                {
                    const uint64_t w38 = *(volatile uint64_t *)(uintptr_t)(node + 0x38);
                    uint64_t cti = 0;
                    if (w38 && front_mapped(w38, 8) &&
                        !p2_rtti_class_name(
                            gnm_rtti_read, NULL, *(volatile uint64_t *)(uintptr_t)w38, &cti, n38,
                            sizeof(n38)))
                        snprintf(n38, sizeof(n38), "?");
                    if (pl && front_mapped(pl, 0x18)) {
                        const uint64_t w8 = *(volatile uint64_t *)(uintptr_t)(pl + 0x08);
                        const uint64_t w10 = *(volatile uint64_t *)(uintptr_t)(pl + 0x10);
                        cti = 0;
                        if (w8 && front_mapped(w8, 8) &&
                            !p2_rtti_class_name(gnm_rtti_read, NULL,
                                                *(volatile uint64_t *)(uintptr_t)w8, &cti, p08,
                                                sizeof(p08)))
                            snprintf(p08, sizeof(p08), "?");
                        cti = 0;
                        if (w10 && front_mapped(w10, 8) &&
                            !p2_rtti_class_name(gnm_rtti_read, NULL,
                                                *(volatile uint64_t *)(uintptr_t)w10, &cti, p10,
                                                sizeof(p10)))
                            snprintf(p10, sizeof(p10), "?");
                    }
                }
                fprintf(stderr,
                        "[frontmgr] ring node %u 0x%llx next 0x%llx done(+0x19)=%u code(+0x20)=%d "
                        "payload 0x%llx ready=%d vt=0x%llx \"%s\""
                        " payload q: %llx %llx %llx %llx %llx %llx %llx %llx"
                        " owners: +0x38 0x%llx \"%s\" p+8 0x%llx \"%s\" p+0x10 0x%llx \"%s\"\n",
                        walked, (unsigned long long)node,
                        (unsigned long long)*(volatile uint64_t *)(uintptr_t)(node + 0x8),
                        (unsigned)*(volatile unsigned char *)(uintptr_t)(node + 0x19),
                        *(volatile int *)(uintptr_t)(node + 0x20), (unsigned long long)pl, ready,
                        (unsigned long long)(pl && front_mapped(pl, 8)
                                                 ? *(volatile uint64_t *)(uintptr_t)pl
                                                 : 0),
                        payload,
                        (unsigned long long)(pl && front_mapped(pl, 0x40)
                                                 ? *(volatile uint64_t *)(uintptr_t)(pl + 0x00) : 0),
                        (unsigned long long)(pl && front_mapped(pl, 0x40)
                                                 ? *(volatile uint64_t *)(uintptr_t)(pl + 0x08) : 0),
                        (unsigned long long)(pl && front_mapped(pl, 0x40)
                                                 ? *(volatile uint64_t *)(uintptr_t)(pl + 0x10) : 0),
                        (unsigned long long)(pl && front_mapped(pl, 0x40)
                                                 ? *(volatile uint64_t *)(uintptr_t)(pl + 0x18) : 0),
                        (unsigned long long)(pl && front_mapped(pl, 0x40)
                                                 ? *(volatile uint64_t *)(uintptr_t)(pl + 0x20) : 0),
                        (unsigned long long)(pl && front_mapped(pl, 0x40)
                                                 ? *(volatile uint64_t *)(uintptr_t)(pl + 0x28) : 0),
                        (unsigned long long)(pl && front_mapped(pl, 0x40)
                                                 ? *(volatile uint64_t *)(uintptr_t)(pl + 0x30) : 0),
                        (unsigned long long)(pl && front_mapped(pl, 0x40)
                                                 ? *(volatile uint64_t *)(uintptr_t)(pl + 0x38) : 0),
                        (unsigned long long)*(volatile uint64_t *)(uintptr_t)(node + 0x38), n38,
                        (unsigned long long)(pl && front_mapped(pl, 0x18)
                                                 ? *(volatile uint64_t *)(uintptr_t)(pl + 0x08) : 0),
                        p08,
                        (unsigned long long)(pl && front_mapped(pl, 0x18)
                                                 ? *(volatile uint64_t *)(uintptr_t)(pl + 0x10) : 0),
                        p10);
                node = *(volatile uint64_t *)(uintptr_t)(node + 0x8);
                walked++;
            }
            fprintf(stderr, "[frontmgr] ring: sentinel 0x%llx, %u node(s) walked, end %s\n",
                    (unsigned long long)head, walked,
                    node == head ? "at the sentinel (a ring)" : "elsewhere");
        }
    ring_done:;
    }
    /* One-shot: the app's frame loop gate. `0x40003102` loads `[app+0x58]` and `0x40003109` calls
     * that object's vtable slot `0xc0`, which the live table says is `0x40849c40`
     * (`mov 0xb0(%rdi),%al; and $0x1,%al; ret`), and `test %al,%al; je 0x40003253` skips the
     * whole update body, the message pump at `0x40014030` included. With
     * `P2_CODE_COUNT=3109` armed, `p2_code_count_last()` is the object, so this names its class
     * and prints the byte whose bit 0 gates the pump. */
    {
        static int shown_gate;
        extern uintptr_t p2_code_count_last(void);
        const uint64_t obj = (uint64_t)p2_code_count_last();
        if (!shown_gate && obj > 0x10000 && p2_hle_guest_pointer(obj, 0xb8)) {
            shown_gate = 1;
            char gname[128], oname[128];
            uint64_t cti = 0;
            memcpy(gname, "?", 2);
            memcpy(oname, "?", 2);
            uint64_t vt = 0, slot = 0;
            memcpy(&vt, (const void *)(uintptr_t)obj, sizeof(vt));
            const uint64_t rtti_slot = vt - 8u;
            if (!p2_rtti_class_name(gnm_rtti_read, NULL, rtti_slot, &cti, oname, sizeof(oname)))
                memcpy(oname, "?", 2);
            if (p2_hle_guest_pointer(vt + 0xc0u, 8)) {
                memcpy(&slot, (const void *)(uintptr_t)(vt + 0xc0u), sizeof(slot));
            }
            const unsigned char flags = *(const unsigned char *)(uintptr_t)(obj + 0xb0u);
            fprintf(stderr,
                    "[gate] app+0x58 object 0x%llx class \"%s\" vt 0x%llx slot+0xc0 0x%llx "
                    "+0xb0=0x%02x (+0xb4=0x%02x)\n",
                    (unsigned long long)obj, oname, (unsigned long long)vt, (unsigned long long)slot,
                    flags, *(const unsigned char *)(uintptr_t)(obj + 0xb4u));
        }
    }
    /* The app lifecycle word behind the gated update body, trapped by execution, not by reading.
     *
     * `0x403af2d0` (the profile state updater) branches on `[[0x40d1d5a8]+0x10]+0x1e0 == 3` and is
     * never entered; the same word is compared with 3 by the gated body at `0x4000313b`. So the
     * question is who, if anyone, writes it. Resolve the two hops on the live process (the global is
     * a relocated pointer, so its value exists only at run time), print the chain once, and arm the
     * object repeat write watch over the 32-bit word so every store into it names its writer. */
    {
        static int lifecycle_armed;
        extern unsigned p2_watch_write_repeat(uintptr_t addr, uint64_t len, const char *tag);
        const uint64_t global = 0x40d1d5a8ull;
        if (!lifecycle_armed && p2_hle_guest_pointer((uintptr_t)global, 8)) {
            lifecycle_armed = 1;
            uint64_t holder = 0;
            memcpy(&holder, (const void *)(uintptr_t)global, sizeof(holder));
            uint64_t target = 0;
            if (holder && p2_hle_guest_pointer((uintptr_t)(holder + 0x10u), 8))
                memcpy(&target, (const void *)(uintptr_t)(holder + 0x10u), sizeof(target));
            uint32_t word = 0;
            if (target && p2_hle_guest_pointer((uintptr_t)(target + 0x1e0u), 4))
                memcpy(&word, (const void *)(uintptr_t)(target + 0x1e0u), sizeof(word));
            char hname[128], tname[128];
            uint64_t cti = 0;
            memcpy(hname, "?", 2);
            memcpy(tname, "?", 2);
            if (holder && p2_hle_guest_pointer((uintptr_t)holder, 8)) {
                uint64_t hv = 0;
                memcpy(&hv, (const void *)(uintptr_t)holder, sizeof(hv));
                if (!p2_rtti_class_name(gnm_rtti_read, NULL, hv - 8u, &cti, hname, sizeof(hname)))
                    memcpy(hname, "?", 2);
            }
            if (target && p2_hle_guest_pointer((uintptr_t)target, 8)) {
                uint64_t tv = 0;
                memcpy(&tv, (const void *)(uintptr_t)target, sizeof(tv));
                if (!p2_rtti_class_name(gnm_rtti_read, NULL, tv - 8u, &cti, tname, sizeof(tname)))
                    memcpy(tname, "?", 2);
            }
            fprintf(stderr,
                    "[lifecycle] [0x%llx]=0x%llx class \"%s\" -> +0x10=0x%llx class \"%s\" "
                    "-> +0x1e0=%u\n",
                    (unsigned long long)global, (unsigned long long)holder, hname,
                    (unsigned long long)target, tname, word);
            if (target)
                p2_watch_write_repeat((uintptr_t)(target + 0x1e0u), 4, "app lifecycle +0x1e0");
        }
    }
    /* The profile object's live vtable, dumped once: which slot holds the "start" virtual
     * `0x403b0f40` (zero direct callers, never dispatched) and whether the slots the profile's
     * own update uses are populated at all. Armed with P2_CODE_COUNT at `0x3af8b0`, whose rdi is
     * the profile object, so the address is the object the guest itself passes. */
    {
        static int vtable_dumped;
        extern uintptr_t p2_code_count_last(void);
        const uint64_t obj = (uint64_t)p2_code_count_last();
        if (!vtable_dumped && obj > 0x10000 && p2_hle_guest_pointer((uintptr_t)obj, 8)) {
            vtable_dumped = 1;
            uint64_t vt = 0;
            memcpy(&vt, (const void *)(uintptr_t)obj, sizeof(vt));
            char line[256];
            snprintf(line, sizeof(line),
                     "[slots] profile object 0x%llx vtable 0x%llx, 64 entries:\n",
                     (unsigned long long)obj, (unsigned long long)vt);
            write(2, line, strlen(line));
            for (int i = 0; i < 64; i++) {
                uint64_t v = 0;
                if (!p2_hle_guest_pointer((uintptr_t)(vt + (uint64_t)i * 8u), 8))
                    break;
                memcpy(&v, (const void *)(uintptr_t)(vt + (uint64_t)i * 8u), sizeof(v));
                snprintf(line, sizeof(line), "[slots]   +0x%02x = 0x%llx%s\n", i * 8,
                         (unsigned long long)v,
                         (v == 0x403b0f40ull || v == 0x403af2d0ull || v == 0x403b1470ull ||
                          v == 0x403af8b0ull) ? "  <== named" : "");
                write(2, line, strlen(line));
            }
        }
    }
    /* The phase state 2 acts on: watch it once when it reads 1, so the store that asks for a
     * transition is named with its guest PC instead of assumed. */
    if (o90 && st >= 2 && st < 0x100u && front_mapped(o90 + 0x48, 4)) {
        static int armed48;
        if (!armed48) {
            armed48 = 1;
            p2_watch_write_obj((uintptr_t)(o90 + 0x48), 4);
            fprintf(stderr, "[frontmgr] watch armed on [screen+0x90]+0x48 (screen 0x%llx \"%s\")\n",
                    (unsigned long long)o90, s90name);
        }
    }
    /* While the switch sits in state 5, watch the holder it tests so the store that sets `+0x19` is
     * named with its guest PC. One-shot per run; the watch is the boot harness's own (no guest code
     * is called and nothing is written by the port). */
    if (st == 5 && s98) {
        static int armed5;
        if (!armed5) {
            armed5 = 1;
            p2_watch_write_obj((uintptr_t)s98, 0x100);
            fprintf(stderr, "[frontmgr] watch armed on the state-5 name holder 0x%llx (+0x19 = %d)\n",
                    (unsigned long long)s98, s98_19);
        }
    }
    /* Once, when the switch first reaches a state above 0: the controller's own header and the
     * container `0x40353470` looks its scene up in. `0x403598a0` walks a vector of 0x150-byte records
     * (`[rdi+8]`..`[rdi+0x10]`, stride 0x150) and compares each record's `std::string` at `+8` (size at
     * `+0x20`, SSO data at `+8` when the size is under 16) with the key it is handed, so a `< 16` size
     * word in the record and a name in the key tell the two apart without calling anything. */
    if (st != 0 && st < 0x100u) {
        static int dumped;
        if (!dumped && o88 && front_mapped(o88, 0x3a0)) {
            dumped = 1;
            const unsigned char *c = (const unsigned char *)(uintptr_t)o88;
            uint64_t q[8];
            for (int i = 0; i < 8; i++)
                memcpy(&q[i], c + 0x20 + i * 8, 8);
            uint64_t cb = 0, ce = 0;
            memcpy(&cb, c + 0x310, 8);   /* 0x403598a0 reads [container+8] */
            memcpy(&ce, c + 0x318, 8);   /* and [container+0x10]; container = this+0x308 */
            fprintf(stderr,
                    "[ctldump] ctl 0x%llx "
                    "+0x20..0x58 = %llx %llx %llx %llx %llx %llx %llx %llx "
                    "vec(+0x310)=0x%llx..0x%llx n=%lld q40=%llu\n",
                    (unsigned long long)o88, (unsigned long long)q[0], (unsigned long long)q[1],
                    (unsigned long long)q[2], (unsigned long long)q[3], (unsigned long long)q[4],
                    (unsigned long long)q[5], (unsigned long long)q[6], (unsigned long long)q[7],
                    (unsigned long long)cb, (unsigned long long)ce,
                    (long long)((ce - cb) / 0x150), (unsigned long long)q[4]);

        }
        /* One-shot: the real slot table of the object at `[switch+0x88]`, read from its vtable in the
         * data segment (which `out/disasm/load0.bin` does not carry). Every target is printed, and the
         * entries this pass cares about are named, so a dispatcher can be found by offset instead of by
         * guessing which slot drives the phase. Read-only. */
        static int g_vt_dumped;
        if (!g_vt_dumped) {
            g_vt_dumped = 1;
            const uint64_t vt = *(volatile uint64_t *)(uintptr_t)o88;
            fprintf(stderr, "[ctlvt] ctl 0x%llx vtable 0x%llx\n", (unsigned long long)o88,
                    (unsigned long long)vt);
            for (unsigned slot = 0; slot < 0x40; slot++) {
                const uint64_t at = vt + (uint64_t)slot * 8;
                if (!front_mapped(at, 8))
                    break;
                const uint64_t fn = *(volatile uint64_t *)(uintptr_t)at;
                const char *name = "";
                if (fn == 0x40353470ull) name = "  <- find-tutorial-by-name";
                else if (fn == 0x40353850ull) name = "  <- reset(name := "")";
                else if (fn == 0x40353900ull) name = "  <- msg handler, calls 0x40353960";
                else if (fn == 0x40353960ull) name = "  <- phase raiser (+0x1c = 1)";
                else if (fn == 0x403538d0ull) name = "  <- predicate phase == 3";
                else if (fn == 0x40353dc0ull) name = "  <- activate";
                else if (fn == 0x40353d80ull) name = "  <- service resolve";
                fprintf(stderr, "[ctlvt] slot 0x%03x = 0x%llx%s\n", slot * 8, (unsigned long long)fn,
                        name);
            }
            /* Where the app's own update `0x40002f70` and its message pump `0x40014030` are reachable
             * from: a vtable that holds them is the only way a virtual call reaches them, so scan the
             * data segment once for those two words and print every hit with its slot index. Read-only. */
            /* The scan itself is opt-in (`P2_CTRL_SCAN=1`): it walks 2 MB of the data segment and must
             * never sit in the flip path of a normal run. */
            /* The object the App's message handler asks at `0x40003102`: `[r14+0x58]`, whose slot
             * `*0xc0` answered 0 (`al = 0` at `0x4000310f`, so `0x40003253` was taken and the pump at
             * `0x4000324e` never ran). Its vtable is `0x40c3b540`; print the slots around `0xc0`. */
            /* RTTI: a vtable's word at `-8` is its `type_info`, whose `+8` is the mangled class name.
             * Printing those names the objects instead of guessing from their slots. Read-only. */
            /* The class whose layout genuinely holds `+0x330`/`+0x338` is named by the vtable its
             * ctor at `0x4034d100` installs: `0x40c36c20 + 0x10` (`0x4034d119`-`0x4034d124`). It is
             * in the list so a run names it instead of describing it, and the reader is the shared
             * `p2_rtti_class_name()` (`src/runtime/modules/p2rtti.c`), which checks every word it
             * reads; the inline version read `[vt-8]` with no mapping check at all. */
            static const uint64_t vts[6] = {0x40c37300ull, 0x40c3b540ull, 0x40c16f00ull,
                                            0x40c36c30ull, 0x40c26b40ull, 0x40c273c0ull};
            for (int v = 0; v < 6; v++) {
                uint64_t ti = 0;
                char nm[96];
                if (!p2_rtti_class_name(gnm_rtti_read, NULL, vts[v], &ti, nm, sizeof(nm)))
                    snprintf(nm, sizeof(nm), "?");
                fprintf(stderr, "[ctlvt] vtable 0x%llx rtti 0x%llx name \"%s\"\n",
                        (unsigned long long)vts[v], (unsigned long long)ti, nm);
            }
            /* The holder the level-state class keeps at `+0x7a0` is the static address
             * `0x40c26fa0 + 0x10` (`0x4021c5ca`-`0x4021c5ec`, stored at `0x4021c651`), and its own
             * `+0x8` word is what `SetMode` calls at `0x40226d76`. Those words are in the RW segment
             * and are filled by load-time relocations, so the file holds zeros: print them here. */
            /* The whole static table, and the words the guest reaches through it: the value at
             * +0x10 is the libc data import `_ZTVN10__cxxabiv117__class_type_infoE`, so print the
             * first words of that host vtable and the string the +0x18 word points at. */
            /* `SetMode` passes its own object in rdi, so the forwarder's `mov 0x10(%rdi),%rdi`
             * reads a *member* of the level-state class, not this table. The class is the object
             * that holds `[+0x7a0] == 0x40c26fb0`, so scan the writable mappings for that word.
             * The scan reads through `/proc/self/mem`, so a hole inside a mapping answers EIO
             * instead of faulting the run (measured 2026-12-13: a direct scan of the guest heap
             * ended the run with SIGSEGV, exit 139). */
            /* `SetMode` passes its own object in rdi, so the forwarder's `mov 0x10(%rdi),%rdi`
             * reads a member of the level-state class, not a word of this table: a scan of every
             * writable mapping for a word holding 0x40c26fb0 finds no instance at this state
             * (out/logs/gx5.log), i.e. the class is not constructed yet. */
            for (int i = 0; i < 6; i++)
                fprintf(stderr, "[ctlvt] table 0x40c26fb0+0x%x = 0x%llx\n", i * 8,
                        (unsigned long long)*(volatile uint64_t *)(uintptr_t)(0x40c26fb0ull +
                                                                           (uint64_t)i * 8u));
            {
                uint64_t vt = *(volatile uint64_t *)(uintptr_t)0x40c26fc0ull;
                for (int i = 0; i < 6 && vt && front_mapped(vt + (uint64_t)i * 8u, 8); i++)
                    fprintf(stderr, "[ctlvt] abi vtable 0x%llx+0x%x = 0x%llx\n",
                            (unsigned long long)vt, i * 8,
                            (unsigned long long)*(volatile uint64_t *)(uintptr_t)(vt +
                                                                               (uint64_t)i * 8u));
                uint64_t nm = *(volatile uint64_t *)(uintptr_t)0x40c26fd0ull;
                if (nm) {
                    const char *str = (const char *)(uintptr_t)nm;
                    char out[64] = {0};
                    for (int i = 0; i < 63 && front_mapped(nm + (uint64_t)i, 1); i++) {
                        out[i] = str[i];
                        if (!out[i])
                            break;
                    }
                    fprintf(stderr, "[ctlvt] table name at 0x%llx: \"%s\"\n",
                            (unsigned long long)nm, out);
                }
            }
            for (int i = 0; i < 4; i++)
                fprintf(stderr, "[ctlvt] holder 0x40c26fb0+0x%x = 0x%llx\n", i * 8,
                        (unsigned long long)*(volatile uint64_t *)(uintptr_t)(0x40c26fb0ull +
                                                                            (uint64_t)i * 8u));
            {
                /* The forwarder `SetMode` reaches: `[0x40c26fb0 + 0x8]` = 0x407d1ef0, which reads the
                 * object at `[holder+0x10]` and jumps to its vtable slot +0x8
                 * (`0x407d1ef0`-`0x407d1f00`). So the value `SetMode` stores is produced by that
                 * object, not by the holder. */
                uint64_t target = 0;
                int ok = p2_guest_slot_target(gnm_rtti_read, NULL, 0x40c26fb0ull, 0x8u, 0, &target);
                uint64_t inner = 0;
                if (ok && front_mapped(0x40c26fc0ull, 8)) {
                    uint64_t obj = *(volatile uint64_t *)(uintptr_t)0x40c26fc0ull;
                    if (obj) {
                        uint64_t vt = 0, slot8 = 0;
                        int vt_ok = front_mapped(obj, 8);
                        if (vt_ok)
                            vt = *(volatile uint64_t *)(uintptr_t)obj;
                        int slot_ok = vt && front_mapped(vt + 8, 8);
                        if (slot_ok)
                            slot8 = *(volatile uint64_t *)(uintptr_t)(vt + 8);
                        {
                            FILE *m = fopen("/proc/self/maps", "r");
                            char ln[512];
                            while (m && fgets(ln, sizeof(ln), m)) {
                                unsigned long long lo = 0, hi = 0;
                                if (sscanf(ln, "%llx-%llx", &lo, &hi) == 2 && obj >= lo &&
                                    obj < hi) {
                                    fprintf(stderr, "[ctlvt] holder object map: %s", ln);
                                    break;
                                }
                            }
                            if (m)
                                fclose(m);
                        }
                        fprintf(stderr,
                                "[ctlvt] holder +0x10 object 0x%llx vtable 0x%llx (readable %d) "
                                "slot +8 = 0x%llx (readable %d)\n",
                                (unsigned long long)obj, (unsigned long long)vt, vt_ok,
                                (unsigned long long)slot8, slot_ok);
                        if (p2_guest_slot_target(gnm_rtti_read, NULL, obj, 0x8u, 1, &inner))
                            fprintf(stderr, "[ctlvt] holder inner slot +8 target 0x%llx\n",
                                    (unsigned long long)inner);
                    }
                }
                fprintf(stderr, "[ctlvt] holder slot +8 = 0x%llx (forwarder)\n",
                        ok ? (unsigned long long)target : 0ull);
            }
            {
                const uint64_t prof = 0x40c3b540ull;
                for (int i = 0; i < 2; i++) {
                    const uint64_t off = i == 0 ? 0xc0ull : 0x68ull;
                    fprintf(stderr, "[ctlvt] OrbisProfileData slot 0x%llx = 0x%llx\n",
                            (unsigned long long)off,
                            (unsigned long long)*(volatile uint64_t *)(uintptr_t)(prof + off));
                }
            }
            fprintf(stderr, "[ctlvt] vtable window 0x40c3b510..0x40c3b5b0:\n");
            for (uint64_t at = 0x40c3b510ull; at < 0x40c3b5b0ull; at += 0x8) {
                if (!front_mapped(at, 8))
                    break;
                fprintf(stderr, "[ctlvt]   0x%llx = 0x%llx\n", (unsigned long long)(at - 0x40c3b540ull),
                        (unsigned long long)*(volatile uint64_t *)(uintptr_t)at);
            }
            fprintf(stderr, "[ctlvt] vtable window 0x40c16d80..0x40c16f60:\n");
            for (uint64_t at = 0x40c16d80ull; at < 0x40c16f60ull; at += 0x10) {
                if (!front_mapped(at, 0x10))
                    break;
                fprintf(stderr, "[ctlvt]   +0x%03llx = 0x%llx 0x%llx\n",
                        (unsigned long long)(at - 0x40c16e00ull),
                        (unsigned long long)*(volatile uint64_t *)(uintptr_t)at,
                        (unsigned long long)*(volatile uint64_t *)(uintptr_t)(at + 8));
            }
            const char *sc = getenv("P2_CTRL_SCAN");
            if (!sc || strcmp(sc, "1") != 0)
                return;
            static const uint64_t want[2] = {0x40002f70ull, 0x40014030ull};
            for (int w = 0; w < 2; w++) {
                int hits = 0;
                for (uint64_t at = 0x40c00000ull; at < 0x40e00000ull; at += 8) {
                    if (!front_mapped(at, 8))
                        continue;
                    if (*(volatile uint64_t *)(uintptr_t)at != want[w])
                        continue;
                    fprintf(stderr, "[ctlvt] vtable-of 0x%llx at 0x%llx (base 0x%llx, slot 0x%llx)\n",
                            (unsigned long long)want[w], (unsigned long long)at,
                            (unsigned long long)(at & ~0x1ffull), (unsigned long long)at);
                    if (++hits >= 3)
                        break;
                }
                fprintf(stderr, "[ctlvt] scanned for 0x%llx: %d hit(s)\n",
                        (unsigned long long)want[w], hits);
            }
        }
    }
}


/* The module's own begin, `0x402ecff0(module)` (disassembled 2026-12-13 (ma)):
 *
 *     0x402ecfe0: cmpl $0x1,0x8(%rsi) / jne ret      the wrapper: only a message of type 1 enters
 *     0x402ecff0: cmpb $0x0,0x3c(%rbx)               already begun? then return
 *                 0x38 += 1, and begin at 0x402ed00c when the old value was not negative
 *                 movb $0x1,0x3c(%rbx)              the "begun" byte the switch's gate reads
 *                 +0x28 = +0x10 (the realm)         and the two fields `p5`/`p3` read
 *                 +0x30 = lookup(realm,0x40c19318)->0xd0
 *                 app->vt[0x420](), then that object's vt[0x40](name 0x4096344c)
 *                 0x402ed061: jmp 0x40178c70        App::startLoad(record) - the load starts here
 *
 * So the begin is the module's own transition: it sets `+0x3c`, arms `+0x30`/`+0x28`, and starts the
 * load as its last act. The port used to call `App::startLoad` (`0x40178c70`) directly, which skipped
 * every one of those fields; the switch's gate `0x402ece70` reads them (`p2`, `p3`, `p5`) and so can
 * never answer while they stay 0 (measured 2026-12-13 (lz)). Running the guest's own begin instead is
 * the same transition the original build takes, with the same `this` the switch passes to the gate.
 * The call is one-shot; a module whose realm is not published yet is retried on the next flip, and if
 * the begin's own tail does not reach `App::startLoad` the direct call still runs after 200 flips so
 * the load cannot be lost. `P2_LOAD_START=0` turns both off. */
static void front_module_begin(void)
{
    front_switch_watch();
    if (g_front_begin_state >= 2 || !g_front_app)
        return;
    /* No module found by the start's scan: the begin cannot run, so the load start is not lost with it.
     * A module the guest has not built yet is retried for a bounded time first. */
    if (!g_front_module) {
        static unsigned missing;
        if (missing++ < 200u)
            return;
        g_front_begin_state = 2;
        fprintf(stderr,
                "[frontmgr] no module for the switch's gate after %u flips: the begin cannot run "
                "(the load start is the app's own, not this step's)\n",
                missing);
        return;
    }
    const uint64_t app = g_front_app, module = g_front_module;
    if (!front_mapped(app, 0x40) || !front_mapped(module, 0x40))
        return;
    const char *ls = getenv("P2_LOAD_START");
    if (ls && *ls == '0') {
        g_front_begin_state = 2;
        return;
    }
    if (!g_front_begin_state) {
        /* The begin's first read is `[this+0x10]`, the realm it resolves the loading record in. A
         * module that does not carry one yet is not begun: the next flip tries again. */
        const uint64_t realm = *(volatile uint64_t *)(uintptr_t)(module + 0x10);
        if (!realm || !front_mapped(realm, 0x10))
            return;
        const uint64_t rec = p2_hle_call_guest(0x402df5d0ull, realm, 0x40c19318ull);
        if (!rec) {
            /* A 0 from the map lookup is a reason to wait, not to give up: the record is registered by
             * the guest's own per-frame code (the same code that builds the module object), so giving
             * up on the first 0 loses the app's own begin for the rest of the run even when the record
             * appears on a later flip. The budget is the one the module wait already uses. */
            static unsigned no_record;
            if (p2_front_wait(no_record++, 200u))
                return;
            g_front_begin_state = 2;
            fprintf(stderr,
                    "[frontmgr] module begin 0x402ecff0 skipped after %u flips: realm 0x%llx resolves "
                    "no loading record\n",
                    no_record, (unsigned long long)realm);
            return;
        }
        g_front_begin_state = 1;
        const uint64_t ret = p2_hle_call_guest(0x402ecff0ull, module, 0);
        fprintf(stderr,
                "[frontmgr] module begin 0x402ecff0(module 0x%llx) ret 0x%llx -> +0x38=%d +0x3c=%d "
                "+0x28=0x%llx +0x30=0x%llx record 0x%llx app+0xad0=%u app+0x6ee=%u\n",
                (unsigned long long)module, (unsigned long long)ret,
                front_mapped(module + 0x38, 4) ? *(volatile int *)(uintptr_t)(module + 0x38) : -1,
                front_mapped(module + 0x3c, 1) ? (int)*(volatile unsigned char *)(uintptr_t)(module + 0x3c) : -1,
                (unsigned long long)(front_mapped(module + 0x28, 8)
                                         ? *(volatile uint64_t *)(uintptr_t)(module + 0x28)
                                         : 0),
                (unsigned long long)(front_mapped(module + 0x30, 8)
                                         ? *(volatile uint64_t *)(uintptr_t)(module + 0x30)
                                         : 0),
                (unsigned long long)rec,
                front_mapped(app + 0xad0, 1) ? (unsigned)*(volatile unsigned char *)(uintptr_t)(app + 0xad0) : 0u,
                front_mapped(app + 0x6ee, 1) ? (unsigned)*(volatile unsigned char *)(uintptr_t)(app + 0x6ee) : 0u);
        return;
    }
    /* No second `App::startLoad` here. The begin's tail already is `jmp 0x40178c70(record)`, and the
     * load also finishes without this step (measured in (lz): the edge at flip 392, `+0xb8e` 0 -> 1); a
     * direct call from the flip path returns garbage in `rax` and leaves `app+0xad0` at 0
     * (`0x40178c70`'s own guards), so calling it again only risks a second load. */
    g_front_begin_state = 2;
    (void)app;
}

static void front_manager_start(void)
{
    front_gate_terms_watch();
    static int done;
    static unsigned tries;
    static uint64_t cached_app, cached_realm, cached_obj;
    if (done)
        return;
    /* The realm is cached and the retries are bounded: while the start is deferred this runs on every
     * flip, and the realm search walks the guest's mappings, so an unbounded repeat would pay that cost
     * on every frame of the run (2026-12-11 (dv)). */
    if (tries >= 600u && cached_app && cached_realm) {
        done = 1;
        fprintf(stderr, "[frontmgr] giving up after %u deferrals: no front-end scene name\n", tries);
        return;
    }
    tries++;
    const uint64_t app = cached_app ? cached_app
                                    : *(volatile uint64_t *)(uintptr_t)P2_APP_GLOBAL;
    if (!app)
        return;
    cached_app = app;
    g_front_app = app;
    const uint64_t realm = cached_realm ? cached_realm : front_manager_realm();
    if (!realm)
        return;
    cached_realm = realm;
    uint64_t *obj = (uint64_t *)(uintptr_t)cached_obj;
    if (!obj) {
        obj = (uint64_t *)p2_heap_alloc(0x100, 16);
        if (!obj) {
            fprintf(stderr, "[frontmgr] no guest heap for the manager instance\n");
            return;
        }
        cached_obj = (uint64_t)(uintptr_t)obj;
        memset(obj, 0, 0x100);
        obj[0] = P2_CLASS_VT;
        *(uint64_t *)((uintptr_t)obj + 0x10) = realm;
        fprintf(stderr, "[frontmgr] app=0x%llx realm=0x%llx instance=0x%llx\n",
                (unsigned long long)app, (unsigned long long)realm, (unsigned long long)cached_obj);
    }
    done = 1;
    const uint64_t found = p2_hle_call_guest(0x402df5d0ull, realm, P2_SCENE_TYPE);
    if (!found)
        return; /* the realm does not resolve the scene type: the start would return early */
    /* The framework's `+0x38` is the front-end scene name and it stays 0, so the start is deferred. Arm
     * the range write watch on that slot: any guest store to it is then reported with the storing guest
     * address and the import it happened in, which names the writer or proves there is none
     * (2026-12-11 (dw), read-only). */
    {
        const uint64_t single0 = *(volatile uint64_t *)(uintptr_t)0x40d1d5a8ull;
        const uint64_t fw0 = single0 ? *(volatile uint64_t *)(uintptr_t)(single0 + 0x40) : 0;
        static int armed;
        if (fw0 && !armed) {
            const uintptr_t slot = (uintptr_t)fw0 + 0x38;
            if (p2_watch_write_range(slot & ~(uintptr_t)7, 8, "framework-scene-name"))
                armed = 1;
        }
    }
    /* Why the start's name lookup can fail: it asks `[app+0x900]`'s vtable slot 0x70 for the front-end
     * scene name and falls back to `[app+0xaf0]`. Print the chain once so a NULL is named, not guessed. */
    static int chain_told;
    if (!chain_told++) {
        const uint64_t svc = *(volatile uint64_t *)(uintptr_t)(app + 0x900);
        const uint64_t vt = svc ? *(volatile uint64_t *)(uintptr_t)svc : 0;
        const uint64_t slot70 = vt ? *(volatile uint64_t *)(uintptr_t)(vt + 0x70) : 0;
        fprintf(stderr,
                "[frontmgr] name chain: [app+0x900]=0x%llx vt=0x%llx slot70=0x%llx [app+0xaf0]=0x%llx "
                "[app+0x30]=0x%llx [app+0x920]=0x%llx\n",
                (unsigned long long)svc, (unsigned long long)vt, (unsigned long long)slot70,
                (unsigned long long)*(volatile uint64_t *)(uintptr_t)(app + 0xaf0),
                (unsigned long long)*(volatile uint64_t *)(uintptr_t)(app + 0x30),
                (unsigned long long)*(volatile uint64_t *)(uintptr_t)(app + 0x920));
    }
    /* The start reads the front-end scene name through the guest's own `0x40178c30(app)` and
     * dereferences it at 0x402f6244. The app fills that name in as its boot proceeds, so the guest
     * function itself decides when the start can be entered: while it answers NULL the call is
     * deferred, which is what the original order does too (2026-12-11 (du)). */
    /* The resolve that the start performs is a linear scan (`0x405f1510`): for i in 0..3 it takes
     * `[container+8+i*8]` where container = `[app+0x30]`, calls that entry's vtable slot `0x10`, and
     * compares the result with the name by identity. So the name the container accepts is the key one
     * of its own four entries returns. Ask each entry for its key with the guest's own code and write
     * that key into `[framework+0x38]`: every byte is guest data, read and produced by guest code
     * (2026-12-11 (eb)). */
    {
        const uint64_t single = *(volatile uint64_t *)(uintptr_t)0x40d1d5a8ull;
        const uint64_t fw = single ? *(volatile uint64_t *)(uintptr_t)(single + 0x40) : 0;
        const uint64_t container = *(volatile uint64_t *)(uintptr_t)(app + 0x30);
        static int key_told;
        /* The framework pointer comes from the guest's singleton (`0x40d1d5a8` -> `[+0x40]`) and is
         * re-read every flip; a pointer the guest has already retired must not become a write target.
         * Measured 2026-12-13 (hg, under gdb): the unguarded write at this line faulted on a stale
         * `fw`, which stopped the run before the App update was ever reached. */
        if (fw && front_mapped(fw + 0x38, 8) && container &&
            !*(volatile uint64_t *)(uintptr_t)(fw + 0x38)) {
            for (unsigned i = 0; i < 4u; i++) {
                const uint64_t entry = *(volatile uint64_t *)(uintptr_t)(container + 8u + i * 8u);
                if (!entry)
                    continue;
                const uint64_t evt = *(volatile uint64_t *)(uintptr_t)entry;
                if (evt < 0x40c04000ull || evt >= 0x40c49000ull)
                    continue;
                const uint64_t keyfn = *(volatile uint64_t *)(uintptr_t)(evt + 0x10);
                if (keyfn < 0x40000000ull || keyfn >= 0x40c04000ull)
                    continue;
                const uint64_t key = p2_hle_call_guest(keyfn, entry, 0);
                if (!key_told++)
                    fprintf(stderr, "[frontmgr] container entry #%u 0x%llx vt 0x%llx key 0x%llx\n", i,
                            (unsigned long long)entry, (unsigned long long)evt,
                            (unsigned long long)key);
                if (key) {
                    /* Is the key stable? The resolve calls slot 0x10 again and compares by identity,
                     * so a per-call allocation would never match (2026-12-11 (eb)). */
                    const uint64_t again = p2_hle_call_guest(keyfn, entry, 0);
                    static int stab_told;
                    if (!stab_told++)
                        fprintf(stderr, "[frontmgr] key stability: first 0x%llx second 0x%llx\n",
                                (unsigned long long)key, (unsigned long long)again);
                    /* The app owns this word, so the port's substitute is visible in the log instead of
                     * being silent: measured 2026-12-13 (jl), the app publishes its own record before the
                     * first flip and the guest clears the word at flip 395 when the load starts, and
                     * removing this store stalls the run (0.1 flips/s, out/logs/iy1.log), so the store
                     * stays until the app's own scene name is available to its start. The value is read
                     * back below so the log never claims a value the guest does not see. */
                    *(uint64_t *)(uintptr_t)(fw + 0x38) = key;
                    /* Read the field back at once and say whether the app kept it. The app also owns
                     * this word, so a write that does not survive names the object as either retired or
                     * rewritten, instead of leaving a log line that claims a value the guest never sees.
                     * Measured 2026-12-13 (io): the next flip's read of the same word is 0 even though
                     * no later store into it was reported by the write watch. */
                    const uint64_t back =
                        front_mapped(fw + 0x38, 8) ? *(volatile uint64_t *)(uintptr_t)(fw + 0x38) : 0;

                    const uint64_t single2 = *(volatile uint64_t *)(uintptr_t)0x40d1d5a8ull;
                    const uint64_t cur2 = single2 && front_mapped(single2 + 0x40, 8)
                                              ? *(volatile uint64_t *)(uintptr_t)(single2 + 0x40)
                                              : 0;
                    fprintf(stderr,
                            "[frontmgr] scene key 0x%llx from entry #%u written to 0x%llx, reads back "
                            "0x%llx%s (framework now 0x%llx)\n",
                            (unsigned long long)key, i, (unsigned long long)(fw + 0x38),
                            (unsigned long long)back, back == key ? "" : " - NOT KEPT",
                            (unsigned long long)cur2);
                    break;
                }
            }
        }
    }
    const uint64_t name = p2_hle_call_guest(0x40178c30ull, app, 0);
    if (!name) {
        static int deferred;
        if (deferred++ < 3) {
            /* `0x40448030` reads the app singleton `0x40d1d5a8`, then `[singleton+0x40]`, then that
             * object's vtable slot 0x70, which answers NULL for the whole run: the front-end scene
             * is never pushed. Print the chain so the missing writer is named. */
            const uint64_t single = *(volatile uint64_t *)(uintptr_t)0x40d1d5a8ull;
            const uint64_t cur = single ? *(volatile uint64_t *)(uintptr_t)(single + 0x40) : 0;
            const uint64_t cvt = cur ? *(volatile uint64_t *)(uintptr_t)cur : 0;
            const uint64_t cvt70 = cvt ? *(volatile uint64_t *)(uintptr_t)(cvt + 0x70) : 0;
            fprintf(stderr,
                    "[frontmgr] start deferred: app has no scene name yet (singleton=0x%llx "
                    "[+0x40]=0x%llx vt=0x%llx slot70=0x%llx)\n",
                    (unsigned long long)single, (unsigned long long)cur, (unsigned long long)cvt,
                    (unsigned long long)cvt70);
        }
        done = 0;
        return;
    }
    fprintf(stderr, "[frontmgr] scene name object 0x%llx\n", (unsigned long long)name);
    /* Who writes the arm flag: the start sets `+0x50 = 1` at `0x402f6267`; a later path may clear it.
     * The range watch names every store with its guest caller (2026-12-11 (eb)). */
    p2_watch_write_range(((uintptr_t)obj + 0x50) & ~(uintptr_t)7, 8, "mgr-armed");
    /* Ask the guest's own resolve exactly what the start asks it, with the same container and name, so
     * a zero answer here is the guest's answer and not an inference (2026-12-11 (eb)). */
    {
        const uint64_t container = *(volatile uint64_t *)(uintptr_t)(app + 0x30);
        const uint64_t res = p2_hle_call_guest(0x405f1510ull, container, name);
        fprintf(stderr, "[frontmgr] resolve 0x405f1510(container 0x%llx, name 0x%llx) = 0x%llx\n",
                (unsigned long long)container, (unsigned long long)name,
                (unsigned long long)res);
    }
    p2_hle_call_guest(P2_MANAGER_START, (uint64_t)(uintptr_t)obj, 0);
    /* Measured and reverted (2026-12-11 (eb)): pointing `[ctl+0x60]` at the armed instance makes the
     * gate read `mgr_vt=0x40c2f000` / `mgr_state=1`, but the next 40 s run crashes (exit 139) and the
     * capture holds cleared frames only - the word the app keeps there is also what its presenter uses,
     * so overwriting it is not faithful. The instance is left armed and the gate untouched. */
    fprintf(stderr, "[frontmgr] start 0x%llx on 0x%llx -> armed(+0x50)=%d, name at +0x20=0x%llx\n",
            (unsigned long long)P2_MANAGER_START, (unsigned long long)(uintptr_t)obj,
            *(volatile int *)((uintptr_t)obj + 0x50),
            (unsigned long long)*(volatile uint64_t *)((uintptr_t)obj + 0x20));
    /* What the gate `0x402ece70` actually asks (disassembled 2026-12-11 (ec)): with r14 = its argument
     * (`[switch+0x80]`, the module, vtable 0x40c2ef80) it computes
     *   p1 = 0x40178c60(lookup([r14+0x10], type 0x40c1f090))   (a byte at +0x6ee)
     *   p2 = [r14+0x3c] != 0
     *   p3 = [r14+0x30] ? [r14+0x30]->[0x8] ? that->vt[0x40]() : 0 : 0
     *   p4 = app->[0xb8e] == 0
     *   p5 = 0x402ac130(lookup([r14+0x28], type 0x40c19318))
     * and returns p1 && p2 && (p3 || p4) && p5. Evaluate them on the live module so the failing term is
     * named instead of guessed. */
    {
        /* The gate's argument is the module `[switch+0x80]`, and the switch is the object with vtable
         * 0x40c2fd70 whose mode at +0x220 is one of 0..7 (the values `0x403000a0`'s jump table covers).
         * The module must then carry vtable 0x40c2ef80, which is the class `[gate] present` prints. */
        /* The real module is the argument the guest itself passes to the gate: `P2_CODE_COUNT=402ece70`
         * records rdi at that address in the fault handler (`p2_code_count_last()`), so prefer it over a
         * predicate match and fall back only when it is not a module (2026-12-11 (ee)). */
        extern uintptr_t p2_code_count_last(void);
        uint64_t module = 0;
        /* The switch object itself, when the predicate match finds it: its state-2 wait is the one
         * question the port has not answered on live data yet (measured 2026-12-13 (lz)). */
        uint64_t sw_obj = 0;
        {
            const uint64_t lr = (uint64_t)p2_code_count_last();
            if (lr && front_mapped(lr, 0x40) &&
                *(volatile uint64_t *)(uintptr_t)lr == 0x40c2ef80ull)
                module = lr;
        }
        if (module)
            fprintf(stderr, "[frontmgr] module from gate rdi: 0x%llx\n", (unsigned long long)module);
        FILE *maps = fopen("/proc/self/maps", "r");
        char line[512];
        while (maps && fgets(line, sizeof(line), maps) && !module) {
            unsigned long long lo = 0, hi = 0;
            char perms[8] = {0};
            if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3)
                continue;
            if (perms[0] != 'r' || perms[1] != 'w')
                continue;
            for (unsigned long long a = lo; a + 0x228 <= hi; a += 8) {
                if (*(volatile uint64_t *)(uintptr_t)a != 0x40c2fd70ull)
                    continue;
                if (*(volatile unsigned int *)(uintptr_t)(a + 0x220) > 7u)
                    continue;
                const uint64_t m = *(volatile uint64_t *)(uintptr_t)(a + 0x80);
                if (!m || !front_mapped(m, 0x40))
                    continue;
                if (*(volatile uint64_t *)(uintptr_t)m != 0x40c2ef80ull)
                    continue;
                module = m;
                sw_obj = a;
                break;
            }
        }
        if (maps)
            fclose(maps);
        /* The load is no longer started from here: `App::startLoad` (`0x40178c70`) is the *tail* of the
         * module's own begin (`0x402ecff0` -> `0x402ed061: jmp 0x40178c70`), so the begin below starts
         * it after it has set `+0x3c`/`+0x30`/`+0x28`. Calling the two separately spawned a load thread
         * for a module that never begun, and the switch's gate reads those fields (2026-12-13 (ma)). */
        g_front_switch = sw_obj;
        g_front_module = module;
        g_front_app = app;
        if (module) {
            const uint64_t o10 = *(volatile uint64_t *)(uintptr_t)(module + 0x10);
            const uint64_t rec = p2_hle_call_guest(0x402df5d0ull, o10, 0x40c1f090ull);
            const int p1 = (rec && front_mapped(rec + 0x6ee, 1))
                               ? (int)*(volatile unsigned char *)(uintptr_t)(rec + 0x6ee)
                               : -1;
            const int p2 = front_mapped(module + 0x3c, 1)
                               ? (*(volatile unsigned char *)(uintptr_t)(module + 0x3c) ? 1 : 0)
                               : -1;
            /* `p3` is evaluated the way the gate evaluates it: read the slot first and call it only when it
             * is a non-null guest address, so a null slot reports 0 instead of faulting (2026-12-11 (eg)). */
            /* `p3` and `p5` read fields that only the module begin writes (`+0x30`, `+0x28`), so when
             * the begin has not run (`p2 == 0`) both are structurally 0 and no guest call is needed.
             * Calling them every frame from the flip path once the load thread is running faulted in
             * `p2_import_call` (measured 2026-12-11 (eh): exit 139, host address 0x7f3c19a12208), so the
             * calls happen only when `p2` says the begin ran (2026-12-11 (eh)). */
            int p3 = 0;
            uint64_t p3_slot = 0, p3_ifc = 0, p3_vt = 0;
            if (p2 == 1) {
                const uint64_t o30 = front_mapped(module + 0x30, 8)
                                         ? *(volatile uint64_t *)(uintptr_t)(module + 0x30)
                                         : 0;
                if (o30 && front_mapped(o30 + 8, 8)) {
                    p3_ifc = *(volatile uint64_t *)(uintptr_t)(o30 + 8);
                    if (p3_ifc && front_mapped(p3_ifc, 8)) {
                        p3_vt = *(volatile uint64_t *)(uintptr_t)p3_ifc;
                        if (p3_vt && front_mapped(p3_vt + 0x40, 8))
                            p3_slot = *(volatile uint64_t *)(uintptr_t)(p3_vt + 0x40);
                        if (p3_slot && p3_slot >= 0x40000000ull && p3_slot < 0x41000000ull)
                            p3 = p2_hle_call_guest(p3_slot, p3_ifc, 0) ? 1 : 0;
                    }
                }
            }
            const int p4 = front_mapped(app + 0xb8e, 1)
                               ? (*(volatile unsigned char *)(uintptr_t)(app + 0xb8e) == 0 ? 1 : 0)
                               : -1;
            int p5 = 0;
            if (p2 == 1) {
                const uint64_t o28 = front_mapped(module + 0x28, 8)
                                         ? *(volatile uint64_t *)(uintptr_t)(module + 0x28)
                                         : 0;
                if (o28) {
                    const uint64_t rec5 = o28 == o10 ? 0 : p2_hle_call_guest(0x402df5d0ull, o28, 0x40c19318ull);
                    if (rec5)
                        p5 = p2_hle_call_guest(0x402ac130ull, rec5, 0) ? 1 : 0;
                }
            }
            /* Printed again whenever the vector changes, so the same run carries the before/after
             * measurement: one line while the load is unfinished and another after it completes
             * (2026-12-11 (eh)). */
            static int last_terms = -1;
            const int terms = p1 | (p2 << 5) | (p3 << 10) | (p4 << 15) | (p5 << 20);
            static unsigned seen;
            seen++;
            if (terms == last_terms && (seen % 300u) != 0)
                goto switch_watch;
            last_terms = terms;
            fprintf(stderr,
                    "[frontmgr] gate terms: module 0x%llx p1=%d p2=%d p3=%d p4=%d p5=%d"
                    " p3(slot=0x%llx ifc=0x%llx vt=0x%llx) rec=0x%llx app=0x%llx loaded=%d seen=%lu\n",
                    (unsigned long long)module, p1, p2, p3, p4, p5,
                    (unsigned long long)p3_slot, (unsigned long long)p3_ifc,
                    (unsigned long long)p3_vt, (unsigned long long)rec,
                    (unsigned long long)app,
                    front_mapped(app + 0x6ee, 1)
                        ? (int)*(volatile unsigned char *)(uintptr_t)(app + 0x6ee)
                        : -1,
                    (unsigned long)seen);
        switch_watch:;
            /* The switch's state machine is watched per flip by `front_switch_watch()` (called from the
             * submit path), not from this one-shot start: the gate's terms only settle once the load has
             * finished and the module has begun, both of which happen long after this call
             * (measured 2026-12-13 (ma)). */
            front_switch_watch();
            /* `+0x6ee` is written by the guest's own routine `0x4039f810`: it calls `record->vt[0x98]()`
             * and then stores 1 at `record+0x6ee` (disassembled). Its argument is the owner whose `+0x8`
             * is that record, so find the owner by predicate and run the guest routine instead of
             * writing the byte (2026-12-11 (ed)). */
            const char *gi = getenv("P2_GATE_INIT");
            const int gate_init = gi && *gi && *gi != '0';
            if (gate_init && rec && p1 == 0 && front_mapped(rec + 0x6ee, 2)) {
                uint64_t owner = 0;
                FILE *m2 = fopen("/proc/self/maps", "r");
                char l2[512];
                while (m2 && fgets(l2, sizeof(l2), m2) && !owner) {
                    unsigned long long lo = 0, hi = 0;
                    char perms[8] = {0};
                    if (sscanf(l2, "%llx-%llx %7s", &lo, &hi, perms) != 3)
                        continue;
                    if (perms[0] != 'r' || perms[1] != 'w')
                        continue;
                    for (unsigned long long a = lo; a + 0x10 <= hi; a += 8) {
                        if (!front_mapped(a, 0x10))
                            continue;
                        /* The first match in map order is a stack temporary (`0x207eff40`), and calling
                         * `0x4039f810` on it is what faulted later at guest `0x407a018a`. The real owner
                         * is a heap object, so the guest stack window is skipped (2026-12-11 (ef)). */
                        if (a >= 0x20000000ull && a < 0x20800000ull)
                            continue;
                        if (*(volatile uint64_t *)(uintptr_t)(a + 8) != rec)
                            continue;
                        const uint64_t ovt = *(volatile uint64_t *)(uintptr_t)a;
                        if (ovt < 0x40c04000ull || ovt >= 0x40c49000ull)
                            continue;
                        owner = a;
                        break;
                    }
                }
                if (m2)
                    fclose(m2);
                if (owner) {
                    p2_hle_call_guest(0x4039f810ull, owner, 0);
                    const int after = (int)*(volatile unsigned char *)(uintptr_t)(rec + 0x6ee);
                    fprintf(stderr,
                            "[frontmgr] record 0x%llx owner 0x%llx: ran 0x4039f810, +0x6ee %d -> %d\n",
                            (unsigned long long)rec, (unsigned long long)owner, p1, after);
                } else {
                    fprintf(stderr, "[frontmgr] record 0x%llx: no owner with +0x8 = record\n",
                            (unsigned long long)rec);
                }
            }
            /* `0x402ecff0(module)` is the module's own begin routine (disassembled): it returns early
             * when `[module+0x3c]` is already set, otherwise bumps `[module+0x38]`, stores 1 at
             * `[module+0x3c]`, sets `[module+0x28] = [module+0x10]`, resolves type `0x40c19318` and
             * copies the record's `+0xd0` into `[module+0x30]` - which is exactly what the gate's terms
             * p2 and p3 read. Run it instead of writing those fields (2026-12-11 (ed)). */
            if (gate_init && front_mapped(module + 0x40, 1) &&
                *(volatile unsigned char *)(uintptr_t)(module + 0x3c) == 0) {
                const uint64_t o10m = *(volatile uint64_t *)(uintptr_t)(module + 0x10);
                if (o10m && front_mapped(o10m, 8)) {
                    p2_hle_call_guest(0x402ecff0ull, module, 0);
                    const int a2 = (int)*(volatile unsigned char *)(uintptr_t)(module + 0x3c);
                    const uint64_t o30n = *(volatile uint64_t *)(uintptr_t)(module + 0x30);
                    int a3 = -1;
                    if (o30n && front_mapped(o30n + 8, 8)) {
                        const uint64_t sub = *(volatile uint64_t *)(uintptr_t)(o30n + 8);
                        if (sub && front_mapped(sub, 8)) {
                            const uint64_t svt = *(volatile uint64_t *)(uintptr_t)sub;
                            if (svt >= 0x40000000ull && svt < 0x40c04000ull) {
                                const uint64_t f40 = *(volatile uint64_t *)(uintptr_t)(svt + 0x40);
                                if (f40 >= 0x40000000ull && f40 < 0x40c04000ull)
                                    a3 = (int)p2_hle_call_guest(f40, sub, 0) & 0xff;
                            }
                        }
                    }
                    const uint64_t o30p = *(volatile uint64_t *)(uintptr_t)(module + 0x30);
                    const uint64_t subp = (o30p && front_mapped(o30p + 8, 8))
                                              ? *(volatile uint64_t *)(uintptr_t)(o30p + 8) : 0;
                    const uint64_t svtp = (subp && front_mapped(subp, 8))
                                              ? *(volatile uint64_t *)(uintptr_t)subp : 0;
                    const uint64_t f40p = (svtp >= 0x40000000ull && svtp < 0x40c04000ull)
                                              ? *(volatile uint64_t *)(uintptr_t)(svtp + 0x40) : 0;
                    const int gate = (int)p2_hle_call_guest(0x402ece70ull, module, 0) & 0xff;
                    fprintf(stderr,
                            "[frontmgr] after 0x402ecff0: p2=%d p3=%d gate=%d | p3 chain m30=0x%llx sub=0x%llx "
                            "svt=0x%llx f40=0x%llx\n",
                            a2, a3, gate, (unsigned long long)o30p, (unsigned long long)subp,
                            (unsigned long long)svtp, (unsigned long long)f40p);
                }
            }
        }
    }
}

/* sceGnmSubmitAndFlipCommandBuffers(uint32_t count, uint32_t *dcbAddr, uint32_t *dcbSize,
 *   uint32_t *ccbAddr, uint32_t *ccbSize, uint32_t videoOutHandle, uint32_t bufferIndex,
 *   uint32_t flipMode, int64_t flipArg)
 *
 * The presentation call this guest actually makes: nine arguments, so bufferIndex,
 * flipMode and flipArg arrive on the guest's stack and are read from where the
 * trampoline recorded it (p2_guest_stack_word). The submission is retired and then
 * the buffer the guest named is presented through the same path
 * sceVideoOutSubmitFlip uses, which is what makes the flip real: the status count
 * moves, the frame is written out, and the flip event wakes the queue. */
static uint64_t h_gnm_submit_and_flip(uint64_t count, uint64_t dcbs, uint64_t dcb_sizes,
                                      uint64_t ccbs, uint64_t ccb_sizes, uint64_t vo_handle)
{
    const double hle_t0 = xform_now_cpu_ms();
    front_manager_start();
    const double hle_ta = xform_now_cpu_ms();
    front_module_begin();
    const double hle_t1 = xform_now_cpu_ms();
    g_last_front_ms = hle_ta - hle_t0;
    g_last_front2_ms = hle_t1 - hle_ta;
    p2_guest_call_lock(1);
    const int retired_flip = gnm_retire(count, dcbs, dcb_sizes, ccbs, ccb_sizes);
    p2_guest_call_lock(0);
    const double hle_t2 = xform_now_cpu_ms();
    g_last_retire_ms = hle_t2 - hle_t1;
    g_last_submit_hle_ms = hle_t2 - hle_t0;
    if (retired_flip < 0)
        return 0x80D11000ull;
    /* The guest stores the first two stack arguments with a 32-bit move
     * (`mov %r12d,(%rsp)` / `mov %r13d,8(%rsp)` at guest 0x671e99 and 0x671e94), so
     * only their low halves are meaningful and the high halves hold whatever the
     * frame had there; the third is a full 64-bit flipArg. Masking is what keeps a
     * stale high half from becoming a buffer index. */
    uint64_t buf = 0, mode = 0, arg = 0;
    if (!p2_guest_stack_word(0, &buf))
        return 0x80D11000ull;
    p2_guest_stack_word(1, &mode);
    p2_guest_stack_word(2, &arg);
    buf = (uint32_t)buf;
    mode = (uint32_t)mode;
    int rc = p2_vo_present_flip(vo_handle, (uint32_t)buf, (int64_t)arg);
    passes_flush();
    if (getenv("P2_GPU_UI_TRACE")) {
        /* Which guest frame this submission belongs to: the flip's own draw count, the draws the
         * submission retired, and the caller words the guest stack holds. `p2_guest_active_caller()`
         * answers 0x671 for this call because the import arrives through a call thunk, so the words
         * are printed raw instead of guessed as an address (2026-12-11 (di)). */
        static unsigned long submits;
        fprintf(stderr, "[submit] flip #%u at draw %lu, caller 0x%llx, stack 4..8",
                (unsigned)submits++, g_xf.draws, (unsigned long long)p2_guest_active_caller());
        for (unsigned k = 4u; k < 9u; k++) {
            uint64_t v = 0;
            fprintf(stderr, "%s%llx", p2_guest_stack_word(k, &v) ? " " : " -",
                    (unsigned long long)v);
        }
        fprintf(stderr, "\n");
    }
    if (gnm_log()) {
        uint64_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
        p2_guest_stack_word(0, &w0);
        p2_guest_stack_word(1, &w1);
        p2_guest_stack_word(2, &w2);
        p2_guest_stack_word(3, &w3);
        fprintf(stderr, "[gnm] sceGnmSubmitAndFlip(count %llu, port %llu, buffer %llu, mode %llu, "
                        "arg %lld) from guest 0x%llx stack [0x%llx 0x%llx 0x%llx 0x%llx] -> %d\n",
                (unsigned long long)count, (unsigned long long)vo_handle,
                (unsigned long long)buf, (unsigned long long)mode, (long long)arg,
                (unsigned long long)p2_guest_active_caller(), (unsigned long long)w0,
                (unsigned long long)w1, (unsigned long long)w2, (unsigned long long)w3, rc);
    }
    return rc == 0 ? 0 : 0x80D11010ull;
}

/* sceGnmAreSubmitsAllowed(): whether the guest may submit more work right now. This
 * runtime retires a submission as it arrives, so nothing is ever backed up and the
 * answer is yes. It is a real answer to the question the guest asks, not a
 * colouring of a failure. */
static uint64_t h_gnm_are_submits_allowed(uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                                          uint64_t e, uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    return 1;
}

const p2_hle_export p2_hle_gnmdriver[] = {
    {"libSceGnmDriver", 0x6F4C729659D563F2ull, "sceGnmAddEqEvent", h_gnm_add_eq_event},
    {"libSceGnmDriver", 0xCAF67BDEE414AAB9ull, "sceGnmSubmitDone", h_gnm_submit_done},
    {"libSceGnmDriver", 0xCF0634615F754D32ull, "sceGnmSubmitCommandBuffers",
     h_gnm_submit_command_buffers},
    {"libSceGnmDriver", 0xC5BC4D6AD6B0A217ull, "sceGnmSubmitAndFlipCommandBuffers",
     h_gnm_submit_and_flip},
    {"libSceGnmDriver", 0x21D7DFC1FDF287CBull, "sceGnmDrawInitDefaultHardwareState",
     h_draw_init_default_state},
    {"libSceGnmDriver", 0x6D055DE58CC26A5Dull, "sceGnmSetPsShader", h_gnm_set_ps_shader},
    {"libSceGnmDriver", 0x8008429FA5225386ull, "sceGnmSetVsShader", h_gnm_set_vs_shader},
    {"libSceGnmDriver", 0x1541C6F2C437479Full, "sceGnmSetEsShader", h_gnm_set_es_shader},
    {"libSceGnmDriver", 0x54936316DAA2179Cull, "sceGnmSetHsShader", h_gnm_set_hs_shader},
    {"libSceGnmDriver", 0xBDC91DCDB438E922ull, "sceGnmSetLsShader", h_gnm_set_ls_shader},
    {"libSceGnmDriver", 0x29796D9C2C042474ull, "sceGnmSetCsShader", h_gnm_set_cs_shader},
    {"libSceGnmDriver", 0x509C0DB8C05C5009ull, "sceGnmSetGsShader", h_gnm_set_gs_shader},
    {"libSceGnmDriver", 0x8E222DCD2EBEDB68ull, "sceGnmInsertSetMarker", h_marker_set},
    {"libSceGnmDriver", 0x6A3DCBFE26859B29ull, "sceGnmInsertSetColorMarker", h_marker_set},
    {"libSceGnmDriver", 0x5B512D8FF8E55BB6ull, "sceGnmInsertPushMarker", h_marker_push},
    {"libSceGnmDriver", 0x68F2192535C2F9C5ull, "sceGnmInsertPushColorMarker", h_marker_push},
    {"libSceGnmDriver", 0xEEA65536012EF926ull, "sceGnmInsertPopMarker", h_marker_pop},
    {"libSceGnmDriver", 0xD6A5CB1C8A5138F1ull, "sceGnmInsertWaitFlipDone",
     h_insert_wait_flip_done},
    {"libSceGnmDriver", 0x80E6CE0E58BF387Full, "sceGnmRequestFlipAndSubmitDone",
     h_request_flip_and_submit_done},
    {"libSceGnmDriver", 0x3D54FE7EEA12F605ull, "sceGnmDeleteEqEvent", h_gnm_delete_eq_event},
    {"libSceGnmDriver", 0x528618D0358C0B45ull, "sceGnmGetEqEventType", h_gnm_get_eq_event_type},
    {"libSceGnmDriver", 0x6D7E486D1BC40979ull, "sceGnmDingDong", h_gnm_ding_dong},
    {"libSceGnmDriver", 0x881B7739ED342AF7ull, "sceGnmFlushGarlic", h_gnm_flush_garlic},
    {"libSceGnmDriver", 0x8823BCD38660CDD0ull, "sceGnmValidateCommandBuffers",
     h_gnm_validate_command_buffers},
    {"libSceGnmDriver", 0x8E0DF7AC428B7D5Bull, "sceGnmIsUserPaEnabled", h_gnm_is_user_pa_enabled},
    {"libSceGnmDriver", 0xDBDA0ABCA5F3119Aull, "sceGnmMapComputeQueue", h_gnm_map_compute_queue},
    {"libSceGnmDriver", 0x02B4A0FD31A29E19ull, "sceGnmUnmapComputeQueue",
     h_gnm_unmap_compute_queue},
    {"libSceGnmDriver", 0xDBA3CCE4CCE5F337ull, "sceGnmLogicalCuIndexToPhysicalCuIndex",
     h_gnm_logical_cu_index},
    {"libSceGnmDriver", 0x454EF891E93F3747ull, "sceGnmLogicalCuMaskToPhysicalCuMask",
     h_gnm_logical_cu_mask},
    {"libSceGnmDriver", 0x6F4F0082D3E51CF8ull, "sceGnmAreSubmitsAllowed",
     h_gnm_are_submits_allowed},

    {NULL, 0, NULL, NULL},
};

/* The guest's own draw count, so a measurement point can be named in guest state (the
 * command stream) instead of wall clock, which the guest cannot observe. */
unsigned long p2_gpu_draws(void)
{
    return g_xf.draws;
}

/* Packets decoded so far, the same coordinate in stream space as the draw count: a write watch
 * report can then say which draw and which packet the store sits between. */
unsigned long long p2_gpu_packets(void)
{
    return g_packet_seq;
}
