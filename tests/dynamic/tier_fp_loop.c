/*
 * A loop of doubles that the second tier lays out again while the loop runs.
 * The loop is one block that branches to its own head, its doubles kept in
 * lanes across rounds, and retiring the block turns that branch into a jump to
 * its stop target.  The stop target has to write the lanes back to the xmm
 * registers before it leaves, as the loop's own exit does; when it did not,
 * the second tier's copy started from the values the loop was entered with
 * and the sum came out different in every run.  Run with OCERZ_TIER_USEC=500
 * so that the sampler finds the loop many times; the sums must be Rosetta's.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint64_t bits(double d)
{
    uint64_t u;
    memcpy(&u, &d, sizeof u);
    return u;
}

__attribute__((noinline)) static double run(uint64_t n, double x, double y)
{
    double acc = 0.0;
    for (uint64_t i = 0; i < n; i++) {
        x = x * 1.0000001 + 0.3;
        y = y * 0.9999999 - x * 0.25;
        acc += __builtin_sqrt(x * x + y * y) / (1.0 + (double)(i & 7));
        if (x > 1e6) x = 1.0;
        if (y < -1e6) y = 0.5;
    }
    return acc;
}

int main(void)
{
    for (int k = 0; k < 4; k++)
        printf("%016llx\n", (unsigned long long)bits(run(6000000, 1.0 + k, 0.5 - k)));
    return 0;
}
