/*
 * The second tier's sampler in the child of a fork.  A fork copies one thread,
 * so the child has no sampler; it is given one once it has translated some
 * blocks of its own, which a child that only execs never does.  The parent
 * warms a little code, forks, and the child runs sixty-four functions the
 * parent never ran, each a block or more to translate.  With OCERZ_TIER_LOG=1
 * both processes must say that their sampler started; the sums are the test's
 * own output.
 */
#include <stdio.h>
#include <stdint.h>
#include <sys/wait.h>
#include <unistd.h>

#define F(n) __attribute__((noinline)) static uint64_t f##n(uint64_t x) { return (x ^ (x >> 7)) * (2 * n + 3) + n; }
#define F8(a) F(a##0) F(a##1) F(a##2) F(a##3) F(a##4) F(a##5) F(a##6) F(a##7)
F8(1) F8(2) F8(3) F8(4) F8(5) F8(6) F8(7) F8(8)
typedef uint64_t (*fn)(uint64_t);
#define P8(a) f##a##0, f##a##1, f##a##2, f##a##3, f##a##4, f##a##5, f##a##6, f##a##7
static const fn fresh[64] = { P8(1), P8(2), P8(3), P8(4), P8(5), P8(6), P8(7), P8(8) };

__attribute__((noinline)) static uint64_t warm(uint64_t x)
{
    for (int i = 0; i < 200000; i++)
        x = x * 6364136223846793005ull + 1442695040888963407ull;
    return x;
}

int main(void)
{
    uint64_t seed = warm(1);
    fflush(stdout);
    pid_t child = fork();
    if (child < 0) { printf("fork failed\n"); return 1; }
    if (child == 0) {
        uint64_t sum = seed;
        for (int round = 0; round < 3; round++)
            for (int k = 0; k < 64; k++)
                sum = fresh[k](sum);
        printf("child %016llx\n", (unsigned long long)sum);
        fflush(stdout);
        _exit(0);
    }
    int status = 0;
    waitpid(child, &status, 0);
    printf("parent %016llx status %d\n", (unsigned long long)warm(seed), status);
    return 0;
}
