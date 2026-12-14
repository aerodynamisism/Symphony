/* The guest's C++ exception path: the ABI entry points, and the unwind tables
 * they walk.
 *
 * The game is C++ and it really throws. The measured case (docs/BOOTLOG.md,
 * 2026-12-06 (az)) is its own regex engine compiling the static pattern
 * `\\n` at guest 0x968f3e: libc `0x516C8BE8AA11F7A5`
 * (`_ZSt13_Xregex_errorNSt15regex_constants10error_typeE`) is called with
 * `error_escape`, and one frame up (guest 0x828640, call site 0x8286ba) the
 * image's own LSDA names a handler for exactly that call. So the throw is
 * caught by the game and the boot only continues if it can be raised.
 *
 * How it is raised here, which is the whole design:
 *
 *   - The guest's ABI is the host's ABI. Both sides are Itanium C++ ABI x86-64,
 *     so the host's `__cxa_throw`, `_Unwind_RaiseException` and
 *     `__gxx_personality_v0` are the same machinery the guest expects, and the
 *     guest imports every entry point it needs from libc as a call stub:
 *     `__cxa_allocate_exception`, `__cxa_throw`, `__cxa_begin_catch`,
 *     `__cxa_end_catch`, `__cxa_rethrow` and `_Unwind_Resume` (stubs 19, 20, 24,
 *     26, 36 and 22 in the measured stub dump). Each one forwards, argument for
 *     argument, to the host function of the same name.
 *   - The frames to unwind are the *guest's*. `p2_ehexcept_register()` hands the
 *     image's `.eh_frame` (PT_GNU_EH_FRAME) to the host unwinder with
 *     `__register_frame`, so the FDEs the game was built with are the FDEs the
 *     unwinder reads. The personality each FDE names is an import too, so the
 *     unwinder reaches it through the same dispatcher and it forwards to the
 *     host's `__gxx_personality_v0`.
 *   - The exception object is a host object, thrown by
 *     `ehexcept_raise.cpp`. The guest's `catch` compares type_info *names*
 *     (`std::regex_error` is "St11regex_error" on both sides), so a host
 *     `std::regex_error` matches the guest's handler clause, and the object's
 *     vtable is a host vtable, so the guest's cleanup and `catch` code can
 *     destroy and inspect it.
 *
 * Nothing is patched in the guest and no throw returns a value: a handler either
 * runs or the exception leaves the guest frames and the host runtime terminates,
 * which is what a real PS4 would do.
 *
 * This is the one place where the runtime is not plain C (docs/ARCHITECTURE.md
 * "Design rules"): building a `std::regex_error` cannot be done in C, so
 * `ehexcept_raise.cpp` is the single C++ translation unit, and it exists only to
 * throw on the guest's behalf.
 */
#include "runtime/modules.h"
#include "boot/boot.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

/* The import ring's tail for one thread (boot.c); libc.c declares it the same way. */
void p2_ring_dump_tid(long tid, unsigned count);

/* The host C++ ABI and unwinder. Same symbol, same signature, same work. */
extern void *__cxa_allocate_exception(size_t size);
extern void __cxa_free_exception(void *object);
extern void __cxa_throw(void *object, void *type, void (*destructor)(void *))
    __attribute__((noreturn));
extern void *__cxa_begin_catch(void *object);
extern void __cxa_end_catch(void);
extern void __cxa_rethrow(void) __attribute__((noreturn));
extern void _Unwind_Resume(void *exception) __attribute__((noreturn));
extern int __gxx_personality_v0(int version, int actions, uint64_t exception_class,
                                void *exception, void *context);
extern void __register_frame(void *begin);
/* libc `__dynamic_cast` (NID 0x84C01EF93592F664): the Itanium ABI's cast entry point,
 * declared with C linkage by <cxxabi.h>, so the symbol is plain and the host's can be
 * called directly. It dispatches through the src/dst type_info objects' own vtables,
 * which libc.c now serves from the host (the three `__class_type_info` vtables), so a
 * guest cast and a host cast read the same frozen layout. */
extern void *__dynamic_cast(const void *src_ptr, const void *src_type, const void *dst_type,
                            long src2dst);
extern int _Unwind_Backtrace(int (*callback)(void *context, void *arg), void *arg);
extern uint64_t _Unwind_GetIP(void *context);

/* P2_EH_TRACE: print the frames the unwinder can see from inside a throw, which
 * is how a frame it cannot describe shows up by name instead of as a terminate. */
static int eh_trace_enabled(void);
static int eh_backtrace_one(void *context, void *arg)
{
    unsigned *depth = (unsigned *)arg;
    uint64_t ip = (uint64_t)(uintptr_t)_Unwind_GetIP(context);
    if (*depth < 24)
        fprintf(stderr, "[eh] frame %u pc 0x%llx\n", *depth, (unsigned long long)ip);
    (*depth)++;
    return 0; /* _URC_NO_REASON: keep walking */
}

/* ehexcept_raise.cpp: throws a host std::regex_error for the guest's catch
 * clause. Never returns. */
extern void p2_raise_regex_error(int code) __attribute__((noreturn));

/* 0x71F017BABBDF979A libc __cxa_allocate_exception, 19 calls measured. */
static uint64_t h_cxa_allocate_exception(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                         uint64_t a5, uint64_t a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return (uint64_t)(uintptr_t)__cxa_allocate_exception((size_t)a1);
}

/* P2_EH_TRACE=1: one line per throw, per personality call and per catch entry, so
 * a failed match can be read off instead of guessed at. */
static int eh_trace_enabled(void)
{
    static int on = -1;
    if (on < 0)
        on = getenv("P2_EH_TRACE") != NULL;
    return on;
}

/* A type_info is vptr + name pointer on both sides of this boundary (Itanium
 * C++ ABI), so its name is readable from either. */
static const char *type_name(const void *type_info)
{
    const uint8_t *p = (const uint8_t *)type_info;
    if (!p)
        return "(none)";
    const char *name;
    memcpy(&name, p + sizeof(void *), sizeof name);
    return name ? name : "(no name)";
}

/* 0xBE4BAE2DF8674992 libc __cxa_throw, 20. */
static uint64_t h_cxa_throw(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                            uint64_t a6)
{
    (void)a4; (void)a5; (void)a6;
    if (eh_trace_enabled()) {
        fprintf(stderr, "[eh] throw object %p type %p %s\n", (void *)(uintptr_t)a1,
                (void *)(uintptr_t)a2, type_name((const void *)(uintptr_t)a2));
        unsigned depth = 0;
        _Unwind_Backtrace(eh_backtrace_one, &depth);
        fprintf(stderr, "[eh] unwinder sees %u frame(s)\n", depth);
    }
    __cxa_throw((void *)(uintptr_t)a1, (void *)(uintptr_t)a2, (void (*)(void *))(uintptr_t)a3);
}

/* 0xDDC514CA94333222 libc __cxa_begin_catch, 24. Returns the exception object. */
static uint64_t h_cxa_begin_catch(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                                  uint64_t a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    if (eh_trace_enabled())
        fprintf(stderr, "[eh] begin_catch %p\n", (void *)(uintptr_t)a1);
    return (uint64_t)(uintptr_t)__cxa_begin_catch((void *)(uintptr_t)a1);
}

/* 0x957FB814D524945D libc __cxa_end_catch, 26. */
static uint64_t h_cxa_end_catch(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                                uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    if (eh_trace_enabled())
        fprintf(stderr, "[eh] end_catch\n");
    __cxa_end_catch();
    return 0;
}

/* 0x64BF455789895F1A libc __cxa_rethrow, 36. */
static uint64_t h_cxa_rethrow(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                              uint64_t a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    if (eh_trace_enabled())
        fprintf(stderr, "[eh] rethrow\n");
    __cxa_rethrow();
}

/* 0x7F5CF02778C02369 libc _Unwind_Resume, 22: the landing pad's way back into the
 * unwind after a cleanup. */
static uint64_t h_unwind_resume(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                                uint64_t a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    _Unwind_Resume((void *)(uintptr_t)a1);
}

/* What the guest's regex engine was judging when it threw, read out of the guest's
 * own frames: the escape handler at guest 0x829490 keeps its scanner in rbx, which
 * it pushes at [rbp-0x10], and the frame whose return address is guest 0x829503 is
 * that handler (it called the throw helper at 0x828be0 from 0x8294fe). The scanner holds
 * the code unit under judgement at +0x84 and its grammar bytes at +0x91/+0x92, so
 * this says what the engine rejected instead of what a report assumes it was given.
 * Gated by P2_EH_TRACE, like the rest of this file's diagnostics. */
#define P2_IMAGE_BASE 0x40000000ull /* the layout p2_boot_run() maps the image at */

static uint64_t g_thunk_lo, g_thunk_hi;

void p2_ehexcept_set_thunk_range(uint64_t lo, uint64_t hi)
{
    g_thunk_lo = lo;
    g_thunk_hi = hi;
}

/* A word that lands inside the loader's GOT-thunk page is not data: it is the
 * address of `mov eax, tag ; jmp dispatcher` where an object address belongs. */
static const char *thunk_mark(uint64_t v)
{
    return (g_thunk_hi > g_thunk_lo && v >= g_thunk_lo && v < g_thunk_hi) ? " THUNK" : "";
}

static int dump_escape_state_from(uint64_t guest_rbp)
{
    int goods = 0;
    for (int frame = 0; frame < 16 && guest_rbp; frame++) {
        if (!p2_hle_guest_pointer(guest_rbp, 24))
            return 0;
        uint64_t ret = *(const uint64_t *)(uintptr_t)(guest_rbp + 8);
        if (ret == P2_IMAGE_BASE + 0x356525ull) {
            /* The unescaper's own frame: 0x3564c0 builds the compiler state at
             * rbp-0xb8 and hands it to 0x828640. Its pattern iterator pair is the
             * ground truth for what the engine was asked to compile. */
            uint64_t state = guest_rbp - 0xb8;
            fprintf(stderr, "[eh] unescaper frame rbp 0x%llx state 0x%llx\n",
                    (unsigned long long)guest_rbp, (unsigned long long)state);
            if (p2_hle_guest_pointer(state, 0xa0)) {
                const uint64_t *w = (const uint64_t *)(uintptr_t)state;
                for (int i = 0; i < 20; i++)
                    fprintf(stderr, "[eh] state+0x%02x: %016llx%s\n", i * 8,
                            (unsigned long long)w[i], thunk_mark(w[i]));
                /* The traits object the engine dereferences at 0x78(%rbx). */
                uint64_t traits = w[0x78 / 8];
                if (traits && p2_hle_guest_pointer(traits, 0x80)) {
                    const uint64_t *t = (const uint64_t *)(uintptr_t)traits;
                    fprintf(stderr, "[eh] traits 0x%llx:\n", (unsigned long long)traits);
                    for (int i = 0; i < 16; i++)
                        fprintf(stderr, "[eh] traits+0x%02x: %016llx%s\n", i * 8,
                                (unsigned long long)t[i], thunk_mark(t[i]));
                    /* traits+8 is the ctype facet the engine asks `is(mask, ch)`.
                     * Its second word is the mask table: the answer the escape
                     * check at 0x82bed0 receives for a backslash is
                     * `table['\\'] & 0x232` (0x232 is the guest's alnum mask). */
                    uint64_t facet = t[1];
                    if (facet && p2_hle_guest_pointer(facet, 0x48)) {
                        const uint64_t *f = (const uint64_t *)(uintptr_t)facet;
                        fprintf(stderr, "[eh] ctype facet 0x%llx:\n", (unsigned long long)facet);
                        for (int i = 0; i < 9; i++)
                            fprintf(stderr, "[eh] facet+0x%02x: %016llx%s\n", i * 8,
                                    (unsigned long long)f[i], thunk_mark(f[i]));
                        uint64_t table = f[2]; /* do_is reads 0x10(facet) */
                        if (table && p2_hle_guest_pointer(table, 0x400)) {
                            const uint16_t *tab = (const uint16_t *)(uintptr_t)table;
                            fprintf(stderr,
                                    "[eh] mask table 0x%llx: '\\'=%#06x 'a'=%#06x 'n'=%#06x '0'=%#06x "
                                    "'_'=%#06x ' '=%#06x -> is(alnum, '\\')=%d\n",
                                    (unsigned long long)table, tab[0x5c], tab[0x61], tab[0x6e],
                                    tab[0x30], tab[0x5f], tab[0x20],
                                    (tab[0x5c] & 0x232) ? 1 : 0);
                        }
                        /* Which facet method answers: the helper at 0x81fe66
                         * calls slot 0x20 of this vtable. */
                        if (f[0] && p2_hle_guest_pointer(f[0], 0x28))
                            fprintf(stderr, "[eh] facet vtable 0x%llx slot 0x20 = 0x%llx\n",
                                    (unsigned long long)f[0],
                                    (unsigned long long)((const uint64_t *)(uintptr_t)f[0])[4]);
                    }
                }
            }
        }
        uint64_t next = *(const uint64_t *)(uintptr_t)guest_rbp;
        if (next <= guest_rbp)
            break;
        guest_rbp = next;
    }
    return goods;
}

static void dump_escape_state(void)
{
    uint64_t rbp = p2_guest_last_rbp();
    if (!rbp || !p2_hle_guest_pointer(rbp, 16))
        return;
    /* The import handler's own frame is the innermost one; the guest's rbp is saved
     * in its first slot. Try both, in case the capture moved with the prologue. */
    if (dump_escape_state_from(*(const uint64_t *)(uintptr_t)rbp))
        return;
    dump_escape_state_from(rbp);
}

/* 0x516C8BE8AA11F7A5 libc std::__throw_regex_error(error_type): throw, do not
 * return. A 0 here would run the guest off the end of the call thunk and into the
 * next function, which is exactly the fault the (az) entry records. */
static uint64_t h_throw_regex_error(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
                                    uint64_t a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    if (eh_trace_enabled()) {
        unsigned depth = 0;
        fprintf(stderr, "[eh] throw_regex_error(%d) from the import site; frames:\n", (int)a1);
        dump_escape_state();
        _Unwind_Backtrace(eh_backtrace_one, &depth);
        /* P2_IMPORT_RING's tail for this thread: every emulator answer the regex
         * engine received on the way to the throw. */
        p2_ring_dump_tid((long)syscall(SYS_gettid), 40);
        fprintf(stderr, "[eh] unwinder sees %u frame(s)\n", depth);
    }
    p2_raise_regex_error((int)a1);
}

/* libc 0x84C01EF93592F664 `__dynamic_cast`: every guest cast used to answer 0 (it was
 * not registered at all), which is a NULL result for a cast that should succeed. The
 * first measured caller is the message post 0x403363c0, which casts `[this+0x50]` to
 * one of three interfaces and silently drops the message when none matches - so this
 * gap sat directly on the front end's message path. Arguments are the ABI's four. */
static uint64_t h_dynamic_cast(uint64_t src_ptr, uint64_t src_type, uint64_t dst_type,
                               uint64_t src2dst, uint64_t a5, uint64_t a6)
{
    (void)a5;
    (void)a6;
    if (!src_ptr || !src_type || !dst_type)
        return 0;
    void *result = __dynamic_cast((const void *)(uintptr_t)src_ptr,
                                  (const void *)(uintptr_t)src_type,
                                  (const void *)(uintptr_t)dst_type, (long)src2dst);
    /* P2_CAST_LOG=1: the first casts and their answers. `__dynamic_cast` is reached from the
     * front end's getter at guest 0x40185020, so a null here is a message path that drops
     * silently; naming the answer is how a failed hierarchy is told from an absent object.
     * Read-only, opt-in. */
    const char *gate = getenv("P2_CAST_LOG");
    if (gate && *gate && *gate != '0') {
        static unsigned calls;
        if (calls < 32)
            fprintf(stderr,
                    "[cast] #%u src=0x%llx src_type=0x%llx dst_type=0x%llx src2dst=%lld -> "
                    "0x%llx\n",
                    calls, (unsigned long long)src_ptr, (unsigned long long)src_type,
                    (unsigned long long)dst_type, (long long)src2dst,
                    (unsigned long long)(uintptr_t)result);
        calls++;
    }
    return (uint64_t)(uintptr_t)result;
}

const p2_hle_export p2_hle_ehexcept[] = {
    {"libc", 0x84C01EF93592F664ull, "__dynamic_cast", h_dynamic_cast},
    {"libc", 0x71F017BABBDF979Aull, "__cxa_allocate_exception", h_cxa_allocate_exception},
    {"libc", 0xBE4BAE2DF8674992ull, "__cxa_throw", h_cxa_throw},
    {"libc", 0xDDC514CA94333222ull, "__cxa_begin_catch", h_cxa_begin_catch},
    {"libc", 0x957FB814D524945Dull, "__cxa_end_catch", h_cxa_end_catch},
    {"libc", 0x64BF455789895F1Aull, "__cxa_rethrow", h_cxa_rethrow},
    {"libc", 0x7F5CF02778C02369ull, "_Unwind_Resume", h_unwind_resume},
    {"libc", 0x516C8BE8AA11F7A5ull, "_ZSt13_Xregex_errorNSt15regex_constants10error_typeE",
     h_throw_regex_error},
    {NULL, 0, NULL, NULL},
};

void p2_ehexcept_register(const void *eh_frame)
{
    if (!eh_frame)
        return;
    __register_frame((void *)(uintptr_t)eh_frame);
}

void p2_ehexcept_report_termination(void)
{
    /* The guest's exception left every guest frame: the game's own unwind tables
     * name no handler above the throw. Report the chain instead of aborting
     * silently, so the next pass starts from the exact frames. */
    unsigned depth = 0;
    fprintf(stderr, "[eh] the exception left the guest: no handler above the throw\n");
    _Unwind_Backtrace(eh_backtrace_one, &depth);
    fprintf(stderr, "[eh] %u frame(s) at termination\n", depth);
    fflush(stderr);
}

/* The function the guest's FDEs ask for as their personality. The guest imports it
 * (the CIE points at a slot, not at an address), and that slot is a libc import
 * this runtime has no value for, so the slot reads 0 and the unwinder steps over
 * every guest frame without asking whether it has a handler. Installing the host
 * function in the slot is what makes a guest `catch` clause reachable; the
 * arguments and the reason code are the ABI's own. */
static int p2_eh_personality(int version, int actions, uint64_t exception_class, void *exception,
                             void *context)
{
    uint64_t pc = (uint64_t)(uintptr_t)_Unwind_GetIP(context);
    int reason = __gxx_personality_v0(version, actions, exception_class, exception, context);
    if (eh_trace_enabled())
        fprintf(stderr, "[eh] personality pc 0x%llx actions %#x -> %d\n", (unsigned long long)pc,
                (unsigned)actions, reason);
    return reason;
}

/* Walks the image's .eh_frame record by record and points every CIE's indirect
 * personality slot at p2_eh_personality. */
void p2_ehexcept_fix_personalities(void *eh_frame, size_t available)
{
    uint8_t *p = (uint8_t *)eh_frame;
    uint8_t *end = p + available;
    unsigned fixed = 0;
    while (p + 8 <= end) {
        uint32_t len;
        memcpy(&len, p, 4);
        if (len == 0)
            break; /* terminator: end of the section */
        uint8_t *rec_end = p + 4 + len;
        if (rec_end > end)
            break;
        uint32_t id;
        memcpy(&id, p + 4, 4);
        if (id == 0) { /* a CIE */
            uint8_t *q = p + 8;
            q++; /* version */
            char aug[8];
            size_t ai = 0;
            while (q < rec_end && *q && ai + 1 < sizeof aug)
                aug[ai++] = (char)*q++;
            aug[ai] = 0;
            q++; /* augmentation's NUL */
            for (int field = 0; field < 3 && q < rec_end; field++) { /* align x3, uleb each */
                while (q < rec_end && (*q & 0x80))
                    q++;
                q++;
            }
            if (aug[0] == 'z' && q < rec_end) {
                uint64_t alen = 0;
                int shift = 0;
                while (q < rec_end) {
                    uint8_t b = *q++;
                    alen |= (uint64_t)(b & 0x7f) << shift;
                    shift += 7;
                    if (!(b & 0x80))
                        break;
                }
                for (size_t i = 1; aug[i]; i++) {
                    if (aug[i] == 'P') {
                        uint8_t enc = *q++;
                        if ((enc & 0x80) && (enc & 0x70) == 0x10 && (enc & 0x0f) == 0x0b) {
                            int32_t rel;
                            memcpy(&rel, q, 4);
                            uint64_t *slot = (uint64_t *)(uintptr_t)(q + rel);
                            *slot = (uint64_t)(uintptr_t)&p2_eh_personality;
                            fixed++;
                        }
                        break; /* personality is first in every augmentation here */
                    }
                    if (aug[i] == 'L' || aug[i] == 'R')
                        q++;
                    else
                        break;
                }
                q += 0; /* augmentation data ends at q + alen */
                (void)alen;
            }
        }
        p = rec_end;
    }
    if (eh_trace_enabled())
        fprintf(stderr, "[eh] %u CIE personality slot(s) filled\n", fixed);
}

void p2_ehexcept_register_trampoline(uint64_t code_start, uint64_t code_end, void *scratch,
                                     size_t scratch_size)
{
    /* The import trampoline is emitted machine code (src/boot/dispatch.c), so it
     * has no unwind info of its own and the unwinder cannot step from it back to
     * the guest frame that called the import. A guest exception has to cross that
     * frame, so one CIE and one FDE are written here in the shape GCC emits in
     * this image (CIE augmentation "zR", DW_EH_PE_pcrel|sdata4, `def_cfa rsp+0x38`
     * with the return address at CFA-8) and registered. The trampoline now does
     * `sub $0x28; call` (it also passes the guest's rsp and return address to the
     * handler), so inside the handler the guest's return address sits at
     * rsp+0x30 and the CFA is eight above that, rsp+0x38; CFA-8 is exactly the
     * guest's return address. An unwind that crosses an import frame lands on the
     * guest's caller with the right CFA, which is what a guest exception needs. */
    if (!scratch || scratch_size < 64 || code_end <= code_start)
        return;
    uint8_t *buf = (uint8_t *)scratch;
    size_t n = 0;

    size_t cie = n;
    n += 4; /* CIE length, filled in below */
    uint32_t zero = 0;
    memcpy(buf + n, &zero, 4); /* CIE id */
    n += 4;
    buf[n++] = 1; /* version */
    buf[n++] = 'z';
    buf[n++] = 'R';
    buf[n++] = 0; /* end of augmentation */
    buf[n++] = 1; /* code alignment */
    buf[n++] = 0x78; /* data alignment -8 */
    buf[n++] = 16;   /* return address register */
    buf[n++] = 1;    /* augmentation data length */
    buf[n++] = 0x1b; /* DW_EH_PE_pcrel|sdata4 */
    buf[n++] = 0x0c; /* DW_CFA_def_cfa */
    buf[n++] = 7;    /* rsp */
    buf[n++] = 0x38; /* +0x38 */
    buf[n++] = 0x90; /* DW_CFA_offset, register 16 */
    buf[n++] = 1;    /* at CFA-8 */
    while ((n - cie) % 8 != 0)
        buf[n++] = 0; /* DW_CFA_nop to a pointer boundary */
    uint32_t cie_len = (uint32_t)(n - cie - 4);
    memcpy(buf + cie, &cie_len, 4);

    size_t fde = n;
    n += 4;
    uint32_t cie_ptr = (uint32_t)(fde + 4 - cie);
    memcpy(buf + n, &cie_ptr, 4);
    n += 4;
    int32_t start_rel = (int32_t)((int64_t)code_start - (int64_t)(uintptr_t)(buf + n));
    memcpy(buf + n, &start_rel, 4);
    n += 4;
    int32_t range = (int32_t)(code_end - code_start);
    memcpy(buf + n, &range, 4);
    n += 4;
    buf[n++] = 0;    /* augmentation data length */
    buf[n++] = 0x0c; /* CFI for the whole range: same rule as the CIE */
    buf[n++] = 7;
    buf[n++] = 16;
    buf[n++] = 0x90;
    buf[n++] = 1;
    while ((n - fde) % 8 != 0)
        buf[n++] = 0;
    uint32_t fde_len = (uint32_t)(n - fde - 4);
    memcpy(buf + fde, &fde_len, 4);

    memcpy(buf + n, &zero, 4); /* terminator */
    n += 4;
    __register_frame(buf);
    if (eh_trace_enabled())
        fprintf(stderr, "[eh] trampoline 0x%llx..0x%llx described by %zu bytes of unwind info\n",
                (unsigned long long)code_start, (unsigned long long)code_end, n);
}
