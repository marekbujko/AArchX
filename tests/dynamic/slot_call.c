/*
 * Calls through a rip-relative slot, call *slot(%rip), as a Windows import is
 * called.  The JIT compares the loaded target with the one the slot held when
 * the block was translated and makes a direct call when they agree; a slot
 * that has moved since takes the per-site cache and returns to the same
 * continuation.  Every result here is computed twice, once through the slot
 * and once by direct calls, and they must agree: a slot left alone, one moved
 * every call, every third call and every thousandth, a callee that moves the
 * slot it was called through, a callee that calls through a second slot, and
 * a recursion through a slot.  Prints OK.
 */
#include <stdint.h>
#include <stdio.h>

__attribute__((noinline)) uint64_t step_a(uint64_t x) { return x * 6364136223846793005ull + 1442695040888963407ull; }
__attribute__((noinline)) uint64_t step_b(uint64_t x) { return (x ^ (x >> 29)) * 0xbf58476d1ce4e5b9ull; }

uint64_t (*slot)(uint64_t) = step_a;
uint64_t (*inner)(uint64_t) = step_b;
uint64_t (*mover_slot)(uint64_t);
uint64_t (*fib_slot)(uint64_t);

__attribute__((noinline)) uint64_t through_inner(uint64_t x) { return inner(x) + 7; }
__attribute__((noinline)) uint64_t through_inner_direct(uint64_t x) { return step_b(x) + 7; }

static int moves;
__attribute__((noinline)) uint64_t mover(uint64_t x)
{
    moves++;
    mover_slot = step_a;
    return x ^ 0x5555;
}

__attribute__((noinline)) uint64_t fib(uint64_t n) { return n < 2 ? n : fib_slot(n - 1) + fib_slot(n - 2); }
__attribute__((noinline)) uint64_t fib_direct(uint64_t n) { return n < 2 ? n : fib_direct(n - 1) + fib_direct(n - 2); }

static int bad;
static void check(const char *what, uint64_t got, uint64_t want)
{
    if (got != want) {
        printf("%s: %llu, want %llu\n", what, (unsigned long long)got, (unsigned long long)want);
        bad = 1;
    }
}

static uint64_t run_slot(uint64_t n, uint64_t every)
{
    uint64_t x = 1;
    slot = step_a;
    for (uint64_t i = 0; i < n; i++) {
        x = slot(x);
        if (every && i % every == every - 1)
            slot = slot == step_a ? step_b : step_a;
    }
    return x;
}

static uint64_t run_direct(uint64_t n, uint64_t every)
{
    uint64_t x = 1;
    int a = 1;
    for (uint64_t i = 0; i < n; i++) {
        x = a ? step_a(x) : step_b(x);
        if (every && i % every == every - 1)
            a = !a;
    }
    return x;
}

int main(void)
{
    static const uint64_t everies[] = { 0, 1, 3, 1000 };
    for (int k = 0; k < 4; k++) {
        char what[32];
        snprintf(what, sizeof what, "every %llu", (unsigned long long)everies[k]);
        check(what, run_slot(300000, everies[k]), run_direct(300000, everies[k]));
    }

    uint64_t x = 3, y = 3;
    for (int i = 0; i < 200000; i++) {
        slot = through_inner;
        x = slot(x);
        y = through_inner_direct(y);
    }
    check("nested", x, y);

    x = 5;
    y = 5;
    for (int i = 0; i < 100000; i++) {
        mover_slot = mover;
        x = mover_slot(x);
        x = mover_slot(x);
        y = step_a(y ^ 0x5555);
    }
    check("moved by its callee", x, y);
    check("moves", (uint64_t)moves, 100000);

    fib_slot = fib;
    check("recursion", fib(27), fib_direct(27));

    if (!bad)
        printf("OK\n");
    return bad;
}
