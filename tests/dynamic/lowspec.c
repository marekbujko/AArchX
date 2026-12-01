/* lowspec.c: the same instructions reach memory on every side of the Wine layout's low window.
   Linked low (image base 8 GB, as run_low_golden_case links), its globals are below 12 GB; it maps one block
   near the top of the address space, where the window's bit is set, and two wherever the system puts them,
   which under AArchX is above 12 GB with that bit clear (LOWSPEC_WHERE=1 prints the addresses on stderr).
   A fifth block is mapped at 10 GB, in the window.
   walk() and poke() take each of them in turn through a base and displacement and through a base and index,
   so an access translated with the window's bit alone (src/jit.c, "an orr for a guard") is right for the
   first two kinds and must be learned for the third; then a store to a page made read-only must reach the
   handler with the address it was aimed at, and go through once the handler has opened the page.  A second
   thread exists throughout, so the accesses are the ordered ones, and straddle() stores across 16-byte
   boundaries, which an ordered store faults on by itself before the address is ever looked at. */
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define NOINLINE __attribute__((noinline))
#define N 4096
static uint64_t low_block[N];
static volatile uintptr_t fault_at;
static volatile int faults;

static NOINLINE uint64_t walk(const uint64_t *p, const uint32_t *order, unsigned n)
{
    uint64_t s = 0;
    for (unsigned i = 0; i + 1 < n; i++)
        s = s * 31 + p[i + 1] + p[order[i]];
    return s;
}

static NOINLINE void poke(uint64_t *p, const uint32_t *order, unsigned n, uint64_t v)
{
    for (unsigned i = 0; i < n; i++) {
        p[order[i]] ^= v + i;
        p[i] += p[order[i]] >> 7;
    }
}

static NOINLINE uint64_t straddle(unsigned char *p, uint64_t v)
{
    uint64_t s = 0;
    for (unsigned i = 0; i < 48; i++) {
        uint64_t *q = (uint64_t *)(void *)(p + 13 + 24 * i);
        *q = v + i;
        s = s * 33 + *(uint64_t *)(void *)(p + 11 + 24 * i);
    }
    return s;
}

static volatile int idle_stop;
static void *idle(void *arg)
{
    (void)arg;
    while (!idle_stop)
        usleep(1000);
    return NULL;
}

struct pair { uint64_t a, b; struct pair *next; };
static NOINLINE uint64_t chain(const struct pair *q)
{
    uint64_t s = 0;
    for (; q; q = q->next)
        s += q->a ^ (q->b << 1);
    return s;
}

static void on_fault(int sig, siginfo_t *si, void *ctx)
{
    (void)sig; (void)ctx;
    fault_at = (uintptr_t)si->si_addr;
    faults++;
    mprotect((void *)((uintptr_t)si->si_addr & ~(uintptr_t)16383), 16384, PROT_READ | PROT_WRITE);
}

int main(void)
{
    pthread_t helper;
    pthread_create(&helper, NULL, idle, NULL);
    static uint32_t order[N];
    uint64_t seed = 0x2545f4914f6cdd1dull;
    for (unsigned i = 0; i < N; i++) {
        seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
        order[i] = (uint32_t)(seed % N);
    }
    size_t bytes = N * sizeof(uint64_t);
    uint64_t *where[5];
    where[0] = low_block;
    where[4] = mmap((void *)0x280000000ull, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    where[1] = mmap((void *)0x7f8000000000ull, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    where[2] = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    where[3] = mmap(NULL, 64 * bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (int k = 1; k < 5; k++)
        if (where[k] == MAP_FAILED) { printf("map %d failed\n", k); return 1; }
    if (getenv("LOWSPEC_WHERE"))
        fprintf(stderr, "blocks at %p %p %p %p %p\n", (void *)where[0], (void *)where[1], (void *)where[2],
                (void *)where[3], (void *)where[4]);
    printf("low %d highbit %d\n", (int)((uintptr_t)where[0] < 0x300000000ull), (int)(((uintptr_t)where[1] >> 39) & 1));
    for (int k = 0; k < 5; k++)
        for (unsigned i = 0; i < N; i++)
            where[k][i] = (uint64_t)(k + 1) * 0x9e3779b97f4a7c15ull + i * 0x100000001b3ull;
    for (int round = 0; round < 6; round++)
        for (int k = 0; k < 5; k++) {
            poke(where[(k + round) % 5], order, N, (uint64_t)round * 77 + (uint64_t)k);
            printf("%d %d %016llx\n", round, k, (unsigned long long)walk(where[(k + round) % 5], order, N));
        }
    struct pair *links[5];
    for (int k = 0; k < 5; k++) {
        links[k] = (struct pair *)(void *)&where[k][64];
        links[k]->a = where[k][1];
        links[k]->b = where[k][2];
    }
    for (int k = 0; k < 5; k++)
        links[k]->next = k < 4 ? links[k + 1] : NULL;
    printf("chain %016llx\n", (unsigned long long)chain(links[0]));
    for (int k = 0; k < 5; k++)
        printf("straddle %d %016llx\n", k, (unsigned long long)straddle((unsigned char *)where[k] + 16384, 0x0123456789abcdefull * (uint64_t)(k + 1)));

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    for (int k = 2; k < 5; k++) {      /* the blocks the system placed, and the one in the window */
        mprotect(where[k], 16384, PROT_READ);
        poke(where[k], order, 8, 5);
        printf("fault %d: %d taken, at the block's start %d, %016llx\n", k, faults,
               (fault_at & ~(uintptr_t)16383) == (uintptr_t)where[k], (unsigned long long)walk(where[k], order, 64));
    }
    idle_stop = 1;
    pthread_join(helper, NULL);
    return 0;
}
