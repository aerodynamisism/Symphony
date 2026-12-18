/* The scripted-input overlay (`src/runtime/modules/p2input.c`), driven by a measured record.
 *
 * The step list is the one a real guest run used (`out/logs/gx2.log`, `P2_PAD_SCRIPT=
 * "7000:4000,7400:0,12000:4000,12400:0,..."`): a Cross press at 7.0 s, released at 7.4 s, a second
 * press at 12.0 s, released at 12.4 s. The times below are the ones that run printed
 * (`scripted input at 7006/7400/12313/13612 ms`) and the read numbers it reported
 * (`guest read #421 buttons 0x4000`, `#445 0x0000`, `#540 0x4000`).
 *
 * The rules under test are the two the overlay exists for: a press is held until a read reports
 * it, and a press a read has reported is not applied a second time.
 */

#include "runtime/modules.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "input_script: FAILED: %s (line %d)\n", what, __LINE__);               \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

#define US(ms) ((uint64_t)(ms) * 1000ull)

int main(void)
{
    p2_input_script s;
    memset(&s, 0, sizeof(s));

    /* The measured spec, parsed with the parser the pad module uses. */
    unsigned n = p2_input_parse(&s, "7000:4000,7400:0,12000:4000,12400:0");
    CHECK(n == 4, "four steps parse");
    CHECK(s.steps[0].ms == 7000 && s.steps[0].mask == 0x4000u, "step 0 is Cross at 7000 ms");
    CHECK(s.steps[1].ms == 7400 && s.steps[1].mask == 0u, "step 1 is the release at 7400 ms");
    CHECK(s.steps[2].ms == 12000 && s.steps[2].mask == 0x4000u, "step 2 is Cross at 12000 ms");
    CHECK(s.steps[3].ms == 12400 && s.steps[3].mask == 0u, "step 3 is the release at 12400 ms");

    /* A malformed spec stops at the bad field; the good prefix still counts. */
    p2_input_script bad;
    memset(&bad, 0, sizeof(bad));
    CHECK(p2_input_parse(&bad, "100:1,nonsense") == 1, "a malformed field ends the parse");
    CHECK(p2_input_parse(&bad, "") == 0, "an empty spec has no steps");
    {
        /* The tutorial timeline now has 18 steps (two explicit Up taps), so the old 16-step
         * ceiling would silently drop the stick steps. */
        const char *wide =
            "18000:4000,24000:0,31000:10,31200:0,31600:10,31800:0,33000:4000,36000:0,"
            "43000:4000,44000:0,52000:4000,54000:0,60000:4000,62000:0,68000:4000,70000:0,"
            "72000:0:0:128,76000:0:255:128";
        p2_input_script long_spec;
        memset(&long_spec, 0, sizeof(long_spec));
        CHECK(p2_input_parse(&long_spec, wide) == 18, "an 18-step spec parses in full");
        CHECK(long_spec.steps[17].lx == 255u && long_spec.steps[17].ly == 128u,
              "the final stick step survives past the old 16-step cap");
    }
    {
        /* A full tutorial/level timeline can exceed 32 steps; the old ceiling silently dropped the
         * rest, so the guest stopped receiving presses after the 32nd step (measured 2026-12-16 in
         * the first level-drive run, where the last scripted line was step 32 at 142 s). */
        char spec[4096];
        size_t len = 0;
        for (unsigned i = 0; i < 40u; i++)
            len += (size_t)snprintf(spec + len, sizeof(spec) - len, "%s%u:%s", i ? "," : "",
                                    1000u + i * 500u, i == 32u ? "4000" : "0");
        p2_input_script deep;
        memset(&deep, 0, sizeof(deep));
        CHECK(p2_input_parse(&deep, spec) == 40, "a 40-step spec parses in full");
        CHECK(deep.steps[32].ms == 17000u && deep.steps[32].mask == 0x4000u,
              "step 33 keeps its time and mask");
        CHECK(deep.steps[39].ms == 20500u && deep.steps[39].mask == 0u,
              "step 40 keeps its time and mask");
        p2_input_begin(&deep, 0);
        int deep_hold = 0;
        /* Step index 32 (1-based 33) at 17,000 ms is now reached and delivered. */
        uint32_t dm = p2_input_mask(&deep, US(19000), &deep_hold);
        CHECK(dm == 0x4000u && deep_hold == 32, "a press past the old 32-step cap is delivered");
        p2_input_report(&deep, dm);
        CHECK(deep.steps[32].seen != 0 && deep.steps[0].seen == 0,
              "only the reported late step is marked seen");
        /* The cap is still finite and named. */
        memset(spec, 0, sizeof(spec));
        len = 0;
        for (unsigned i = 0; i < P2_INPUT_MAX_STEPS + 4u; i++)
            len += (size_t)snprintf(spec + len, sizeof(spec) - len, "%s%u:0", i ? "," : "",
                                    i * 10u);
        p2_input_script capped;
        memset(&capped, 0, sizeof(capped));
        CHECK(p2_input_parse(&capped, spec) == P2_INPUT_MAX_STEPS,
              "a spec longer than the cap parses exactly P2_INPUT_MAX_STEPS steps");
    }

    /* Optional stick axes: `ms:mask:lx:ly[:rx:ry]`, decimal 0..255 clamped, 128 centered. */
    p2_input_script axes;
    memset(&axes, 0, sizeof(axes));
    CHECK(p2_input_parse(&axes, "1000:4000:0:128,2000:0:128:64:300:0") == 2,
          "two steps with axes parse");
    CHECK(axes.axis_enabled == 1u, "axis-enabled spec is flagged");
    CHECK(axes.steps[0].lx == 0u && axes.steps[0].ly == 128u && axes.steps[0].rx == 128u &&
              axes.steps[0].ry == 128u,
          "left stick step stores lx/ly and centers right stick");
    CHECK(axes.steps[1].lx == 128u && axes.steps[1].ly == 64u && axes.steps[1].rx == 255u &&
              axes.steps[1].ry == 0u,
          "second step stores both sticks and clamps 300 to 255");
    CHECK(s.axis_enabled == 0u, "a button-only spec leaves axes untouched");
    uint8_t ax[4] = {1, 2, 3, 4};
    p2_input_begin(&axes, US(1000));
    CHECK(p2_input_time_axes(&axes, US(1000 + 999), ax) == 1, "axes are enabled before the first step");
    CHECK(ax[0] == 128u && ax[1] == 128u && ax[2] == 128u && ax[3] == 128u,
          "centered before the first step");
    CHECK(p2_input_time_axes(&axes, US(1000 + 1000), ax) == 1, "axes apply at the first step");
    CHECK(ax[0] == 0u && ax[1] == 128u && ax[2] == 128u && ax[3] == 128u,
          "left stick applies at 1000 ms");
    CHECK(p2_input_time_axes(&axes, US(1000 + 2000), ax) == 1, "axes advance at the second step");
    CHECK(ax[0] == 128u && ax[1] == 64u && ax[2] == 255u && ax[3] == 0u,
          "second step axes apply at 2000 ms");
    CHECK(p2_input_time_axes(&s, US(1000 + 7000), ax) == 0, "button-only spec reports no axes");

    /* A button-only step after an axis step keeps the previous stick state: pressing Cross while
     * aiming must not snap the stick back to center. */
    p2_input_script mixed;
    memset(&mixed, 0, sizeof(mixed));
    CHECK(p2_input_parse(&mixed, "1000:0:0:128,2000:4000,3000:0,4000:0:255:64") == 4,
          "mixed axis/button spec parses");
    CHECK(mixed.steps[1].has_axes == 0 && mixed.steps[0].has_axes == 1,
          "only the steps with a suffix carry axes");
    p2_input_begin(&mixed, 0);
    CHECK(p2_input_time_axes(&mixed, US(1500), ax) == 1 && ax[0] == 0u && ax[1] == 128u,
          "the first axis step applies");
    CHECK(p2_input_time_axes(&mixed, US(2500), ax) == 1 && ax[0] == 0u && ax[1] == 128u,
          "a button step keeps the previous left stick");
    CHECK(p2_input_time_axes(&mixed, US(3500), ax) == 1 && ax[0] == 0u && ax[1] == 128u,
          "a release step also keeps the previous axes");
    CHECK(p2_input_time_axes(&mixed, US(4500), ax) == 1 && ax[0] == 255u && ax[1] == 64u,
          "a later explicit axis step updates the stick");

    p2_input_begin(&s, US(1000));
    CHECK(p2_input_elapsed_ms(&s, US(1000)) == 0, "elapsed is zero at the start");
    CHECK(p2_input_elapsed_ms(&s, US(500)) == 0, "an earlier clock does not go negative");

    /* Read-only time view for the system dialog's pad poll: the latest step at or before the
     * time, and a release clears it without any guest read. */
    CHECK(p2_input_time_mask(&s, US(1000 + 6999)) == 0, "time view is empty before the first step");
    CHECK(p2_input_time_mask(&s, US(1000 + 7006)) == 0x4000u, "time view holds the press");
    CHECK(p2_input_time_mask(&s, US(1000 + 7405)) == 0, "time view clears on the release step");
    CHECK(s.held == -1 && s.steps[0].seen == 0, "the time view changes no script state");
    CHECK(p2_input_time_mask(&s, US(1000 + 12313)) == 0x4000u, "time view holds the second press");
    CHECK(p2_input_time_mask(&s, US(1000 + 12401)) == 0, "time view clears on the second release");

    int holding = 0;
    /* Before the first step: nothing, and nothing held yet. */
    uint32_t m = p2_input_mask(&s, US(1000 + 6999), &holding);
    CHECK(m == 0 && holding == -1, "no overlay before the first step");
    CHECK(p2_input_changed(&s, m) == 1, "the first mask is a change");
    CHECK(p2_input_changed(&s, m) == 0, "the same mask is not a change");

    /* The press: 7006 ms is what the run printed. */
    m = p2_input_mask(&s, US(1000 + 7006), &holding);
    CHECK(m == 0x4000u && holding == -1, "the press applies at its time");
    CHECK(p2_input_changed(&s, m) == 1, "the press is a change");

    /* A read reports it: it stops being "held for the guest". */
    p2_input_report(&s, 0x4000u);
    CHECK(s.steps[0].seen != 0, "the press step is marked reported");
    CHECK(s.held == -1, "nothing is held once a read reported the press");

    /* The release at 7400 ms, as the run printed. */
    m = p2_input_mask(&s, US(1000 + 7404), &holding);
    CHECK(m == 0 && holding == -1, "the release clears the overlay");
    CHECK(p2_input_changed(&s, m) == 1, "the release is a change");

    /* The second press, measured at 12313 ms: it is delivered, which the guest's own read #540
     * reported. This is the case that matters - the front end needs a second press. */
    m = p2_input_mask(&s, US(1000 + 12313), &holding);
    CHECK(m == 0x4000u, "the second press applies");
    CHECK(p2_input_changed(&s, m) == 1, "the second press is a change");
    p2_input_report(&s, 0x4000u);

    /* A press whose window falls between two reads is held, not lost. Time 17,000 ms is past
     * every step, so the script asks for no button; step 2 has been reported, so the first
     * unreported press is none - the overlay is 0. */
    m = p2_input_mask(&s, US(1000 + 17000), &holding);
    CHECK(m == 0 && holding == -1, "a reported press is not held again");

    /* A press whose window has passed without a read is dropped once the script's next step is due:
     * the release the script asked for wins. This is the (gp) fix - before it, the release of the
     * 12,400 ms step printed at 13,612 ms in a real run. */
    p2_input_script late_release;
    memset(&late_release, 0, sizeof(late_release));
    p2_input_parse(&late_release, "7000:4000,7400:0");
    p2_input_begin(&late_release, 0);
    m = p2_input_mask(&late_release, US(7100), &holding);
    CHECK(m == 0x4000u && holding == -1, "the press applies normally inside its own window");
    m = p2_input_mask(&late_release, US(9000), &holding);
    CHECK(m == 0x4000u && holding == 0, "a missed press is delivered once as a pulse");
    m = p2_input_mask(&late_release, US(9001), &holding);
    CHECK(m == 0 && holding == -1, "the next call honours the script's release");

    /* A press step with no release after it is held until a read reports it: that is the case the
     * hold rule exists for. */
    p2_input_script late;
    memset(&late, 0, sizeof(late));
    p2_input_parse(&late, "300:4000,3400:0");
    p2_input_begin(&late, 0);
    m = p2_input_mask(&late, US(9000), &holding);
    CHECK(m == 0x4000u && holding == 0, "a press no read reported is held for the next call");
    CHECK(p2_input_changed(&late, m) == 1, "the held press is a change");
    m = p2_input_mask(&late, US(9001), &holding);
    CHECK(m == 0, "the pulse is delivered once, then the release applies");
    CHECK(late.held == -1, "nothing is held after the pulse");

    /* Reporting one press marks only the step that produced it. A later tap of the same button
     * used to be marked seen at the same time, so if the guest missed its window it could never be
     * replayed. Two 200 ms Up taps are the menu-selection timeline now used. */
    p2_input_script taps;
    memset(&taps, 0, sizeof(taps));
    p2_input_parse(&taps, "1000:10,1200:0,2000:10,2200:0");
    p2_input_begin(&taps, 0);
    m = p2_input_mask(&taps, US(1000), &holding);
    CHECK(m == 0x10u && holding == -1, "the first Up tap applies at its time");
    p2_input_report(&taps, m);
    CHECK(taps.steps[0].seen != 0, "the first Up tap is marked reported");
    CHECK(taps.steps[2].seen == 0, "reporting the first tap does not mark the later tap");
    m = p2_input_mask(&taps, US(1300), &holding);
    CHECK(m == 0, "the release clears the first tap");
    m = p2_input_mask(&taps, US(2500), &holding);
    CHECK(m == 0x10u && holding == 2,
          "a missed later tap of the same button is delivered as a pulse");
    m = p2_input_mask(&taps, US(2501), &holding);
    CHECK(m == 0, "the later tap pulse is delivered once");

    /* Two missed press steps that fall between guest reads must not merge into one held button:
     * one released read separates the presses so the guest sees a fresh keydown edge for each. */
    p2_input_script queued;
    memset(&queued, 0, sizeof(queued));
    p2_input_parse(&queued, "1000:10,1200:0,1400:40,1600:0");
    p2_input_begin(&queued, 0);
    m = p2_input_mask(&queued, US(5000), &holding);
    CHECK(m == 0x10u && holding == 0, "the first queued tap is pulsed");
    m = p2_input_mask(&queued, US(5001), &holding);
    CHECK(m == 0, "a released read separates two queued presses");
    CHECK(queued.held == 2, "the second queued press stays pending through the release read");
    m = p2_input_mask(&queued, US(5002), &holding);
    CHECK(m == 0x40u && holding == 2, "the second queued tap is delivered after the release");
    m = p2_input_mask(&queued, US(5003), &holding);
    CHECK(m == 0, "the queued taps are done after the second pulse");

    /* P2_PAD_CONTROL: lines appended by a live controller become steps without disturbing the
     * earlier ones; relative delays anchor at the read that ingests them, and a line split across
     * two reads completes once. */
    {
        const char *path = "/tmp/p2_input_control_test.txt";
        remove(path);
        FILE *f = fopen(path, "w");
        if (f) {
            fputs("+0:4000:0:128\n+300:0\n+500:4000", f); /* last line has no newline yet */
            fclose(f);
        }
        p2_input_script ctl;
        memset(&ctl, 0, sizeof(ctl));
        p2_input_parse(&ctl, "");
        p2_input_begin(&ctl, 0); /* the control step times below are script-elapsed ms */
        p2_input_control cc;
        memset(&cc, 0, sizeof(cc));
        unsigned added = p2_input_ingest(&ctl, &cc, path, US(2000));
        CHECK(added == 2 && ctl.count == 2, "two complete control lines append two steps");
        CHECK(ctl.steps[0].ms == 2000u && ctl.steps[0].mask == 0x4000u &&
                  ctl.steps[0].has_axes == 1 && ctl.steps[0].lx == 0u && ctl.steps[0].ly == 128u,
              "a +delay line anchors at the ingest read and keeps its axes");
        CHECK(ctl.steps[1].ms == 2300u && ctl.steps[1].mask == 0u && ctl.steps[1].has_axes == 0,
              "the second relative line lands 300 ms after the read");
        f = fopen(path, "a");
        if (f) {
            fputs("\n", f);
            fclose(f);
        }
        added = p2_input_ingest(&ctl, &cc, path, US(2500));
        CHECK(added == 1 && ctl.count == 3, "a line split across reads completes exactly once");
        CHECK(ctl.steps[2].ms == 3000u && ctl.steps[2].mask == 0x4000u,
              "the completed trailing line keeps its delay from the completing read");
        f = fopen(path, "a");
        if (f) {
            fputs("# skip me\n3500:10:255:128\n", f);
            fclose(f);
        }
        added = p2_input_ingest(&ctl, &cc, path, US(2600));
        CHECK(added == 1 && ctl.count == 4, "comments are skipped and an absolute step appends");
        CHECK(ctl.steps[3].ms == 3500u && ctl.steps[3].mask == 0x10u &&
                  ctl.steps[3].has_axes == 1 && ctl.steps[3].lx == 255u,
              "the absolute step keeps its time, mask and axes");
        int ch = 0;
        CHECK(p2_input_mask(&ctl, US(2000), &ch) == 0x4000u,
              "an appended press is delivered at its time");
        remove(path);
    }

    /* A live controller can append a new relative pair before the previous pair's release
     * time in guest time (the ingest read lags the controller's wall clock).  The new steps
     * must stay ordered after the earlier release, or the overlay picks the new hold over
     * the release and the stick stays held. */
    {
        const char *path = "/tmp/p2_input_control_order_test.txt";
        remove(path);
        p2_input_script ord;
        memset(&ord, 0, sizeof(ord));
        p2_input_begin(&ord, 0);
        p2_input_control oc;
        memset(&oc, 0, sizeof(oc));
        FILE *f = fopen(path, "w");
        if (f) {
            fputs("+0:0:255:128\n+400:0:128:128\n", f);
            fclose(f);
        }
        CHECK(p2_input_ingest(&ord, &oc, path, US(2000)) == 2, "first live pair appends two steps");
        f = fopen(path, "a");
        if (f) {
            fputs("+0:0:0:128\n+400:0:128:128\n", f);
            fclose(f);
        }
        /* Ingested at 2300 ms, before the first pair's release at 2400 ms. */
        CHECK(p2_input_ingest(&ord, &oc, path, US(2300)) == 2, "second live pair appends two steps");
        CHECK(ord.steps[2].ms == 2400u && ord.steps[2].lx == 0u,
              "the new hold starts at the earlier release time, not before it");
        CHECK(ord.steps[3].ms == 2800u && ord.steps[3].lx == 128u,
              "the new release keeps its delay after the clamped hold");
        uint8_t ax[4] = {128, 128, 128, 128};
        CHECK(p2_input_time_axes(&ord, US(2399), ax) == 1 && ax[0] == 255u,
              "the first hold still applies until its release");
        CHECK(p2_input_time_axes(&ord, US(2400), ax) == 1 && ax[0] == 0u,
              "the second hold applies at the clamped start");
        CHECK(p2_input_time_axes(&ord, US(2800), ax) == 1 && ax[0] == 128u,
              "the second release centers the stick");
        remove(path);
    }

    /* A live control stream longer than the step capacity must keep delivering input:
     * consumed stick steps are compacted instead of the stream going silent at the cap.
     * Measured 2026-12-17: the interactive controller's 128-step script filled and every
     * later fire press was dropped, so the tutorial appeared to softlock after the
     * shots-left prompt. */
    {
        const char *path = "/tmp/p2_input_control_stream_test.txt";
        remove(path);
        p2_input_script stream;
        memset(&stream, 0, sizeof(stream));
        p2_input_begin(&stream, 0);
        p2_input_control sc;
        memset(&sc, 0, sizeof(sc));
        int wrote = 1;
        const unsigned cycles = P2_INPUT_MAX_STEPS * 3u;
        for (unsigned c = 0; c < cycles; c++) {
            FILE *f = fopen(path, "a");
            if (!f) {
                wrote = 0;
                break;
            }
            fputs("+0:0:255:128\n+40:0:128:128\n", f);
            fclose(f);
            const unsigned long long t = (unsigned long long)c * 100ull;
            p2_input_ingest(&stream, &sc, path, US(t));
            int h = 0;
            (void)p2_input_mask(&stream, US(t + 20ull), &h);
            (void)p2_input_mask(&stream, US(t + 60ull), &h);
        }
        CHECK(wrote, "the stream test file can be written");
        CHECK(stream.count <= P2_INPUT_MAX_STEPS,
              "a long live stream stays within the step array");
        FILE *f = fopen(path, "a");
        if (f) {
            fputs("+0:0:0:128\n+20:0:128:128\n+100:4000\n+200:0\n", f);
            fclose(f);
        }
        const unsigned long long end_t = (unsigned long long)cycles * 100ull;
        const unsigned added = p2_input_ingest(&stream, &sc, path, US(end_t));
        CHECK(added == 4, "steps after 3x the capacity are still appended");
        uint8_t ax[4] = {128, 128, 128, 128};
        CHECK(p2_input_time_axes(&stream, US(end_t + 10ull), ax) == 1 && ax[0] == 0u,
              "the newest stick step survives compaction");
        int ch = 0;
        CHECK(p2_input_mask(&stream, US(end_t + 100ull), &ch) == 0x4000u,
              "a press after the capacity was exceeded is delivered");
        p2_input_report(&stream, 0x4000u);
        CHECK(p2_input_mask(&stream, US(end_t + 220ull), &ch) == 0u,
              "the press release after the capacity was exceeded is delivered");
        remove(path);
    }

    if (g_failures) {
        fprintf(stderr, "input_script: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("input_script: ok\n");
    return 0;
}
