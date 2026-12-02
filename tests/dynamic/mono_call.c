/*
 * Indirect calls through an object's table of function pointers, as C++ and
 * managed code call virtual methods.  A site that has called one target only
 * is laid out again in the second tier as a comparison with that target and a
 * direct call, the per-site cache taking any other target.  Here every site
 * calls one method for a long time and then others, through the register and
 * through memory, with the method's result checked against direct calls each
 * round: a site that stays with its one target, one that changes target every
 * call after a while, one whose target is replaced in the table, and a
 * recursion through a table.  Built with -fno-optimize-sibling-calls so that
 * every site is a call, not a jump.  Run with OCERZ_TIER=2 the call sites are
 * laid out again after they first ran.  Prints OK.
 */
#include <stdint.h>
#include <stdio.h>

typedef struct Obj Obj;
struct Obj { uint64_t (*vf[2])(Obj *, uint64_t); uint64_t state; };

__attribute__((noinline)) static uint64_t ma(Obj *o, uint64_t x) { o->state += 1; return x * 6364136223846793005ull + 1; }
__attribute__((noinline)) static uint64_t mb(Obj *o, uint64_t x) { o->state += 2; return (x ^ (x >> 29)) * 0xbf58476d1ce4e5b9ull; }
__attribute__((noinline)) static uint64_t mc(Obj *o, uint64_t x) { o->state += 3; return x + 0x9e3779b97f4a7c15ull; }

static Obj oa = { { ma, mb }, 0 }, ob = { { mb, mc }, 0 };
static Obj *volatile pick[2] = { &oa, &ob };

__attribute__((noinline)) static uint64_t call0(Obj *o, uint64_t x) { return o->vf[0](o, x); }
__attribute__((noinline)) static uint64_t callk(Obj *o, int k, uint64_t x) { return o->vf[k](o, x); }

static uint64_t direct(Obj *o, int k, uint64_t x)
{
    uint64_t (*f)(Obj *, uint64_t) = o->vf[k];
    if (f == ma) return x * 6364136223846793005ull + 1;
    if (f == mb) return (x ^ (x >> 29)) * 0xbf58476d1ce4e5b9ull;
    return x + 0x9e3779b97f4a7c15ull;
}

static Obj fibo;
__attribute__((noinline)) static uint64_t fib(Obj *o, uint64_t n) { return n < 2 ? n : o->vf[0](o, n - 1) + o->vf[0](o, n - 2); }
__attribute__((noinline)) static uint64_t fib_direct(uint64_t n) { return n < 2 ? n : fib_direct(n - 1) + fib_direct(n - 2); }

static int bad;
static void check(const char *what, uint64_t got, uint64_t want)
{
    if (got != want) {
        printf("%s: %llu, want %llu\n", what, (unsigned long long)got, (unsigned long long)want);
        bad = 1;
    }
}

int main(void)
{
    uint64_t x = 1, y = 1;
    for (int i = 0; i < 400000; i++) {
        x = call0(&oa, x);
        y = direct(&oa, 0, y);
    }
    check("one target", x, y);

    for (int i = 0; i < 400000; i++) {
        Obj *o = i < 200000 ? &oa : pick[i & 1];
        x = call0(o, x);
        y = direct(o, 0, y);
    }
    check("then two", x, y);

    for (int i = 0; i < 400000; i++) {
        int k = i < 300000 ? 0 : i & 1;
        x = callk(&ob, k, x);
        y = direct(&ob, k, y);
    }
    check("other slot", x, y);

    for (int i = 0; i < 400000; i++) {
        if (i == 250000)
            oa.vf[0] = mc;
        x = call0(&oa, x);
        y = direct(&oa, 0, y);
    }
    check("table changed", x, y);

    fibo.vf[0] = fib;
    check("recursion", fib(&fibo, 25), fib_direct(25));

    if (!bad)
        printf("OK\n");
    return bad;
}
