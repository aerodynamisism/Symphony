/* Implemented PS4 exports.
 *
 * A guest import reaches `p2_import_call()` with the six integer argument
 * registers intact; that function resolves the import to a library and a NID
 * from the game's own tables, looks the pair up here, and calls the handler with
 * those arguments in order. Nothing is emulated: the handler is ordinary C that
 * the game's own code called, the way Wine implements a Win32 API.
 *
 * A NID is the canonical form every public database prints (big-endian hex of
 * the eight hash bytes), not the little-endian word the table stores; the loader
 * normalises it so a table entry can be copied straight out of ps4libdoc.
 */
#ifndef P2_RUNTIME_MODULES_H
#define P2_RUNTIME_MODULES_H

#include <stddef.h>
#include <stdint.h>

typedef uint64_t (*p2_hle_fn)(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                              uint64_t a6);

typedef struct {
    const char *library; /* as the image names it: "libc", "libkernel", ... */
    uint64_t nid;        /* canonical NID */
    const char *name;    /* the real export name, for the trace and the docs */
    p2_hle_fn fn;
} p2_hle_export;

/* An export whose value comes back in a floating-point register.
 *
 * SysV returns a double or float in xmm0 and a two-double struct in xmm0/xmm1;
 * the integer return path cannot carry that, so these live in their own table
 * that the dispatcher consults after the integer one misses. The handler gets
 * the same six integer arguments plus the guest's xmm0..xmm3 (the argument side,
 * where a double argument arrives), and returns raw bits for the result side: the
 * dispatcher moves them into xmm0/xmm1 unchanged, in registers, so nothing about
 * the integer trampoline changes. */
typedef struct {
    uint64_t f0; /* xmm0 bits */
    uint64_t f1; /* xmm1 bits */
} p2_fp_bits;

/* The guest's floating-point argument registers at the import site. SysV passes a
 * double in xmm0 independently of rdi..r9, so an export such as `_Sin` can only be
 * served if they are read before the handler runs. */
typedef struct {
    uint64_t xmm[4];
} p2_hle_fp_args;

typedef p2_fp_bits (*p2_hle_fp_fn)(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                                   uint64_t a6, const p2_hle_fp_args *regs);

typedef struct {
    const char *library;
    uint64_t nid;
    const char *name;
    p2_hle_fp_fn fn;
} p2_hle_fp_export;

/* An export that is a *data object*, not a function.
 *
 * A GOT slot for such an import must hold the object's address, so the guest can
 * read through it (see p2_dynlib_apply_data_slots). `object` is the address the
 * slot receives; what lives there is the export's own data. Serving this class as
 * a call stub is what handed the guest stub bytes to dereference (2026-12-06). */
typedef struct {
    const char *library;
    uint64_t nid;
    const char *name;
    const void *object;
} p2_hle_data_export;

/* Answers 1 and stores the object's address when the export is implemented. The address is the
 * host object itself: an ABI vtable's identity is its address point (`&_ZTV...E + 16`), which the
 * guest compares against what `typeid()` produces, so a copy would break the comparison
 * (tests/test_rtti.cpp). */
int p2_hle_lookup_data(const char *library, uint64_t nid, uint64_t *address);

/* NULL when the export is not implemented yet: the caller then answers 0 and
 * says so, which is how docs/MODULES.md's "unknown" status stays honest. */
const p2_hle_export *p2_hle_lookup(const char *library, uint64_t nid);

/* The guest descriptor table, owned by the file module (libkernel.c) and shared with
 * the socket module (libnet.c): a file and a socket are both guest descriptors, so
 * one number can never name both. `p2_guest_fd_host` answers the host descriptor or
 * -1; `p2_guest_fd_add` registers one and answers the guest fd or -1 (EMFILE for the
 * caller); `p2_guest_fd_drop` removes it and answers the host descriptor or -1. */
int p2_guest_fd_host(int fd);
int p2_guest_fd_add(int host_fd, const char *name);
int p2_guest_fd_drop(int fd);

/* The first up, non-loopback link's MAC, from the host's own interfaces (libnet.c).
 * Answers 1 and fills `mac` when there is one, 0 when there is not. Shared by
 * sceNetGetMacAddress and sceNetCtlGetInfo's ETHER_ADDR so they cannot disagree. */
int p2_host_mac(uint8_t mac[6]);

/* libSceErrorDialog: the dialog the engine opens when something fails, whose status
 * poll must reach FINISHED (see liberrordialog.c). */
extern const p2_hle_export p2_hle_errordialog[];
extern const p2_hle_export p2_hle_npwebapi[];
extern const p2_hle_export p2_hle_msgdialog[];
extern const p2_hle_export p2_hle_npcommerce[];

/* The signed-in identity and its NpId, shared with the NpWebApi context model. */
int p2_np_signed_in(void);
void p2_np_online_id_current(unsigned char out[20]);

/* libSceMsgDialog overlay presentation (libmsgdialog.c), called by the presenter. */
int p2_msgdialog_draw_rgba(uint8_t *pixels, uint32_t width, uint32_t height, uint32_t pitch);
int p2_msgdialog_overlay_text(char *out, size_t size);

/* libSceNet and the socket half of libScePosix (see libnet.c). */
extern const p2_hle_export p2_hle_libnet[];

/* libSceAjm: the batch API the guest's audio jobs go through (see libajm.c). */
extern const p2_hle_export p2_hle_ajm[];
void p2_ajm_stats(unsigned long *jobs, unsigned long *rejected);
const p2_hle_fp_export *p2_hle_lookup_fp(const char *library, uint64_t nid);

/* The composition's atlas-cache rule (libgnmdriver.c): re-decode an atlas that decoded to nothing
 * only when its memory now holds bytes and at most once every three seconds. */
int p2_compose_should_retry_empty_atlas(int has_bytes, double now_ms, double last_ms);

/* The composition's atlas-decode slicing rule (libgnmdriver.c): a 137.9 ms decode of a 4096x4096
 * atlas is spread over frames, one slice per frame, each slice bounded by P2_GPU_ATLAS_SLICE_MS. */
int p2_compose_slice_allowed(unsigned long flips, unsigned long last_flips, double now_ms,
                             double last_ms);
int p2_compose_slice_more(double spent_ms, double budget_ms);

/* The tables each module file provides; terminated by an entry with fn == NULL. */
extern const p2_hle_export p2_hle_libc[];
extern const p2_hle_export p2_hle_libkernel[];
extern const p2_hle_export p2_hle_fios2[];
extern const p2_hle_export p2_hle_videoout[];
extern const p2_hle_export p2_hle_netctl[];
extern const p2_hle_export p2_hle_libaudioout[];
extern const p2_hle_export p2_hle_gnmdriver[];
extern const p2_hle_export p2_hle_systemservice[];
extern const p2_hle_export p2_hle_userservice[];
extern const p2_hle_export p2_hle_pad[];
extern const p2_hle_fp_export p2_hle_libc_fp[];
extern const p2_hle_data_export p2_hle_libc_data[];
extern const p2_hle_data_export p2_hle_libkernel_data[];
/* The guest's C++ exception ABI (__cxa_*, _Unwind_Resume, the regex throw). */
extern const p2_hle_export p2_hle_ehexcept[];
/* The dialog libraries the frame tail uses (libcommondialog.c, libsavedatadialog.c):
 * the common dialog is initialized once per run and the save-data dialog is polled by the
 * async pump. Their shared state is declared in the module headers, not here. */
extern const p2_hle_export p2_hle_commondialog[];
extern const p2_hle_export p2_hle_savedata[];
extern const p2_hle_export p2_hle_savedatadialog[];
/* The network-account state the engine polls every frame (libnpmanager.c) and the
 * application's own content inventory, including add-on content (libappcontent.c). */
extern const p2_hle_export p2_hle_npmanager[];
extern const p2_hle_export p2_hle_appcontent[];
/* libSceRtc: the console calendar clock (librtc.c). */
extern const p2_hle_export p2_hle_rtc[];

/* Registers the guest image's .eh_frame with the host unwinder, so a guest
 * exception unwinds through guest frames (src/runtime/modules/ehexcept.c). */
void p2_ehexcept_register(const void *eh_frame);
void p2_ehexcept_report_termination(void);

/* Points every CIE personality slot in the image's .eh_frame at the host's
 * __gxx_personality_v0, without which the unwinder finds no guest handler. */
void p2_ehexcept_fix_personalities(void *eh_frame, size_t available);

/* Describes the emitted import trampoline with one CIE+FDE in `scratch`, so the
 * unwinder can step from a guest exception out of the trampoline and back into
 * the guest frame that called the import (src/runtime/modules/ehexcept.c). */
/* The range of the loader's GOT thunks: `mov eax, tag ; jmp dispatcher` code the
 * loader writes where a data import was left unbound. A data pointer inside it is
 * a thunk address handed to the guest where an object address belongs, so the
 * exception report marks such words instead of leaving them to be read as data. */
void p2_ehexcept_set_thunk_range(uint64_t lo, uint64_t hi);

void p2_ehexcept_register_trampoline(uint64_t code_start, uint64_t code_end, void *scratch,
                                     size_t scratch_size);

/* The guest's SceKernelEvent, 0x20 bytes: the struct a wait copies out and the
 * struct a producer fills in (src/runtime/modules/libkernel.c). */
typedef struct {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    uint64_t data;
    uint64_t udata;
} p2_equeue_event;

/* Queue subscription hook for the graphics layer (libSceGnmDriver). */
int p2_equeue_subscribe(uint64_t handle, uint64_t ident);
int p2_equeue_unsubscribe(uint64_t handle, uint64_t ident);
int p2_equeue_subscribed(uint64_t handle, uint64_t ident);

/* Delivers one completion to a queue, or to every queue whose sceGnmAddEqEvent
 * subscription names `ident`. These are the only ways a wait is woken: the events
 * are posted by the export that observed the guest's own action (a closed
 * submission, a presented flip), never by a timer or a retry. */
int p2_equeue_post(uint64_t handle, const p2_equeue_event *ev);

/* The guest's own stack at an import site: the 0th word is its first stack
 * argument (a PS4 export may take more than the six SysV registers carry, e.g.
 * sceGnmSubmitAndFlipCommandBuffers). 0 when that word is not readable. */
int p2_guest_stack_word(unsigned n, uint64_t *out);

/* Presents a registered buffer on a port: the frame is written out, the completed
 * flip is recorded in the status, and the flip event is delivered to every queue
 * that registered for it. Called by sceVideoOutSubmitFlip and by the GNM submit
 * that flips, so both paths complete a flip the same way. */
int p2_vo_present_flip(uint64_t handle, uint32_t buffer_index, int64_t flip_arg);

/* Geometry of the registered scanout surface, for a GPU stage that writes into the
 * memory the video port presents (P2_GPU_RASTER). Returns -1 when none is registered. */
int p2_vo_surface(uint32_t *width, uint32_t *height, uint32_t *pitch);
/* 1 once the graphics stage has composed a frame into a registered scanout buffer, so the
 * frame dump only reports flips that follow a composition. */
int p2_gpu_present_composed(void);
/* The translated backend's named render target (key CB_COLOR0_BASE << 8): whether it exists
 * and its extent, and its pixels copied to the host (BGRA, top-down). The presenter uses
 * these to fill a registered flip buffer from the target the guest's translated draws
 * rendered. Return 1 on success, 0 when no such target or backend exists. */
int p2_gnm_gpu_target_extent(uint64_t gpu_addr, unsigned *w, unsigned *h);
int p2_gnm_gpu_read_target(uint64_t gpu_addr, void *dst, size_t bytes, unsigned *w,
                           unsigned *h);
/* Player window (P2_GPU_WINDOW=1): presents a named target on the swapchain, returning 1 when
 * presented, 0 when the backend is not windowed and -1 when this flip's present failed; and
 * reports whether the user asked to close the window. */
int p2_gnm_gpu_present_target(uint64_t gpu_addr);
int p2_gnm_gpu_should_close(void);
unsigned long p2_gpu_present_seq(void);
int p2_gpu_present_buffer(void);
long p2_vo_dump_composition(int index, const uint8_t *source, uint32_t sw, uint32_t sh,
                            uint32_t spitch, unsigned long draw_no);

int p2_vo_buffer_address(int index, uint64_t *address);

/* Totals the harness report prints: event-queue waits and how many of them a
 * completion woke, and flips presented versus frames written out. */
void p2_equeue_stats(unsigned long *waits, unsigned long *wakes);

/* Host base of a direct-memory pool (0 = the 128 MiB pool the engine allocates
 * first, 3 = the 2 GiB pool), so a GPU address can be resolved to guest bytes. */
int p2_direct_pool_host(unsigned pool_index, uint64_t *base, uint64_t *len);
/* Direct-memory bookkeeping for the GPU probes: allocation and mapping counts, the
 * allocations whose block record found no slot, and the mapped/used totals. */
void p2_direct_stats(unsigned long *allocs, unsigned long *maps,
                     unsigned long *block_failures, uint64_t *mapped_total,
                     uint64_t *used_total);

/* Resolves a 32-bit GPU virtual address the guest submitted to the guest bytes it
 * names, or NULL when no direct-memory pool the guest mapped covers it. */
void *p2_direct_resolve(uint64_t gpu_addr, uint64_t len);

/* The same lookup against the guest heap: the guest forms its GPU addresses by
 * truncating CPU pointers to 32 bits, and this finds the live block behind one. */
void *p2_heap_resolve_gpu(uint64_t gpu_addr, uint64_t len);

/* Command buffers the guest submitted this run: how many were read out of guest
 * memory and decoded, how many packets they carried, how many were draws, and how
 * many could not be resolved to guest bytes at all. */
void p2_gnm_stats(unsigned long *dcbs, unsigned long *packets, unsigned long *draws,
                  unsigned long *unresolved);

/* The longest time one GNM submission spent inside this runtime, and which submission it was: the
 * frame path's own cost at the call the guest waits on. */
double p2_gnm_longest_retire_ms(unsigned long *at_seq);
/* How many composed writes into registered flip buffers this runtime has made, over the run, and
 * how many draws named a registered flip buffer as their target: a black flip is one of these two
 * missing, and the pair says which. */
unsigned long p2_gnm_present_writes(void);
unsigned long p2_gnm_present_draws(void);
/* Present draws this runtime executed into their registered flip buffer, by any composition path. */
unsigned long p2_gnm_present_composed(void);
/* The same counts per registered buffer. */
void p2_gnm_present_per_buffer(unsigned long *draws, unsigned long *writes, unsigned max);
/* Fills a presented flip buffer from the last source this runtime copied into it, when no copy has
 * run into it since the previous flip. Returns 1 when it wrote. */
int p2_gnm_present_repair(unsigned buffer, void *dst, unsigned w, unsigned h, unsigned pitch);
/* The guest's own last composed page recorded for a flip buffer (the surface its present copy
 * sampled). Read-only; NULL when none was recorded. */
const void *p2_gnm_present_source(unsigned buffer, uint32_t *w, uint32_t *h);
/* The surface a presented buffer's bytes came from when the copy into it was skipped, or NULL: the flip
 * reads that surface instead of the buffer. Cleared by any other write into the buffer. */
const void *p2_gnm_present_alias(unsigned buffer, uint32_t *w, uint32_t *h);
/* The presenter wrote the buffer itself (from the translated Vulkan target): drop the alias. */
void p2_gnm_present_alias_clear(unsigned buffer);
/* Records an alias for `buffer` (the composition's exact-copy elision). */
void p2_gnm_present_alias_set(unsigned buffer, const void *surface, uint32_t w, uint32_t h);

/* Presenter copy path, exposed for tests: copy a target image (B8G8R8A8) into guest scanout
 * bytes 1:1 with the R/B swap and clear the alias; returns 1 on success, 0 on null pointers,
 * short pitch or extent mismatch (destination untouched). The target variant reads the named
 * translated target first and fails closed when it is missing or its extent does not match. */
int p2_vo_present_translated_pixels(uint8_t *dst, uint32_t dst_pitch, uint32_t reg_w,
                                    uint32_t reg_h, const uint8_t *src_bgra, uint32_t src_w,
                                    uint32_t src_h, uint32_t buffer_index);
int p2_vo_present_translated_target(uint8_t *dst, uint32_t dst_pitch, uint32_t reg_w,
                                    uint32_t reg_h, uint64_t target_key, uint32_t buffer_index);
/* `P2_SURFACE_DUMP`: a guest surface's bytes as the GPU layer resolved them, for a flip-time dump. */
const void *p2_gnm_surface(uint32_t cb, uint64_t bytes);
/* `P2_GPU_COVER_MAP`: analyse the flip's map against the surface as that flip left it (2026-12-12 (ie)). */
void p2_gnm_cover_present(unsigned long flip);
/* Counts why a present copy could not be aliased (copy trace only). */
void p2_gnm_copy_reason_report(void);
/* `P2_GPU_FLIP_COST=1`: one line per flip with the composition cost split by stage. */
void p2_gnm_flip_cost_report(unsigned long flip);
/* The three longest submissions in this runtime, largest first, with the submission number. */
unsigned p2_gnm_top_retires(double *ms, unsigned long *seq, unsigned max);

/* One submission's cost, split where it is spent. `decode_ms` is every buffer of the submission
 * (each DCB and CCB) walked and executed; `compose_ms` and `atlas_ms` are inside it, so
 * `decode_ms - compose_ms - atlas_ms` is the packet walk and the register decode. `cpu_ms` is the
 * submitting thread's own CPU time for the same span: `ms - cpu_ms` is time it was descheduled. */
struct p2_gnm_submission {
    double ms;
    unsigned long seq;
    double decode_ms;
    double compose_ms;
    double atlas_ms;
    double cpu_ms;
    unsigned long draws;
};
unsigned p2_gnm_top_submissions(struct p2_gnm_submission *out, unsigned max);

/* The type-3 opcodes the run's command buffers carried, highest count first. */
unsigned p2_gnm_opcodes(unsigned *op, unsigned long *count, unsigned max);
const char *p2_gnm_opcode_name(unsigned op);
void p2_vo_stats(unsigned long *flips, unsigned long *dumps);
void p2_kernel_sync_report(void);
void p2_kernel_thread_report(void);
unsigned long p2_vo_flips(void);
/* Flips whose buffer the presenter filled from the translated Vulkan target. */
unsigned long p2_vo_translated_presents(void);

/* Timing deltas (ms) of the translated path since the previous take, for the flip cost probe. */
typedef struct {
    unsigned long draws;
    double draw_wait_ms;
    double draw_record_ms;
    double draw_submit_ms;
    double draw_fence_ms;
    unsigned long reads;
    double read_alloc_ms;
    double read_record_ms;
    double read_wait_ms;
    double read_copy_ms;
} p2_gnm_gpu_profile;
void p2_gnm_gpu_profile_take(p2_gnm_gpu_profile *out);
/* The longest interval between two presented flips, and the flip that ended it: the frame path's
 * own stall, measured at the present rather than from the composition's accounting. */
double p2_vo_longest_flip_gap_ms(unsigned long *at_flip);

/* `P2_TEX_PROV=<hex>`: every draw of the whole run whose colour target names that word. The count is
 * what says whether anything renders into a texture a frame samples, so "nothing writes it" is a
 * measurement instead of a window (2026-12-11 (fi)). */
void p2_gnm_texprov_note(uint32_t cb, unsigned long draw_no);
void p2_gnm_texprov_report(void);
void p2_gnm_compose_end_report(void);
/* The three longest gaps between two presented flips, largest first, with the flip each one ended. */
unsigned p2_vo_top_flip_gaps(double *ms, unsigned long *flip, unsigned max);
/* The newest flip intervals, newest first: the title phase's own rate, since the presenting-span
 * average is dominated by the loading phase (2026-12-14 (og)). */
unsigned p2_vo_recent_flip_gaps(double *out, unsigned max);

/* Where a guest 32-bit address resolves: registered region, host base, size, offset. */
int p2_direct_describe(uint32_t gpu32, uint64_t len, char *buf, size_t cap);
unsigned p2_direct_region_count(void);
int p2_direct_region_snapshot(unsigned i, uint32_t *gpu32, uint64_t *host, uint64_t *len, int *kind);
int p2_direct_candidates(uint32_t gpu32, uint64_t len, uint64_t *hosts, int *kinds, int *ids, int cap);

/* Which registered region holds a host range: the attribution of a resolved pointer (not of the
 * 32-bit word) to the allocation the process actually mapped. */
int p2_direct_describe_host(uintptr_t host, uint64_t len, char *buf, size_t cap);

/* One direct-memory pool's placement: host base, reserve size, the extent the guest mapped out of
 * it, and whether the base is the fixed placement or a kernel-chosen fallback. */
int p2_direct_pool_info(unsigned i, uint64_t *host, uint64_t *reserve, uint64_t *mapped, int *fixed);

/* Every guest-heap block that can produce one GPU word (base, size, the word it yields, the guest
 * allocation site, whether it was released), so a word that names heap memory can be attributed to
 * the allocation rather than to whichever mapping happens to answer first. */
int p2_heap_candidates_gpu(uint64_t gpu_addr, uint64_t len, uint64_t *hosts, uint64_t *sizes,
                           uint32_t *words, uint64_t *sites, int *freed, int cap);

/* The guest's own draw count: a measurement point named in the guest's command stream. */
unsigned long p2_gpu_draws(void);

/* libSceGnmDriver's Vulkan backend (P2_GPU_BACKEND=1, see libgnmdriver.c): the context a guest
 * submission's command buffers are decoded into, and its teardown. A host test uses these to
 * read back the frame a submission through the real HLE exports produced. NULL when the backend
 * is off, built without Vulkan, or failed to create. */
void *p2_gnm_gpu_context(void);
void p2_gnm_gpu_shutdown(void);

/* Packets decoded from the guest's command buffers so far, so a write can be named in stream space
 * (the same coordinate as the draw count) instead of in wall clock. */
unsigned long long p2_gpu_packets(void);

/* Armed range write watch (src/boot/boot.c): makes [addr, addr+len) read-only and reports the first
 * store into each page, so a write into a guest allocation can be named by instruction and import. */
unsigned p2_watch_write_range(uintptr_t addr, uint64_t len, const char *tag);
/* Same watch, and the value stored into the range is read back and, when it is a pointer, a second
 * watch is armed at `value + chain_off` (see the report line `[writewatch] <tag>: value 0x...`). */
unsigned p2_watch_write_range_chain(uintptr_t addr, uint64_t len, const char *tag, int chain_off);
/* Same watch, reporting every store into the span (the page is protected again after each one, up to 64
 * reports). Opt-in: a page the engine writes every frame cannot be trapped on every store for free. */
unsigned p2_watch_write_repeat(uintptr_t addr, uint64_t len, const char *tag);
void p2_watch_write_range_stop(void);
int p2_watch_write_stats(unsigned i, unsigned long long *stores, unsigned long long *min_off,
                         unsigned long long *max_off, unsigned long long *first_off,
                         unsigned long long *draw, unsigned long long *packet,
                         unsigned long long *guest, unsigned long long *caller, char *imp,
                         size_t cap);

/* Milliseconds (CLOCK_MONOTONIC) at which the first flip was presented. */
double p2_vo_first_flip_ms(void);
unsigned p2_equeue_post_subscribed(uint64_t ident, int16_t filter, uint64_t data);

/* Calls a guest function from inside an export with the calling guest thread's FS
 * base installed, then restores the host's. Used where a PS4 function delivers a
 * callback (libSceNetCtl's check-callback pump): the callee is guest code and
 * expects its own TLS, exactly as at the import site. */
uint64_t p2_hle_call_guest(uint64_t fn, uint64_t a1, uint64_t a2);
/* Same, for a PS4 callback that takes four arguments (libSceNpManager's state
 * callback is (userId, state, npId, userdata)). */
uint64_t p2_hle_call_guest4(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4);

/* libnpmanager: deliver the pending NP state callback if the state changed. Called by the status read
 * a title makes from its frame thread, never from `sceNpCheckCallback` itself (see libnpmanager.c). */
void p2_np_deliver_pending(void);

/* Walks [lo,hi) in 8-byte steps and counts the words equal to `want`, writing at most `max` of the
 * addresses that hold it. `read` supplies each word (the live probe goes through the guest-pointer
 * guard; a test reads a plain buffer), so the scan is testable without a running guest. The loader
 * applies RELA relocations to its copy of the image, so a table the file leaves zeroed can hold a
 * real pointer at run time — this scan is how "what references this function" is answered there. */
unsigned p2_scan_guest_words(uint64_t lo, uint64_t hi, uint64_t want,
                             int (*read)(uint64_t, uint64_t *, void *), void *ctx,
                             uint64_t *hits, unsigned max);

unsigned p2_hle_export_count(void);
void p2_hle_note_call(int implemented);

/* The loaded image's guest range, so an export can tell a guest pointer from a
 * register leftover. Set once, right after the image is loaded. */
void p2_hle_set_guest_range(uint64_t lo, uint64_t hi);
/* The range set above, so a diagnostic can name the image base without guessing. */
void p2_hle_guest_range(uint64_t *lo, uint64_t *hi);
/* The guest stack is its own mapping below the image (0x20000000 here), and the
 * game passes its buffers all the time, so it has to count as guest memory too. */
void p2_hle_set_stack_range(uint64_t lo, uint64_t hi);

/* True when `addr` (for `len` bytes) could be a guest pointer: inside the image,
 * or in the high half where this host's heap, the guest stack and the TCB live.
 * A register leftover shows up as a small value such as 0x1002, and writing
 * through it faults somewhere the guest never pointed at. */
int p2_hle_guest_pointer(uint64_t addr, uint64_t len);

/* Boot-time diagnostic (gated): arm the INT3 sample at the resource registry
 * lookup and insert sites for one hit per site. */
void p2_int3_install(void);
void p2_int3_nullkey_rearm(void);

/* True when the range is mapped writable. Needed before an export stores into a
 * guest object: a page can be mapped and still be read-only (2026-12-04: a mutex
 * object address inside a read-only mapping, where storing faulted). */
int p2_hle_guest_writable(uint64_t addr, uint64_t len);

/* Fills a 0x48-byte OrbisVirtualQueryInfo (shadPS4 layout, docs/MODULES.md) for the region
 * that contains `addr`, from this runtime's own memory model: direct-memory pools with the
 * guest's own allocation bounds, then any other mapped guest memory as one committed page.
 * Returns 0, or 0x80020002 (EACCES) when the address is not mapped. Exposed for
 * tests/test_virtualquery.c, which checks the layout and the pool/type rules without a boot. */
uint64_t p2_kernel_describe_region(uint64_t addr, uint8_t *out);
void p2_hle_stats(unsigned *implemented_calls, unsigned *unimplemented_calls);

/* The guest called exit()/abort()/_exit(): the harness stops the run, reports
 * the status, and does not return into a process that asked to die. */
void p2_runtime_request_exit(int status);
int p2_runtime_exit_requested(void);
int p2_runtime_exit_status(void);

/* atexit()/__cxa_atexit(). Handlers are run newest-first by the harness. */
int p2_runtime_atexit_register(void (*fn)(void *), void *arg);
void p2_runtime_atexit_run(void);
unsigned p2_runtime_atexit_count(void);

/* The one heap behind malloc/calloc/realloc/free and operator new/delete.
 * A block carries a 16-byte header so realloc and delete know its size, and the
 * returned pointer is 16-byte aligned, which is what the PS4 allocator
 * guarantees and what the game's classes assume. */
void *p2_heap_alloc(size_t bytes, size_t align);
void *p2_heap_realloc(void *p, size_t bytes);
void p2_heap_free(void *p);
size_t p2_heap_size(const void *p);

#endif /* P2_RUNTIME_MODULES_H */

/* The guest's printf-family argument view (System V x86-64): six integer/pointer
 * registers, then the stack (not captured), and xmm0..7 for floating point with
 * the vector count in `%al`. See src/runtime/printf.c and docs/MODULES.md. */
typedef struct {
    uint64_t gp[6];
    uint64_t xmm[8];
    unsigned gp_used;
    unsigned xmm_used;
    int fp_args;
} p2_va;

int p2_vformat(char *dst, size_t cap, const char *fmt, p2_va *va);
/* Class names from a live guest image (src/runtime/modules/p2rtti.c): `[vtable-8]` is the
 * type_info, `[type_info+8]` the mangled name. The caller supplies the memory reader, so the
 * same code serves the mapped image and a test's array. Both return 1 on success; a name is
 * only produced when it is non-empty ASCII. Read-only. */
typedef int (*p2_rtti_read)(void *ctx, uint64_t guest_addr, void *dst, size_t n);
/* Scripted input (`P2_PAD_SCRIPT`), as a value type (src/runtime/modules/p2input.c): the pad
 * module hands it the clock and gets the overlay back, and a test drives it with a measured step
 * list. A press no guest read has reported is held rather than lost, and a reported press is not
 * applied twice. */
#define P2_INPUT_MAX_STEPS 512u
typedef struct {
    unsigned ms;
    uint32_t mask;
    /* Optional stick state for this step (`ms:mask:lx:ly[:rx:ry]`); 128 is centered. A step
     * without the suffix keeps the previous step's axes instead of snapping to center. */
    uint8_t lx, ly, rx, ry;
    unsigned char has_axes; /* this step carried an explicit stick suffix */
    unsigned char seen;     /* a guest read reported this press step */
} p2_input_step;
typedef struct {
    p2_input_step steps[P2_INPUT_MAX_STEPS];
    unsigned count;
    uint64_t t0_us;
    uint32_t applied; /* the last mask handed out; 0xFFFFFFFF before the first */
    int held;         /* the earliest press step still pending for the guest, or -1 */
    int last_step;    /* the step that produced the last p2_input_mask result, or -1 */
    uint32_t last_mask; /* the last p2_input_mask result; 0 after a release or before the first */
    unsigned axis_enabled; /* a step carried stick axes, so the pad overlays them */
} p2_input_script;
/* Live control file (`P2_PAD_CONTROL`): an external controller appends lines of the form
 * `ms:mask[:lx:ly[:rx:ry]]` or `+delay_ms:mask[:lx:ly[:rx:ry]]` (delay counted from the pad read
 * that ingests the line) to `path`. Each complete line appends one step to the script, so a run can
 * aim from the frames it captured instead of a fixed timeline. `offset`/`pending` belong to the
 * caller and carry the read position and any incomplete trailing line between calls. */
typedef struct {
    unsigned long long offset;
    char pending[256];
    unsigned pending_len;
} p2_input_control;
unsigned p2_input_ingest(p2_input_script *s, p2_input_control *c, const char *path, uint64_t now_us);
unsigned p2_input_parse(p2_input_script *s, const char *spec);
void p2_input_begin(p2_input_script *s, uint64_t t0_us);
unsigned long long p2_input_elapsed_ms(const p2_input_script *s, uint64_t now_us);
uint32_t p2_input_time_mask(const p2_input_script *s, uint64_t now_us);
int p2_input_time_axes(const p2_input_script *s, uint64_t now_us, uint8_t out[4]);
uint32_t p2_input_mask(p2_input_script *s, uint64_t now_us, int *holding);
int p2_input_changed(p2_input_script *s, uint32_t mask);
void p2_input_report(p2_input_script *s, uint32_t mask);
int p2_rtti_type_info(p2_rtti_read read, void *ctx, uint64_t vtable, uint64_t *type_info);
int p2_rtti_class_name(p2_rtti_read read, void *ctx, uint64_t vtable, uint64_t *type_info,
                       char *out, size_t cap);
/* A virtual slot target: `[object+slot_off]` for a static table (`via_vtable` 0), or
 * `[[object]+slot_off]` for an instance (1). 1 when the word is a code address. */
int p2_guest_slot_target(p2_rtti_read read, void *ctx, uint64_t object, uint64_t slot_off,
                         int via_vtable, uint64_t *fn);

/* The port's mapped-segment table: every readable mapping of the process, measured from
 * /proc/self/maps, with the bounds and write bit. One reader for the guest address space - the
 * image's own segments and the port's host mappings alike - so a read either lands inside one
 * readable segment or is refused. `p2_map_regions` returns the number of readable segments (filling
 * up to `cap`), `p2_mem_readable` answers for a span, and `p2_mem_read` copies only from a span the
 * table accepts. */
typedef struct {
    uint64_t lo, hi;
    int writable;
} p2_map_region;

int p2_map_regions(p2_map_region *out, int cap);
int p2_mem_readable(uint64_t addr, uint64_t len);
int p2_mem_read(uint64_t addr, void *dst, size_t n);

int p2_format_snprintf(char *dst, size_t cap, const char *fmt, uint64_t a, uint64_t b, uint64_t c);
/* sprintf: rdi is the buffer and rsi the format, so four integer registers of
 * varargs follow (rdx, rcx, r8, r9). */
int p2_format_sprintf(char *dst, const char *fmt, uint64_t a, uint64_t b, uint64_t c, uint64_t d);

/* 1 while a front-manager wait has flips left, 0 when the budget is spent: `attempts` is the number
 * of flips already spent, `limit` the budget. The module object and its loading record are both built
 * by the guest's own per-frame code, so both are waited for, never assumed. */
int p2_front_wait(unsigned attempts, unsigned limit);

/* The screen switch's wait reasons, as `p2_switch_wait_reason()` answers (`src/runtime/modules/p2gate.c`):
 * the branch the app's own state table takes, named so a log line says which field is still missing.
 * `SCREEN_RESULT` is the current screen's own `+0x48` (1, 2, 3, 6 and 7 advance the switch state; 0 and
 * other values wait), and `MODE_PHASE` is the single-player mode state's `+0x118` (0x12 advances it). */
enum {
    P2_SWITCH_WAIT_NONE = 0,
    P2_SWITCH_WAIT_GATE = 1,
    P2_SWITCH_WAIT_CTL_PHASE = 2,
    P2_SWITCH_WAIT_SCREEN_RESULT = 3,
    P2_SWITCH_WAIT_MODE_PHASE = 4
};

/* `Sexy::OrbisProfileData` vtable slot 0xc0 (`0x40849c40`): `mov 0xb0(%rdi),%al; and $1,%al`. The App
 * update asks it at `0x40003109` and runs its message pump only when the answer is 1. */
int p2_pump_gate(unsigned b0);

/* The screen switch's own state table (`0x403000a0`, table at `0x40300220`): 0 while the state advances,
 * otherwise the field the app is still waiting for. `state` is `[switch+0x220]`, `ctl_phase` is
 * `[switch+0x88]->+0x1c`, `gate` is the app's gate answer (1 when the switch may leave state 0),
 * `screen_result` is `[[switch+0x90]]+0x48`, and `mode_phase` is `[[switch+0xb0]]+0x118`. */
int p2_switch_wait_reason(unsigned state, int ctl_phase, int gate, int screen_result, int mode_phase);

/* The App update's scene test at `0x400030c0` (`test %r14,%r14; je 0x40003253`): 1 when the profile
 * driver's own `+0x38` (returned by its vtable slot 0x70, `0x403afda0: mov 0x38(%rdi),%rax`) is set.
 * A 0 means the App skips its message pump `0x40014030` for that frame. */
int p2_scene_present(uint64_t record);

/* The address a chained write watch follows a pointer to: the stored value plus the field's offset (0
 * when the stored value is null, because `0 + off` is not an object). Used by the range watch in
 * `src/boot/boot.c` when a watched pointer field has to be followed into the object it names. */
uint64_t p2_chain_target(uint64_t value, int off);

/* Which register a store instruction's value comes from (`REX 89 /r`), or -1: -1 with `*imm_out` set to 1
 * means the store writes an immediate (`REX C7 /0 imm32`), and -1 with 0 means the encoding is not one of
 * the forms a write watch can read. Used by the watch's store-time hook in `src/boot/boot.c`. */
int p2_store_src_index(const unsigned char *b, int *imm_out);

/* The `disp8` field offset of a store instruction with a one-byte displacement, or -1. The image
 * writes the driver's record field with two such forms: `48 89 73 38` (`mov %rsi,0x38(%rbx)`, the
 * app's setter at 0x403b01ff) and `48 c7 43 38 ...` (`movq $0,0x38(%rbx)`, the constructor at
 * 0x402f6152). Both report 0x38. */
int p2_store_disp8(const unsigned char *b);

/* The store's own address from a hardware-breakpoint sample: x86 reports the instruction pointer after
 * the trapped store, so `p2_hw_store_site(0x403b0203, 4)` is `0x403b01ff`, the `mov %rsi,0x38(%rbx)`
 * that writes the profile driver's active-record field. */
uint64_t p2_hw_store_site(uint64_t sample_ip, unsigned insn_len);

/* 1 when an address is inside the guest image's mapped range 0x40000000..0x41545000, 0 otherwise. The
 * probe uses it to label a hardware-breakpoint sample as guest code or as the port. */
int p2_hw_is_guest(uint64_t addr);
