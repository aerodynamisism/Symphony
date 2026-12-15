/* The scripted-input overlay (`P2_PAD_SCRIPT`), as a state machine with no SDL and no guest.
 *
 * The overlay exists so an unattended run can deliver a press the way a real report would: a
 * list of `ms:mask` steps counted from the first guest pad read, each replacing the overlay from
 * its time on. Two rules make it evidence rather than decoration:
 *
 *   - a press whose whole window falls between two guest polls is *held* until a read reports it,
 *     so "the guest ignored the press" cannot be confused with "the press was never delivered"
 *     (measured 2026-12-13 (kk): a 400 ms step at 12,000 ms was never read because the next read
 *     came at 12,754 ms);
 *   - a held press is never reported twice, and a step a read has reported is not re-applied.
 *
 * It lived inside `libpad.c` with the parsing, the clock and the logging around it. Here it is a
 * value type: the caller owns one, hands it the clock, and gets the mask back. `tests/
 * test_input_script.c` drives it with the step list a real run used (`out/logs/gx2.log`:
 * `7000:4000,7400:0,12000:4000,12400:0`), so the rules are pinned by a measured record.
 */

#include "runtime/modules.h"

#include <stdlib.h>

/* "ms:mask,ms:mask,..." with up to 16 steps; each field is decimal milliseconds, then a hex mask.
 * A malformed field ends the parse, which is what the inline version did. Returns the count. */
unsigned p2_input_parse(p2_input_script *s, const char *spec)
{
    if (!s)
        return 0;
    s->count = 0;
    const char *v = spec;
    while (v && *v && s->count < 16u) {
        char *end = NULL;
        const unsigned long ms = strtoul(v, &end, 10);
        if (!end || *end != ':') {
            if (end)
                v = end;
            break;
        }
        const unsigned long mask = strtoul(end + 1, &end, 16);
        s->steps[s->count].ms = (unsigned)ms;
        s->steps[s->count].mask = (uint32_t)mask;
        s->count++;
        v = end;
        if (v && *v == ',')
            v++;
    }
    s->applied = 0xFFFFFFFFu;
    s->seen = 0;
    s->held = -1;
    return s->count;
}

void p2_input_begin(p2_input_script *s, uint64_t t0_us)
{
    if (s)
        s->t0_us = t0_us;
}

unsigned long long p2_input_elapsed_ms(const p2_input_script *s, uint64_t now_us)
{
    if (!s || now_us <= s->t0_us)
        return 0ull;
    return (now_us - s->t0_us) / 1000ull;
}

/* The script's own value at `now_us`: the latest step at or before that time, with no
 * held-pulse rule and no state change. Used by the modal dialog's read-only pad view so
 * a release clears it exactly as the scripted clock says even when no guest read ran. */
uint32_t p2_input_time_mask(const p2_input_script *s, uint64_t now_us)
{
    if (!s || !s->count)
        return 0;
    const unsigned long long elapsed = p2_input_elapsed_ms(s, now_us);
    uint32_t mask = 0;
    for (unsigned i = 0; i < s->count; i++)
        if (elapsed >= s->steps[i].ms)
            mask = s->steps[i].mask;
    return mask;
}

/* The overlay for `now_us`. `holding` reports the step index being held for the guest, or -1. */
uint32_t p2_input_mask(p2_input_script *s, uint64_t now_us, int *holding)
{
    if (holding)
        *holding = -1;
    if (!s || !s->count)
        return 0;
    const unsigned long long elapsed = p2_input_elapsed_ms(s, now_us);
    uint32_t overlay = p2_input_time_mask(s, now_us);
    if (s->held < 0) {
        for (unsigned i = 0; i < s->count; i++)
            if (s->steps[i].mask && elapsed >= s->steps[i].ms && !(s->seen & (1u << i))) {
                s->held = (int)i;
                break;
            }
    }
    /* A missed press is delivered as a *pulse*: the overlay carries it once, and the next call
     * honours whatever the script says next (usually the release). Before this the hold was sticky -
     * it overrode the release until a guest read reported the press - so a 12,400 ms release printed
     * at 13,612 ms (`out/logs/gx3.log`), and a press window the guest never sampled could keep the
     * button down for the rest of the run. The press is still never lost: this call returns it.
     * Measured 2026-12-13 (gp). */
    if (!overlay && s->held >= 0) {
        overlay = s->steps[s->held].mask;
        if (holding)
            *holding = s->held;
        s->seen |= 1u << s->held;
        s->held = -1;
    }
    return overlay;
}

/* 1 when this overlay differs from the last one the caller was handed, and records it. */
int p2_input_changed(p2_input_script *s, uint32_t mask)
{
    if (!s || mask == s->applied)
        return 0;
    s->applied = mask;
    return 1;
}

/* A guest read returned `mask`: every step it carries is reported, and a held one is released. */
void p2_input_report(p2_input_script *s, uint32_t mask)
{
    if (!s)
        return;
    for (unsigned i = 0; i < s->count; i++) {
        if (!s->steps[i].mask || (mask & s->steps[i].mask) != s->steps[i].mask)
            continue;
        s->seen |= 1u << i;
        if (s->held == (int)i)
            s->held = -1;
    }
}
