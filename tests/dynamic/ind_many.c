/*
 * Indirect calls, indirect jumps and returns with far more targets than a
 * site's own cache holds.  2,048 small functions are entered through one
 * pointer table in a scattered order, so the one call site in main misses its
 * 32 entries nearly every time; each function ends in a switch that the
 * compiler lowers to a jump table, and a third of them return through a tail
 * call made by pointer, which leaves the caller's return off the host's
 * return stack.  What follows a miss is the words every such site shares
 * (src/jit.c, ind_slow) and the table every site shares (ind_wide), and a
 * wrong entry in either sends a call to the wrong function, which the sum
 * shows.  Against Rosetta.
 */
#include <stdint.h>
#include <stdio.h>

static uint64_t table[1 << 10];
typedef uint64_t (*fn_t)(uint64_t);
static fn_t roots[2048];

#define BODY(h)                                                                          \
    __attribute__((noinline)) static uint64_t f_##h(uint64_t x)                          \
    {                                                                                    \
        x = x * (2 * (0x##h) + 12345u) + (0x##h) * 977u + 1;                             \
        table[(x >> ((0x##h) % 23 + 3)) & 1023] ^= x;                                    \
        switch ((x >> 9) & 7) {                                                          \
        case 0: x += 3; break;                                                           \
        case 1: x ^= 0x55; break;                                                        \
        case 2: x -= (0x##h); break;                                                     \
        case 3: x = x << 1 | x >> 63; break;                                             \
        case 4: x *= 5; break;                                                           \
        case 5: x += x >> 7; break;                                                      \
        case 6: x = ~x; break;                                                           \
        default: x ^= x << 11; break;                                                    \
        }                                                                                \
        if ((0x##h) % 3 == 0 && (x & 0x30) == 0x30)                                      \
            return roots[(x >> 13) & 2047 & ~3u](x | 0x30000) ^ (0x##h);                 \
        return x;                                                                        \
    }
#define EACH16(M, p) M(p##0) M(p##1) M(p##2) M(p##3) M(p##4) M(p##5) M(p##6) M(p##7) \
                     M(p##8) M(p##9) M(p##a) M(p##b) M(p##c) M(p##d) M(p##e) M(p##f)
#define ROW(M, p) EACH16(M, p##0) EACH16(M, p##1) EACH16(M, p##2) EACH16(M, p##3) EACH16(M, p##4) EACH16(M, p##5) \
                  EACH16(M, p##6) EACH16(M, p##7) EACH16(M, p##8) EACH16(M, p##9) EACH16(M, p##a) EACH16(M, p##b) \
                  EACH16(M, p##c) EACH16(M, p##d) EACH16(M, p##e) EACH16(M, p##f)
#define ALL(M) ROW(M, 0) ROW(M, 1) ROW(M, 2) ROW(M, 3) ROW(M, 4) ROW(M, 5) ROW(M, 6) ROW(M, 7)
ALL(BODY)

#define NAME(h) f_##h,
static const fn_t all[2048] = { ALL(NAME) };

int main(void)
{
    for (int i = 0; i < 2048; i++)
        roots[i] = all[i];
    uint64_t x = 88172645463325252ull, sum = 0;
    for (int round = 0; round < 3; round++) {
        for (uint64_t i = 0; i < 400000; i++) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            sum += roots[x & 2047](x);
        }
        uint64_t mix = 0;
        for (int i = 0; i < 1024; i++)
            mix = mix * 31 + table[i];
        printf("%d %016llx %016llx\n", round, (unsigned long long)sum, (unsigned long long)mix);
    }
    return 0;
}
