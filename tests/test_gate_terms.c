/* Unit test for the gate term rule (pass ck).
 *
 * `0x402ece70` returns `A && B && ((C|D) & E)`. `C` is the screen's virtual readiness call, which
 * the probe can only read from the guest's own call site, so the term can be *unknown*. The rule
 * says when the gate still has an answer, and refuses to answer when the unknown `C` decides it:
 * printing that case as `0` is how a term nobody evaluated became "the wall" for several passes.
 */
#include <stdint.h>
#include <stdio.h>

static int failures;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

int p2_gate_value(unsigned a, unsigned b, int c, unsigned d, unsigned e);

static void test_rule(void)
{
    /* Loading not finished, or the module flag clear: closed whatever else says. */
    CHECK(p2_gate_value(0u, 1u, 1, 0u, 1u) == 0);
    CHECK(p2_gate_value(1u, 0u, 1, 0u, 1u) == 0);
    CHECK(p2_gate_value(0u, 0u, -1, 1u, 1u) == 0);

    /* D set decides it on its own: `(C|D)` is 1, so only E remains. */
    CHECK(p2_gate_value(1u, 1u, -1, 1u, 1u) == 1);
    CHECK(p2_gate_value(1u, 1u, -1, 1u, 0u) == 0);
    CHECK(p2_gate_value(1u, 1u, 0, 1u, 1u) == 1);

    /* D clear and E clear: closed, and C does not matter. */
    CHECK(p2_gate_value(1u, 1u, -1, 0u, 0u) == 0);
    CHECK(p2_gate_value(1u, 1u, 1, 0u, 0u) == 0);

    /* D clear, E set: the gate is exactly C, so an unknown C has no answer. */
    CHECK(p2_gate_value(1u, 1u, -1, 0u, 1u) == -1);
    CHECK(p2_gate_value(1u, 1u, 1, 0u, 1u) == 1);
    CHECK(p2_gate_value(1u, 1u, 0, 0u, 1u) == 0);
}

int main(void)
{
    test_rule();
    if (failures) {
        fprintf(stderr, "gate_terms: %d check(s) failed\n", failures);
        return 1;
    }
    printf("gate_terms: ok\n");
    return 0;
}
