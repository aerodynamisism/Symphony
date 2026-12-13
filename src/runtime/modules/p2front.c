/* The front manager's own begin: when to wait for the module and its loading record.
 *
 * The port runs the guest's own module begin (`0x402ecff0`, see libgnmdriver.c) once the switch's gate
 * is ready. Two things can be missing when it tries: the module object itself (the guest has not built
 * it yet) and the loading record the begin resolves from the realm (`0x402df5d0(realm, 0x40c19318)`,
 * a map lookup that answers 0 until the app has registered that content). Both are produced by the
 * guest's own per-frame code, so both are waited for a bounded number of flips and then reported.
 *
 * Measured 2026-12-13 (he/gx): the module wait uses 200 flips, and the record lookup was given up on
 * the first 0 it saw - which loses the begin for the rest of the run even if the record appears later.
 * This module is that one policy, so the retry is the same for both and a test can hold it.
 */

#include "runtime/modules.h"

int p2_front_wait(unsigned attempts, unsigned limit)
{
    return attempts < limit;
}
