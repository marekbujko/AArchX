/*
 * Rewritten code reached through a conditional branch on one bit.  The
 * function on the first page tests a bit of its argument and jumps, when it
 * is set, to code on the next host page; that jump is translated as a branch
 * on the bit (tbnz), which is linked straight to the target's translation
 * like any conditional branch.  Rewriting the target retires its block while
 * the testing block stays live, and the link has to be cut with it: the
 * unlinking code did not read this branch form, so the old body went on
 * running.  A second target is reached through the other sense of the test
 * (tbz).  Many rounds, as in smc_ras.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#define HOST_PAGE 0x4000u

static void put_ret_imm(uint8_t *p, uint32_t imm)
{
    p[0] = 0xb8; memcpy(p + 1, &imm, 4);
    p[5] = 0xc3;
}

/* test edi, 1 << bit; jcc target; mov eax, 7; ret */
static void put_tester(uint8_t *p, int bit, int jnz, const uint8_t *target)
{
    uint32_t mask = 1u << bit;
    p[0] = 0xf7; p[1] = 0xc7; memcpy(p + 2, &mask, 4);
    p[6] = 0x0f; p[7] = jnz ? 0x85 : 0x84;
    int32_t rel = (int32_t)(target - (p + 12));
    memcpy(p + 8, &rel, 4);
    p[12] = 0xb8; p[13] = 7; p[14] = 0; p[15] = 0; p[16] = 0;
    p[17] = 0xc3;
}

int main(void)
{
    uint8_t *raw = mmap(NULL, 4 * HOST_PAGE, PROT_READ | PROT_WRITE | PROT_EXEC,
                        MAP_ANON | MAP_PRIVATE, -1, 0);
    if (raw == MAP_FAILED) { printf("mmap failed\n"); return 1; }
    uint8_t *p0 = (uint8_t *)(((uintptr_t)raw + HOST_PAGE - 1) & ~(uintptr_t)(HOST_PAGE - 1));
    uint8_t *p1 = p0 + HOST_PAGE;
    uint8_t *set_target = p1, *clear_target = p1 + 0x40;

    put_tester(p0, 4, 1, set_target);            /* jumps when bit 4 is set */
    put_tester(p0 + 0x40, 9, 0, clear_target);   /* jumps when bit 9 is clear */
    uint32_t (*on_set)(uint32_t) = (uint32_t (*)(uint32_t))(void *)p0;
    uint32_t (*on_clear)(uint32_t) = (uint32_t (*)(uint32_t))(void *)(p0 + 0x40);

    unsigned bad_set = 0, bad_clear = 0, bad_through = 0;
    for (uint32_t round = 1; round <= 40; round++) {
        put_ret_imm(set_target, round);
        put_ret_imm(clear_target, 1000 + round);
        for (int i = 0; i < 200; i++) {
            if (on_set(0x10 | (uint32_t)i << 8) != round) bad_set++;
            if (on_clear((uint32_t)i & 0xff) != 1000 + round) bad_clear++;
            if (on_set((uint32_t)i << 8) != 7 || on_clear(0x200 | (uint32_t)i) != 7) bad_through++;
        }
    }
    if (!bad_set && !bad_clear && !bad_through) printf("OK\n");
    else printf("FAIL stale target of a set bit %u, of a clear bit %u, fall-through %u\n", bad_set, bad_clear, bad_through);
    return 0;
}
