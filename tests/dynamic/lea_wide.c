/*
 * lea with a displacement too wide for one add, with and without an index,
 * into a 64-bit and a 32-bit register, and into the register that is also the
 * index or the base.  Each result is checked against the same sum in C.
 * Prints OK.
 */
#include <stdint.h>
#include <stdio.h>
#define N(x) __attribute__((noinline)) static uint64_t x
N(l1)(uint64_t a) { uint64_t r; __asm__("lea 0xb55054e(%1), %0" : "=r"(r) : "r"(a)); return r; }
N(l2)(uint64_t a) { uint64_t r; __asm__("lea -0x7654321(%1), %0" : "=r"(r) : "r"(a)); return r; }
N(l3)(uint64_t a, uint64_t i) { uint64_t r; __asm__("lea 0x12345678(%1,%2,8), %0" : "=r"(r) : "r"(a), "r"(i)); return r; }
N(l4)(uint64_t a, uint64_t i) { uint64_t r = i; __asm__("lea -0x80000000(%1,%0,4), %0" : "+r"(r) : "r"(a)); return r; }
N(l5)(uint64_t a) { uint64_t r = a; __asm__("lea 0x7fffffff(%0), %0" : "+r"(r)); return r; }
N(l6)(uint64_t a, uint64_t i) { uint32_t r; __asm__("lea 0x89abcde(%1,%2,2), %0" : "=r"(r) : "r"(a), "r"(i)); return r; }
N(l7)(uint64_t a) { uint32_t r; __asm__("lea -0x10000(%1), %0" : "=r"(r) : "r"(a)); return r; }
N(l8)(uint64_t a, uint64_t i) { uint64_t r = a; __asm__("lea 0x5000(%0,%1,1), %0" : "+r"(r) : "r"(i)); return r; }

int main(void)
{
    static const uint64_t v[] = {0, 1, 0xffffffffull, 0x80000000ull, 0x123456789abcdefull, 0xfffffffffffffff0ull,
                                 0x7fffffffffffffffull};
    int bad = 0;
    for (int k = 0; k < 100000 && !bad; k++)
        for (int a = 0; a < 7; a++)
            for (int i = 0; i < 7; i++) {
                uint64_t x = v[a] + (uint64_t)k, y = v[i] - (uint64_t)k;
                bad |= l1(x) != x + 0xb55054eull;
                bad |= l2(x) != x - 0x7654321ull;
                bad |= l3(x, y) != x + y * 8 + 0x12345678ull;
                bad |= l4(x, y) != x + y * 4 - 0x80000000ull;
                bad |= l5(x) != x + 0x7fffffffull;
                bad |= l6(x, y) != (uint32_t)(x + y * 2 + 0x89abcdeull);
                bad |= l7(x) != (uint32_t)(x - 0x10000ull);
                bad |= l8(x, y) != x + y + 0x5000ull;
                if (bad) {
                    printf("wrong at k=%d a=%d i=%d\n", k, a, i);
                    break;
                }
            }
    if (!bad)
        printf("OK\n");
    return bad;
}
