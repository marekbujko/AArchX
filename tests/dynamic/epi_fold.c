/*
 * Epilogues of the form add rsp, N; pop ...; ret, with one to six pops and
 * locals of 8 to 232 bytes, each restoring registers the caller checks, and
 * one whose add sets a carry that a jc after the pops reads, so its flags are
 * live and its pops may not be folded into it.  Run many times so that the
 * second tier lays them out too.  Prints OK.
 */
#include <stdint.h>
#include <stdio.h>

#define EPI(name, n, pushes, clobber, pops)                                               \
    __attribute__((naked, noinline)) static uint64_t name(uint64_t x)                     \
    {                                                                                      \
        __asm__(pushes "sub $" #n ", %rsp\n mov %rdi, (%rsp)\n" clobber                    \
                "mov (%rsp), %rax\n add $1, %rax\n"                                        \
                "add $" #n ", %rsp\n" pops "ret\n");                                       \
    }
EPI(e1, 8, "push %rbx\n", "mov %rdi, %rbx\n", "pop %rbx\n")
EPI(e2, 24, "push %rbp\n push %rbx\n", "mov %rdi, %rbx\n mov %rdi, %rbp\n", "pop %rbx\n pop %rbp\n")
EPI(e3, 16, "push %rbp\n push %r14\n push %rbx\n", "mov %rdi, %rbx\n mov %rdi, %rbp\n mov %rdi, %r14\n",
    "pop %rbx\n pop %r14\n pop %rbp\n")
EPI(e4, 40, "push %rbp\n push %r15\n push %r14\n push %rbx\n",
    "mov %rdi, %rbx\n mov %rdi, %rbp\n mov %rdi, %r14\n mov %rdi, %r15\n", "pop %rbx\n pop %r14\n pop %r15\n pop %rbp\n")
EPI(e5, 232, "push %rbp\n push %r15\n push %r14\n push %r13\n push %rbx\n",
    "mov %rdi, %rbx\n mov %rdi, %rbp\n mov %rdi, %r13\n mov %rdi, %r14\n mov %rdi, %r15\n",
    "pop %rbx\n pop %r13\n pop %r14\n pop %r15\n pop %rbp\n")
EPI(e6, 8, "push %rbp\n push %r15\n push %r14\n push %r13\n push %r12\n push %rbx\n",
    "mov %rdi, %rbx\n mov %rdi, %rbp\n mov %rdi, %r12\n mov %rdi, %r13\n mov %rdi, %r14\n mov %rdi, %r15\n",
    "pop %rbx\n pop %r12\n pop %r13\n pop %r14\n pop %r15\n pop %rbp\n")

/* add rsp, 16 carries out when rsp + 16 wraps, which it never does: CF is 0 and the jc must not be taken. */
__attribute__((naked, noinline)) static uint64_t carry_live(uint64_t x)
{
    __asm__("push %rbx\n sub $16, %rsp\n mov %rdi, %rbx\n stc\n"
            "add $16, %rsp\n pop %rbx\n jc 1f\n mov $7, %rax\n ret\n1: mov $9, %rax\n ret\n");
}

__attribute__((noinline)) static int check(uint64_t (*f)(uint64_t), uint64_t x)
{
    uint64_t rbx, rbp, r12, r13, r14, r15, got;
    __asm__ volatile("mov %%rbx, %0\n mov %%rbp, %1\n mov %%r12, %2\n mov %%r13, %3\n mov %%r14, %4\n mov %%r15, %5"
                     : "=m"(rbx), "=m"(rbp), "=m"(r12), "=m"(r13), "=m"(r14), "=m"(r15));
    got = f(x);
    uint64_t a, b2, c, d, e, g;
    __asm__ volatile("mov %%rbx, %0\n mov %%rbp, %1\n mov %%r12, %2\n mov %%r13, %3\n mov %%r14, %4\n mov %%r15, %5"
                     : "=m"(a), "=m"(b2), "=m"(c), "=m"(d), "=m"(e), "=m"(g));
    return got == x + 1 && a == rbx && b2 == rbp && c == r12 && d == r13 && e == r14 && g == r15;
}

int main(void)
{
    uint64_t (*fs[])(uint64_t) = { e1, e2, e3, e4, e5, e6 };
    int bad = 0;
    for (uint64_t i = 0; i < 300000 && !bad; i++) {
        for (int k = 0; k < 6; k++)
            if (!check(fs[k], i * 0x9e3779b97f4a7c15ull)) {
                printf("e%d wrong at %llu\n", k + 1, (unsigned long long)i);
                bad = 1;
            }
        if (carry_live(i) != 7) {
            printf("carry_live wrong at %llu\n", (unsigned long long)i);
            bad = 1;
        }
    }
    if (!bad)
        printf("OK\n");
    return bad;
}
