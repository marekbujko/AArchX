/* tier_hot.c: a second of work spread over a few dozen small functions that call each other directly and through
   pointers, with a branch each way, a table access and a byte loop.  Long enough for the second tier's sampler to
   find them and lay them out again while they run (src/jit.c, "two tiers"); the sum must not change when it does. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define NOINLINE __attribute__((noinline))
static uint64_t table[1024];
static unsigned char bytes[4096];

static NOINLINE uint64_t leaf_a(uint64_t x) { return (x * 0x9e3779b97f4a7c15ull) ^ (x >> 29); }
static NOINLINE uint64_t leaf_b(uint64_t x) { return x & 1 ? x * 3 + 1 : x >> 1; }
static NOINLINE uint64_t leaf_c(uint64_t x) { table[x & 1023] ^= x; return table[(x >> 10) & 1023] + x; }
static NOINLINE uint64_t leaf_d(uint64_t x)
{
    uint64_t s = 0;
    for (unsigned i = (unsigned)(x & 15); i < 32; i++)
        s += bytes[(x + i * 37) & 4095];
    return s + x;
}
typedef uint64_t (*step)(uint64_t);
static step steps[4] = { leaf_a, leaf_b, leaf_c, leaf_d };

static NOINLINE uint64_t mid_x(uint64_t x, unsigned k)
{
    if (x & 0x40)
        x = leaf_a(x) + leaf_c(x >> 3);
    else
        x = leaf_b(x) ^ leaf_d(x + k);
    return steps[(x >> 7) & 3](x);
}
static NOINLINE uint64_t mid_y(uint64_t x, unsigned k)
{
    uint64_t y = steps[k & 3](x);
    if (y < x)
        y += mid_x(y, k + 1);
    return y ^ leaf_a(y + k);
}
static NOINLINE uint64_t top(uint64_t x, unsigned k)
{
    uint64_t r = 0;
    switch (k & 7) {
    case 0: r = mid_x(x, k); break;
    case 1: r = mid_y(x, k); break;
    case 2: r = mid_x(mid_y(x, k), k); break;
    case 3: r = leaf_c(x) + mid_y(x, k); break;
    case 4: r = mid_y(leaf_d(x), k + 3); break;
    case 5: r = leaf_a(mid_x(x, k)); break;
    case 6: r = mid_x(x, k) + mid_x(x + 1, k); break;
    default: r = mid_y(x, k) - leaf_b(x); break;
    }
    return r;
}

int main(void)
{
    for (unsigned i = 0; i < 1024; i++) table[i] = (uint64_t)i * 0x100000001b3ull;
    for (unsigned i = 0; i < 4096; i++) bytes[i] = (unsigned char)(i * 131 + 7);
    uint64_t sum = 0, x = 0x1234567;
    for (unsigned r = 0; r < 12000000u; r++) {
        x = top(x + r, r);
        sum += x;
        if ((r & 0xfffff) == 0xfffff) {
            char s[64];
            snprintf(s, sizeof s, "%u %016llx\n", r >> 20, (unsigned long long)sum);
            fputs(s, stdout);
        }
    }
    printf("sum %016llx\n", (unsigned long long)sum);
    return 0;
}
