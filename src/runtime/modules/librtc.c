/* libSceRtc: the console's calendar clock.
 *
 * A PS4 RTC tick is one microsecond counted from 0001-01-01 00:00 (proleptic
 * Gregorian), not from the Unix epoch, and `sceRtcGetTickResolution` reports the
 * tick frequency as 1,000,000. That convention is what the references implement -
 * bbport's `runtime_rtc.c` (one microsecond per tick, `UNIX_EPOCH_TICKS` as the
 * 0001-01-01 base), Ryty's `libSceRtc/Export.cpp` and shadPS4's `rtc.cpp` - and the
 * two exports here are the ones this image imports (audit of its 514 stubs:
 * `0xD7C076352D72F545` and `0x8CC370A98AF847F9`). No code was copied: the base is
 * arithmetic (621,355,968,000,000,000 us = 62,135,596,800 s between the two epochs)
 * and the conversion is the host clock plus that offset.
 *
 * The guest has not called either export in a measured run yet, so both are
 * registered with the reference semantics and no call is claimed. When the save
 * path starts writing timestamps they are what it will read.
 */
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include "runtime/modules.h"

#define RTC_ERROR_INVALID_POINTER 0x80B50002u
#define RTC_TICK_RESOLUTION 1000000u
/* 0001-01-01 .. 1970-01-01 in microseconds: 719162 days * 86,400,000,000. */
#define RTC_UNIX_EPOCH_TICKS 62135596800000000ull

/* sceRtcGetCurrentTick(SceRtcTick *tick): ticks since 0001-01-01 in the out
 * parameter, 0 on success. The host clock is CLOCK_REALTIME, the same clock the
 * console's RTC keeps, so a save written here reads back on a console. */
static uint64_t h_rtc_current_tick(uint64_t tick, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                   uint64_t f)
{
    (void)b; (void)c; (void)d; (void)e; (void)f;
    if (!p2_hle_guest_writable(tick, sizeof(uint64_t)))
        return RTC_ERROR_INVALID_POINTER;
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
        return RTC_ERROR_INVALID_POINTER;
    uint64_t now = RTC_UNIX_EPOCH_TICKS + (uint64_t)ts.tv_sec * 1000000ull +
                   (uint64_t)(ts.tv_nsec / 1000);
    *(uint64_t *)(uintptr_t)tick = now;
    return 0;
}

/* sceRtcGetTickResolution(void) -> u32: microseconds per tick. */
static uint64_t h_rtc_tick_resolution(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                                      uint64_t f)
{
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    return RTC_TICK_RESOLUTION;
}

const p2_hle_export p2_hle_rtc[] = {
    {"libSceRtc", 0xD7C076352D72F545ull, "sceRtcGetCurrentTick", h_rtc_current_tick},
    {"libSceRtc", 0x8CC370A98AF847F9ull, "sceRtcGetTickResolution", h_rtc_tick_resolution},
    {NULL, 0, NULL, NULL},
};
