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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* "ms:mask,ms:mask,..." with up to P2_INPUT_MAX_STEPS steps; each field is decimal
 * milliseconds, then a hex mask. A malformed field ends the parse, which is what the inline version
 * did. Returns the count. */
unsigned p2_input_parse(p2_input_script *s, const char *spec)
{
    if (!s)
        return 0;
    s->count = 0;
    s->axis_enabled = 0;
    const char *v = spec;
    while (v && *v && s->count < P2_INPUT_MAX_STEPS) {
        char *end = NULL;
        const unsigned long ms = strtoul(v, &end, 10);
        if (!end || *end != ':') {
            if (end)
                v = end;
            break;
        }
        const unsigned long mask = strtoul(end + 1, &end, 16);
        p2_input_step *st = &s->steps[s->count];
        st->ms = (unsigned)ms;
        st->mask = (uint32_t)mask;
        st->lx = st->ly = st->rx = st->ry = 128u;
        st->has_axes = 0;
        st->seen = 0;
        /* Optional stick axes, each field decimal 0..255, clamped: `lx:ly` or `lx:ly:rx:ry`. */
        if (*end == ':') {
            uint8_t *dst[4] = {&st->lx, &st->ly, &st->rx, &st->ry};
            s->axis_enabled = 1;
            st->has_axes = 1;
            for (unsigned i = 0; i < 4u && *end == ':'; i++) {
                end++;
                char *field_end = NULL;
                const unsigned long a = strtoul(end, &field_end, 10);
                if (field_end == end)
                    break;
                *dst[i] = (uint8_t)(a > 255ul ? 255ul : a);
                end = field_end;
            }
        }
        s->count++;
        v = end;
        if (v && *v == ',')
            v++;
    }
    s->applied = 0xFFFFFFFFu;
    s->held = -1;
    s->last_step = -1;
    s->last_mask = 0;
    return s->count;
}

/* Drop the consumed prefix of a live control stream so it can run past
 * P2_INPUT_MAX_STEPS without losing input. The state machine only needs the latest
 * overlay step at or before `elapsed`, the latest axes-bearing step at or before
 * `elapsed`, the earliest unseen press, the step that produced the last mask, and the
 * held step; everything older is superseded. Those indices are re-based after the
 * move. Returns the number of steps dropped. */
static unsigned input_compact(p2_input_script *s, unsigned long long elapsed)
{
    if (!s || !s->count)
        return 0;
    unsigned keep = s->count;
    unsigned latest_overlay = s->count, latest_axes = s->count, first_unseen = s->count;
    for (unsigned i = 0; i < s->count; i++) {
        const p2_input_step *st = &s->steps[i];
        if (st->ms <= elapsed) {
            latest_overlay = i;
            if (st->has_axes)
                latest_axes = i;
        }
        if (first_unseen == s->count && st->mask && st->ms <= elapsed && !st->seen)
            first_unseen = i;
    }
    if (latest_overlay < keep) keep = latest_overlay;
    if (latest_axes < keep) keep = latest_axes;
    if (first_unseen < keep) keep = first_unseen;
    if (s->last_step >= 0 && (unsigned)s->last_step < keep) keep = (unsigned)s->last_step;
    if (s->held >= 0 && (unsigned)s->held < keep) keep = (unsigned)s->held;
    if (keep == 0 || keep >= s->count)
        return 0;
    memmove(s->steps, s->steps + keep, (s->count - keep) * sizeof(s->steps[0]));
    s->count -= keep;
    if (s->last_step >= 0) s->last_step -= (int)keep;
    if (s->held >= 0) s->held -= (int)keep;
    return keep;
}

/* One more step at the end of the script. Returns 0 when the script is full. */
static unsigned input_append(p2_input_script *s, unsigned ms, uint32_t mask, int have_axes,
                             uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry)
{
    if (!s || s->count >= P2_INPUT_MAX_STEPS)
        return 0;
    p2_input_step *st = &s->steps[s->count++];
    st->ms = ms;
    st->mask = mask;
    st->lx = have_axes ? lx : 128u;
    st->ly = have_axes ? ly : 128u;
    st->rx = have_axes ? rx : 128u;
    st->ry = have_axes ? ry : 128u;
    st->has_axes = have_axes ? 1 : 0;
    st->seen = 0;
    if (have_axes)
        s->axis_enabled = 1;
    return 1;
}

/* Append the complete lines the controller wrote since the previous call. A line is
 * `ms:mask[:lx:ly[:rx:ry]]`, or `+delay_ms:...` anchored at this call's elapsed time; blank lines
 * and `#` comments are skipped. A partial trailing line stays in `c->pending` for the next call. */
unsigned p2_input_ingest(p2_input_script *s, p2_input_control *c, const char *path, uint64_t now_us)
{
    if (!s || !c || !path || !path[0])
        return 0;
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return 0;
    }
    const long size = ftell(f);
    if (size < 0) {
        fclose(f);
        return 0;
    }
    if ((unsigned long long)size < c->offset) { /* truncated or replaced: start again */
        c->offset = 0;
        c->pending_len = 0;
    }
    if (fseek(f, (long)c->offset, SEEK_SET) != 0) {
        fclose(f);
        return 0;
    }
    char buf[1024];
    const size_t got = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (!got)
        return 0;
    c->offset += got;
    char work[sizeof(c->pending) + sizeof(buf)];
    size_t wl = 0;
    if (c->pending_len) {
        memcpy(work, c->pending, c->pending_len);
        wl = c->pending_len;
    }
    memcpy(work + wl, buf, got);
    wl += got;
    const unsigned long long elapsed = p2_input_elapsed_ms(s, now_us);
    /* All relative lines of this append batch anchor at the same read time, and
     * not before the previous batch's last step: the controller can append the
     * next pair before the earlier release time in guest time (its ingest read
     * lags the wall clock), and an out-of-order step made the overlay pick the
     * new hold over the earlier release, so the stick stayed held. */
    unsigned long long rel_base = elapsed;
    if (s->count > 0 && rel_base < s->steps[s->count - 1].ms)
        rel_base = s->steps[s->count - 1].ms;
    unsigned appended = 0;
    size_t pos = 0;
    while (pos < wl) {
        const char *nl = memchr(work + pos, '\n', wl - pos);
        if (!nl)
            break;
        const size_t len = (size_t)(nl - (work + pos));
        char line[256];
        const size_t keep = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
        memcpy(line, work + pos, keep);
        line[keep] = 0;
        pos += len + 1;
        char *p = line;
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p || *p == '#')
            continue;
        const int relative = (*p == '+');
        if (relative)
            p++;
        char *end = NULL;
        const unsigned long val = strtoul(p, &end, 10);
        if (end == p || *end != ':')
            continue;
        const unsigned long mask = strtoul(end + 1, &end, 16);
        uint8_t lx = 128u, ly = 128u, rx = 128u, ry = 128u;
        int have_axes = 0;
        if (*end == ':') {
            uint8_t *dst[4] = {&lx, &ly, &rx, &ry};
            have_axes = 1;
            for (unsigned i = 0; i < 4u && *end == ':'; i++) {
                end++;
                char *field_end = NULL;
                const unsigned long a = strtoul(end, &field_end, 10);
                if (field_end == end)
                    break;
                *dst[i] = (uint8_t)(a > 255ul ? 255ul : a);
                end = field_end;
            }
        }
        unsigned long ms = relative ? (unsigned long)(rel_base + val) : val;
        if (s->count > 0 && ms < s->steps[s->count - 1].ms)
            ms = s->steps[s->count - 1].ms;
        if (s->count >= P2_INPUT_MAX_STEPS)
            input_compact(s, elapsed);
        if (input_append(s, (unsigned)ms, (uint32_t)mask, have_axes, lx, ly, rx, ry))
            appended++;
    }
    if (pos < wl) {
        size_t rem = wl - pos;
        if (rem > sizeof(c->pending))
            rem = sizeof(c->pending);
        memcpy(c->pending, work + pos, rem);
        c->pending_len = (unsigned)rem;
    } else {
        c->pending_len = 0;
    }
    return appended;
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

/* The step's stick state at `now_us` (latest step at or before that time). Returns 0 when the
 * script carries no axes, so a run without them leaves keyboard/gamepad axes untouched. A step
 * without an explicit suffix keeps the previous axes: a button press must not snap a held aim
 * back to center (measured 2026-12-16: the 80 s Cross step reset the 76 s right stick to 128,128
 * and the first tutorial shot fired straight down instead of along the aimed line). */
int p2_input_time_axes(const p2_input_script *s, uint64_t now_us, uint8_t out[4])
{
    if (!out)
        return 0;
    out[0] = out[1] = out[2] = out[3] = 128u;
    if (!s || !s->count || !s->axis_enabled)
        return 0;
    const unsigned long long elapsed = p2_input_elapsed_ms(s, now_us);
    for (unsigned i = 0; i < s->count; i++) {
        if (elapsed >= s->steps[i].ms && s->steps[i].has_axes) {
            out[0] = s->steps[i].lx;
            out[1] = s->steps[i].ly;
            out[2] = s->steps[i].rx;
            out[3] = s->steps[i].ry;
        }
    }
    return 1;
}

/* The overlay for `now_us`. `holding` reports the step index being delivered as a missed-press
 * pulse for the guest, or -1. */
uint32_t p2_input_mask(p2_input_script *s, uint64_t now_us, int *holding)
{
    if (holding)
        *holding = -1;
    if (!s || !s->count) {
        if (s) {
            s->last_step = -1;
            s->last_mask = 0;
        }
        return 0;
    }
    const unsigned long long elapsed = p2_input_elapsed_ms(s, now_us);
    uint32_t overlay = 0;
    int overlay_step = -1;
    for (unsigned i = 0; i < s->count; i++) {
        if (elapsed >= s->steps[i].ms) {
            overlay = s->steps[i].mask;
            overlay_step = (int)i;
        }
    }
    /* A missed press is delivered as a *pulse*: the overlay carries it once, and the next call
     * honours whatever the script says next (usually the release). Before this the hold was sticky -
     * it overrode the release until a guest read reported the press - so a 12,400 ms release printed
     * at 13,612 ms (`out/logs/gx3.log`), and a press window the guest never sampled could keep the
     * button down for the rest of the run. The press is still never lost: this call returns it.
     * Measured 2026-12-13 (gp). */
    int pending = -1;
    for (unsigned i = 0; i < s->count; i++)
        if (s->steps[i].mask && elapsed >= s->steps[i].ms && !s->steps[i].seen) {
            pending = (int)i;
            break;
        }
    s->held = pending;
    int candidate_step = overlay_step;
    uint32_t candidate = overlay;
    int pulse = 0;
    if (pending >= 0 && (overlay == 0 || pending != overlay_step)) {
        candidate_step = pending;
        candidate = s->steps[pending].mask;
        pulse = 1;
    }
    /* A guest detects a key by its press edge (the guest's own input update compares against the
     * previous mask). Two scripted press steps can fall between two guest reads when frames are
     * slow; delivering both on consecutive reads would merge them into one held button. Keep one
     * released read between two different press steps, exactly as the script's release step asks,
     * so every press edge survives any poll cadence. */
    if (candidate && candidate_step != s->last_step && s->last_mask != 0) {
        if (holding)
            *holding = -1;
        s->last_step = -1;
        s->last_mask = 0;
        return 0;
    }
    if (pulse) {
        if (holding)
            *holding = pending;
        s->steps[pending].seen = 1;
        s->held = -1;
    }
    s->last_step = candidate ? candidate_step : -1;
    s->last_mask = candidate;
    return candidate;
}

/* 1 when this overlay differs from the last one the caller was handed, and records it. */
int p2_input_changed(p2_input_script *s, uint32_t mask)
{
    if (!s || mask == s->applied)
        return 0;
    s->applied = mask;
    return 1;
}

/* A guest read returned `mask`: report only the step that produced that overlay, not every step
 * that happens to carry the same button bits. Marking all of them made a later press of the same
 * button count as already delivered before it was ever read, so a missed second tap could not be
 * replayed as a pulse. */
void p2_input_report(p2_input_script *s, uint32_t mask)
{
    if (!s || !mask || s->last_step < 0 || s->last_step >= (int)s->count)
        return;
    p2_input_step *st = &s->steps[s->last_step];
    if (!st->mask || (mask & st->mask) != st->mask)
        return;
    st->seen = 1;
    if (s->held == s->last_step)
        s->held = -1;
}
