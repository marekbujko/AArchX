/* fault_flags.c: the flags a fault leaves behind.  Each routine sets the flags with one instruction, stores to a page
   that is read-only the first time, and reads the flags with the instruction right after the store: a jz, a jb, a
   jl or a pushfq.  The handler opens the page and returns, so the store runs again and what follows it must see
   the flags the first instruction left, though a translator that had fused that instruction with the branch never
   formed them (src/jit.c, build_fault_flag_recipes).  Each routine runs with the page shut and with it open, for
   six values: the two lines must agree, and be Rosetta's. */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

static uint64_t *page;
static volatile int faults;
static void on_fault(int sig, siginfo_t *si, void *ctx)
{
    (void)sig; (void)si; (void)ctx;
    faults++;
    mprotect(page, 16384, PROT_READ | PROT_WRITE);
}

#define BRANCH(jcc) jcc " 1f\n mov $1, %%eax\n jmp 2f\n 1: mov $2, %%eax\n 2:"
#define ROUTINE(name, producer, reader)                                                              \
    __attribute__((noinline)) static uint64_t name(uint64_t *p, uint64_t v, uint64_t w)             \
    {                                                                                                \
        uint64_t got;                                                                                \
        __asm__ volatile("test %%rsi, %%rsi\n" producer "\n mov %%rcx, (%%rdi)\n" reader             \
                         : "=a"(got), "+c"(v) : "D"(p), "S"(w) : "cc", "memory");                    \
        return got;                                                                                  \
    }
#define FOUR(name, producer)                                                                         \
    ROUTINE(name##_z, producer, BRANCH("jz"))                                                        \
    ROUTINE(name##_b, producer, BRANCH("jb"))                                                        \
    ROUTINE(name##_l, producer, BRANCH("jl"))                                                        \
    ROUTINE(name##_f, producer, "pushfq\n pop %%rax\n and $0x8d5, %%eax")
FOUR(f_dec, "dec %%rcx")
FOUR(f_inc, "inc %%rcx")
FOUR(f_sub, "sub $1, %%rcx")
FOUR(f_add, "add %%rsi, %%rcx")
FOUR(f_cmp, "cmp %%rsi, %%rcx")
FOUR(f_test, "test %%rcx, %%rcx")
FOUR(f_and, "and $6, %%rcx")
FOUR(f_xor, "xor %%rsi, %%rcx")
FOUR(f_neg, "neg %%rcx")
FOUR(f_dec32, "dec %%ecx")
FOUR(f_sub32, "sub %%esi, %%ecx")

/* A function's own frame: the flags of sub rsp, N and add rsp, N depend on where the stack is, so these are
   compared with the page shut against the page open, not with another machine's. */
#define FRAME(name, producer, undo, reader)                                                          \
    __attribute__((noinline)) static uint64_t name(uint64_t *p, uint64_t v, uint64_t w)             \
    {                                                                                                \
        uint64_t got;                                                                                \
        __asm__ volatile(producer "\n mov %%rcx, (%%rdi)\n" reader "\n" undo                        \
                         : "=a"(got), "+c"(v) : "D"(p), "S"(w) : "cc", "memory");                    \
        return got;                                                                                  \
    }
FRAME(r_sub_z, "sub $0x28, %%rsp", "lea 0x28(%%rsp), %%rsp", BRANCH("jz"))
FRAME(r_sub_b, "sub $0x28, %%rsp", "lea 0x28(%%rsp), %%rsp", BRANCH("jb"))
FRAME(r_sub_f, "sub $0x28, %%rsp", "lea 0x28(%%rsp), %%rsp", "pushfq\n pop %%rax\n and $0x8d5, %%eax")
FRAME(r_add_l, "add $-0x38, %%rsp", "lea 0x38(%%rsp), %%rsp", BRANCH("jl"))
FRAME(r_add_f, "add $-0x38, %%rsp", "lea 0x38(%%rsp), %%rsp", "pushfq\n pop %%rax\n and $0x8d5, %%eax")

typedef uint64_t (*routine)(uint64_t *, uint64_t, uint64_t);
#define ROW(name) { name##_z, name##_b, name##_l, name##_f }
int main(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    page = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    static const routine fn[][4] = { ROW(f_dec), ROW(f_inc), ROW(f_sub), ROW(f_add), ROW(f_cmp), ROW(f_test),
                                     ROW(f_and), ROW(f_xor), ROW(f_neg), ROW(f_dec32), ROW(f_sub32) };
    static const char *const name[] = { "dec", "inc", "sub", "add", "cmp", "test", "and", "xor", "neg", "dec32", "sub32" };
    static const uint64_t values[] = { 1, 0, 5, 0xffffffffffffffffull, 0x8000000000000000ull, 0x80000001ull };
    for (unsigned k = 0; k < sizeof fn / sizeof fn[0]; k++)
        for (unsigned i = 0; i < sizeof values / sizeof values[0]; i++)
            for (int shut = 1; shut >= 0; shut--) {
                int before = faults;
                uint64_t r[4];
                for (int c = 0; c < 4; c++) {
                    if (shut)
                        mprotect(page, 16384, PROT_READ);
                    r[c] = fn[k][c](page, values[i], values[(i + 2) % 6]);
                }
                printf("%s %016llx %s: jz %llu jb %llu jl %llu flags %03llx, %d faults\n", name[k],
                       (unsigned long long)values[i], shut ? "shut" : "open", (unsigned long long)r[0],
                       (unsigned long long)r[1], (unsigned long long)r[2], (unsigned long long)r[3], faults - before);
            }
    static const routine frame[] = { r_sub_z, r_sub_b, r_sub_f, r_add_l, r_add_f };
    int agree = 0;
    for (unsigned k = 0; k < sizeof frame / sizeof frame[0]; k++) {
        mprotect(page, 16384, PROT_READ);
        uint64_t shut = frame[k](page, 7, 9);
        uint64_t open = frame[k](page, 7, 9);
        agree += shut == open;
    }
    printf("frame: %d of 5 agree, %d faults\n", agree, faults);
    return 0;
}
