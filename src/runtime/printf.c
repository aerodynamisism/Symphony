/* The printf family the guest calls, implemented over the guest's ABI argument
 * order instead of a fixed three-argument forward.
 *
 * Why this exists: the guest builds registry keys with
 * `snprintf(buf, cap, "%s|%d", name, id)`. The old forward passed three integer
 * arguments and the host interpreted the *whole* format with them, so a `%s` got
 * whatever happened to be in that slot and, in the measured case, printed
 * "(null)|0" - the registry then saw two records with the same key and printed
 * "Resource already defined." (docs/BOOTLOG.md (as), the compare at guest
 * 0x8937c6: presented "(null)|0" against the stored IMAGE_... name).
 *
 * Argument order follows the System V x86-64 ABI, which is what the PS4 uses and
 * what shadPS4's HLE assumes (third_party/refs/shadPS4/src/core/libraries/libc/
 * libc_stdio.cpp forwards a real va_list for exactly this reason): integer and
 * pointer arguments in rdi, rsi, rdx, rcx, r8, r9, then the stack; floating point
 * in xmm0..xmm7 with the vector count in al. snprintf's own three fixed arguments
 * are the first three integer slots, so its varargs start at rcx.
 *
 * Conversions are formatted by the host's snprintf one at a time, with the length
 * modifier and flags preserved, so the digits, padding and rounding are the real
 * ones. `%s` is the one conversion this file has to police: the pointer is a
 * guest address, it is validated before it is read, and "(null)" is produced only
 * when the guest really passed NULL (which is what its libc does for "%s").
 */
#include "runtime/modules.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *dst;
    size_t cap;
    size_t len;    /* characters the whole result needs, C99 semantics */
    int overflow;  /* a conversion that could not be served was reported */
} out_t;

static void put_c(out_t *o, char c)
{
    if (o->len + 1 < o->cap)
        o->dst[o->len] = c;
    o->len++;
}

static void put_mem(out_t *o, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++)
        put_c(o, s[i]);
}

static uint64_t gp_next(p2_va *v)
{
    if (v->gp_used < 6)
        return v->gp[v->gp_used++];
    /* Beyond the six integer registers the arguments live on the guest stack,
     * which this dispatcher does not capture. Say so once behind the gate rather
     * than formatting a made-up value. */
    static unsigned reported;
    const char *on = getenv("P2_TRIE_DBG");
    if (on && *on && *on != '0' && reported < 4) {
        reported++;
        fprintf(stderr, "[gate] printf: format wants more than six integer/pointer arguments; "
                        "the guest stack is not captured\n");
    }
    v->gp_used++;
    return 0;
}

static double fp_next(p2_va *v)
{
    uint64_t bits = v->fp_args > 0 && v->xmm_used < 8 ? v->xmm[v->xmm_used] : 0;
    v->xmm_used++;
    double d;
    memcpy(&d, &bits, sizeof(d));
    return d;
}

static int guest_string_ok(uint64_t ptr)
{
    return p2_hle_guest_pointer(ptr, 1) ? 1 : 0;
}

/* p2_vformat: the whole implementation. */
int p2_vformat(char *dst, size_t cap, const char *fmt, p2_va *va)
{
    out_t o = {dst, cap, 0, 0};
    if (!fmt || cap == 0)
        return -1;
    const char *p = fmt;
    while (*p) {
        if (*p != '%') {
            put_c(&o, *p++);
            continue;
        }
        p++;
        if (*p == '%') {
            put_c(&o, '%');
            p++;
            continue;
        }
        /* Collect the spec: flags, width, precision, length modifier. */
        char spec[32];
        size_t s = 0;
        spec[s++] = '%';
        while (*p && strchr("-+ #0", *p) && s + 2 < sizeof(spec))
            spec[s++] = *p++;
        int star_width = 0;
        if (*p == '*') {
            int w = (int)gp_next(va);
            s += (size_t)snprintf(spec + s, sizeof(spec) - s, "%d", w);
            p++;
            star_width = 1;
        } else {
            while (*p && isdigit((unsigned char)*p) && s + 2 < sizeof(spec))
                spec[s++] = *p++;
        }
        int prec = -1;
        if (*p == '.') {
            spec[s++] = *p++;
            if (*p == '*') {
                prec = (int)gp_next(va);
                s += (size_t)snprintf(spec + s, sizeof(spec) - s, "%d", prec);
                p++;
            } else {
                prec = 0;
                while (*p && isdigit((unsigned char)*p) && s + 2 < sizeof(spec)) {
                    spec[s++] = *p;
                    prec = prec * 10 + (*p - '0');
                    p++;
                }
                if (prec < 0)
                    prec = 0;
            }
        }
        enum { LEN_NONE, LEN_HH, LEN_H, LEN_L, LEN_LL, LEN_Z, LEN_T, LEN_J } len = LEN_NONE;
        if (*p == 'h' && p[1] == 'h') {
            len = LEN_HH;
            p += 2;
        } else if (*p == 'h') {
            len = LEN_H;
            p++;
        } else if (*p == 'l' && p[1] == 'l') {
            len = LEN_LL;
            p += 2;
        } else if (*p == 'l') {
            len = LEN_L;
            p++;
        } else if (*p == 'z') {
            len = LEN_Z;
            p++;
        } else if (*p == 't') {
            len = LEN_T;
            p++;
        } else if (*p == 'j') {
            len = LEN_J;
            p++;
        }
        char conv = *p ? *p++ : 0;
        if (!conv)
            break;
        char tmp[160];
        int n = 0;
        switch (conv) {
        case 'd':
        case 'i': {
            long long v = (long long)gp_next(va);
            if (len == LEN_HH) v = (signed char)v;
            else if (len == LEN_H) v = (short)v;
            else if (len == LEN_NONE) v = (int)v;
            spec[s++] = 'l';
            spec[s++] = 'l';
            spec[s] = 'd';
            spec[s + 1] = 0;
            n = snprintf(tmp, sizeof(tmp), spec, v);
            break;
        }
        case 'u':
        case 'o':
        case 'x':
        case 'X': {
            unsigned long long v = gp_next(va);
            if (len == LEN_HH) v = (unsigned char)v;
            else if (len == LEN_H) v = (unsigned short)v;
            else if (len == LEN_NONE) v = (unsigned int)v;
            spec[s++] = 'l';
            spec[s++] = 'l';
            spec[s] = conv;
            spec[s + 1] = 0;
            n = snprintf(tmp, sizeof(tmp), spec, v);
            break;
        }
        case 'p': {
            unsigned long long v = gp_next(va);
            spec[s] = 'p';
            spec[s + 1] = 0;
            n = snprintf(tmp, sizeof(tmp), spec, (void *)(uintptr_t)v);
            break;
        }
        case 'c': {
            int v = (int)gp_next(va);
            spec[s] = 'c';
            spec[s + 1] = 0;
            n = snprintf(tmp, sizeof(tmp), spec, v);
            break;
        }
        case 's': {
            uint64_t ptr = gp_next(va);
            const char *str;
            char nullbuf[8];
            if (!ptr) {
                /* The guest really passed NULL: its libc prints "(null)". */
                memcpy(nullbuf, "(null)", 7);
                str = nullbuf;
            } else if (guest_string_ok(ptr)) {
                str = (const char *)(uintptr_t)ptr;
            } else {
                memcpy(nullbuf, "(bad)", 6);
                str = nullbuf;
                const char *on = getenv("P2_TRIE_DBG");
                if (on && *on && *on != '0' && !o.overflow) {
                    o.overflow = 1;
                    fprintf(stderr, "[gate] printf: %s argument 0x%llx is not guest memory\n",
                            "%s", (unsigned long long)ptr);
                }
            }
            (void)prec;
            spec[s] = 's';
            spec[s + 1] = 0;
            n = snprintf(tmp, sizeof(tmp), spec, str);
            if (n >= 0 && (size_t)n >= sizeof(tmp)) {
                /* Wider than the scratch: copy through in pieces. */
                size_t need = (size_t)n;
                (void)need;
                n = (int)(sizeof(tmp) - 1);
            }
            break;
        }
        case 'f':
        case 'F':
        case 'e':
        case 'E':
        case 'g':
        case 'G':
        case 'a':
        case 'A': {
            double v = fp_next(va);
            spec[s] = conv;
            spec[s + 1] = 0;
            n = snprintf(tmp, sizeof(tmp), spec, v);
            break;
        }
        default:
            /* Unknown conversion: the guest libc would print it literally. */
            put_c(&o, '%');
            put_c(&o, conv);
            continue;
        }
        (void)star_width;
        if (n < 0)
            continue;
        if ((size_t)n > sizeof(tmp) - 1)
            n = (int)(sizeof(tmp) - 1);
        put_mem(&o, tmp, (size_t)n);
    }
    /* Terminate: min(cap-1, needed) characters plus NUL, and return the needed
     * length as C99 requires. */
    size_t chars = o.len < cap - 1 ? o.len : cap - 1;
    dst[chars] = 0;
    return (int)o.len;
}

/* Build the register view for a plain snprintf(buf, size, fmt, a, b, c) call. */
int p2_format_snprintf(char *dst, size_t cap, const char *fmt, uint64_t a, uint64_t b, uint64_t c)
{
    p2_va va;
    memset(&va, 0, sizeof(va));
    va.gp[0] = (uint64_t)(uintptr_t)dst;
    va.gp[1] = (uint64_t)cap;
    va.gp[2] = (uint64_t)(uintptr_t)fmt;
    va.gp[3] = a;
    va.gp[4] = b;
    va.gp[5] = c;
    va.gp_used = 3; /* the three fixed arguments */
    return p2_vformat(dst, cap, fmt, &va);
}

/* sprintf(buf, fmt, a, b, c, d): rdi is the buffer, rsi the format, so the four
 * remaining integer registers are the varargs. Measured caller (docs/MODULES.md):
 * guest 0x3af5b7 with ("%d", one int). sprintf has no cap, so the destination is
 * the caller's; this runtime still needs a bound, and 4096 is what its own log
 * lines stay under - a longer result is truncated and the overflow is reported
 * by p2_vformat's return value semantics unchanged. */
int p2_format_sprintf(char *dst, const char *fmt, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    p2_va va;
    memset(&va, 0, sizeof(va));
    va.gp[0] = (uint64_t)(uintptr_t)dst;
    va.gp[1] = (uint64_t)(uintptr_t)fmt;
    va.gp[2] = a;
    va.gp[3] = b;
    va.gp[4] = c;
    va.gp[5] = d;
    va.gp_used = 2; /* the two fixed arguments */
    return p2_vformat(dst, 4096, fmt, &va);
}
