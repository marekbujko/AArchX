/*
 * Guest memory: the mapping tables, the 4 KB-guest-in-16 KB-host slot
 * machinery, and the host protections that follow from them.
 *
 * A host page is shared by up to four guest pages, so its protection is the
 * union of its slots' - minus write while the page is ARMED, which means
 * translations were made from code in it.  Arming is how self-modifying code is
 * caught: a later store (a guest JIT rewriting its own code, as V8 does with
 * plain stores into RWX pages) faults, the translations are dropped, and the
 * page is unarmed before the new bytes run.  Only code that itself sits in a
 * guest-writable slot can be rewritten by a store - code in an RX slot changes
 * only through mprotect/mmap, which invalidate on their own - so a page is
 * armed only when a writable slot overlaps the translated bytes, which leaves
 * Wine's PE images untouched where a .text tail shares a host page with a
 * writable section.
 *
 * The reverse direction matters just as much: a kernel copyout that meets a
 * read-only page does not fault, it fails, and a mach reply is destroyed with
 * it.  So the syscall layer unarms every armed page overlapping a buffer the
 * kernel is about to write, and retries once after unarming when a syscall
 * comes back EFAULT with armed pages about.  A counter of currently-armed pages
 * lets that whole check be skipped at zero.
 *
 * Wine's PE loader re-commits over live pages constantly, and the general path
 * costs a memset plus two mprotects per 16 KB page, so a run of whole pages
 * that all have to end up zeroed is replaced with one fresh anonymous mapping.
 * Pages shared with another process are excluded, and so is one specific
 * sibling slot: Wine's syscall-dispatcher slot at 0x7ffe1000, next to
 * KUSER_SHARED_DATA, is physically the shared file every process of the prefix
 * maps.  Zero-filling it for this process zeroes it for all of them, and until
 * this process stores its pointer a few instructions later every syscall
 * elsewhere calls NULL - Steam's CEF children died that way (2026-09-06).  The
 * value is identical in every process, so the slot is left alone.
 *
 * That holds only while ntdll.so loads at the same address everywhere, so a
 * Wine process reserves its identity arena at the fixed base
 * OCERZ_WINE_ARENA_BASE, falling back to the usual placement only if that
 * range is taken.  With the arena wherever the host put it, each process
 * stored a dispatcher address the others had never mapped, and whichever
 * process wrote the shared slot last sent every other one's syscalls into
 * unmapped memory - Wine's notepad died that way while wineboot was still
 * starting services.
 *
 * A guest mmap(MAP_FIXED) that comes back ENOMEM is indistinguishable from real
 * memory pressure inside the guest, and Chromium's allocator treats a refused
 * 4 KB commit as out-of-memory, so OCERZ_MAPFAILLOG names which test in the
 * fixed-mapping path refused instead of leaving it to guesswork.
 *
 * ocerz_mem_overlaps answers whether any part of a range lies in memory these
 * tables describe.  In cache mode every page a guest can name is here, but in
 * native mode the guest's heap is the host's, so a guest that unmaps or
 * protects a buffer native malloc or a native Mach call handed it names memory
 * no table here has ever seen, and native mode passes such a range to the host
 * kernel instead of refusing it.
 *
 * The general mapping path walks the range a 4 KB slot at a time, several
 * times over, and V8 reserves and releases gigabytes at startup, so 1 GB cost
 * 1.8 ms where Rosetta pays nothing.  A mapping onto slots that are all free,
 * starting on a host page, with no shared or armed page in its reach and its
 * guard-only pages uncommitted, ends in exactly the state one host mmap of the
 * data pages gives - zeroed, at the final protection, committed - so it takes
 * that mmap and fills the slot array directly.  A replacing mapping over
 * nothing qualifies too, which is every mapping at an address hint, since that
 * region was created a moment before.  Unmapping releases slots in runs of one
 * owner, and a fully free unshared range is made inaccessible with one mmap.
 * 1 GB reserve and release costs 0.45 ms that way.
 *
 * The low shadow puts the guest's first 12 GB at another host address, so a
 * host pointer below 12 GB that a service or the kernel hands the guest names
 * the guest's own memory at that number, and has to be aliased into the
 * shadow before the guest can read it (see syscall.c).  The identity arena
 * starts at 12 GB, so the kernel placed its mappings in the free host space
 * below it, where Wine and Unity keep their memory too: IOSurface's records
 * landed on numbers the guest already used, where they cannot be aliased,
 * and R.E.P.O. failed to start in three launches of five, on wild pointers
 * in Wine's fault path; with that space reserved, eight launches of ten
 * reached the menu.  A low-shadow process therefore
 * reserves every free host range between 4 GB and 12 GB, at startup and again
 * after each alias, and the kernel maps above the arena instead, where guest
 * and host addresses are the same (OCERZ_NO_LOW_HOLE_FILL=1 turns it off).
 *
 * In native mode the guest calls the host's own libraries, so host pointers
 * below 12 GB reach it all the time: an object from the first malloc region at
 * 4 GB, a structure on the main thread's stack at 5.7 GB, a constant in the
 * shared cache between 6 and 11 GB.  Translated code reads every address below
 * 12 GB through the shadow, so ocerz_mem_pin_host_low remaps each readable host
 * region there into the shadow at the same offset, where the guest reads and
 * writes the host's own pages, and pins it: a fixed mapping, a claim or a
 * shared overlay that touches a pinned range is refused, and an unmap or a
 * protection change leaves the pinned part alone.  It runs once the main image
 * is mapped, and leaves out any page the guest already holds; that is where an
 * x86 executable's fixed segments win over the host, as Wine's loader at 8 GB
 * does over the shared cache.  Ranges the guest never maps stay the host's.
 * The free host space left below 12 GB is then reserved again, as the hole
 * fill above does at startup, so a host allocation made later cannot land
 * where the guest would see the shadow instead of it.  In a process that pins,
 * a value below 64 KB is nobody's memory and crosses unchanged (ocerz_g2h).
 * OCERZ_PINLOG=1 prints each range as it is pinned, OCERZ_NO_LOW_PIN=1 turns
 * pinning off.
 *
 * The host puts the identity arena at the same address launch after launch,
 * so a slid executable and the dylibs the bump allocator places after it land
 * where they did last time.  OCERZ_GUEST_SLIDE moves both up by that many
 * bytes (rounded to a host page, at most 256 MB), which is how the translation
 * cache's image records are checked against a different slide.
 *
 * The x86 commpage is a template plus one live field: the boot time in
 * microseconds at 0xc8 (_COMM_PAGE_BOOTTIME_USEC), read from the host's
 * kern.boottime once.  Left zero, libsystem's _mach_boottime_usec fell back
 * to sysctlbyname("kern.boottime") twice per call, and corecrypto's rng asks
 * for CLOCK_MONOTONIC on every arc4random_buf: four sysctl traps and a
 * gettimeofday each, 48% of a sqlite run that calls randomblob() per row.
 */
#include "ocerz/mem.h"
#include "ocerz/mode.h"

#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>

#define OCERZ_GUEST_PAGE OCERZ_GUEST_PAGE_SIZE
#define OCERZ_HOST_PAGE  OCERZ_HOST_PAGE_SIZE

static pthread_mutex_t map_lock = PTHREAD_MUTEX_INITIALIZER;

extern int ocerz_jit_lock_held_self(void);

static void map_lock_acquire(void)
{
    ocerz_critical_depth++;
    static int lg = -1;
    if (lg < 0) lg = getenv("OCERZ_JITLOCKLOG") ? 1 : 0;
    if (lg && ocerz_jit_lock_held_self()) {
        static int once;
        if (once++ < 6)
            fprintf(stderr, "ocerz: LOCKORDER[%d] map_lock wanted while holding jit_lock (ABBA risk)\n",
                    (int)getpid());
    }
    pthread_mutex_lock(&map_lock);
}

static void map_lock_release(void)
{
    pthread_mutex_unlock(&map_lock);
    ocerz_critical_depth--;
}

static pthread_mutex_t g_initgate_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_initgate_cv = PTHREAD_COND_INITIALIZER;
static volatile int g_init_released = 1;

void ocerz_init_gate_arm(void)
{
    pthread_mutex_lock(&g_initgate_m);
    g_init_released = getenv("WINEARCH") ? 0 : 1;
    pthread_mutex_unlock(&g_initgate_m);
}

void ocerz_init_gate_release(void)
{
    pthread_mutex_lock(&g_initgate_m);
    if (!g_init_released) {
        g_init_released = 1;
        pthread_cond_broadcast(&g_initgate_cv);
        if (getenv("OCERZ_THRLOG"))
            fprintf(stderr, "ocerz: INITGATE released pid=%d\n", (int)getpid());
    }
    pthread_mutex_unlock(&g_initgate_m);
}

void ocerz_init_gate_wait(void)
{
    pthread_mutex_lock(&g_initgate_m);
    while (!g_init_released)
        pthread_cond_wait(&g_initgate_cv, &g_initgate_m);
    pthread_mutex_unlock(&g_initgate_m);
}

void ocerz_init_gate_prefork(void)
{
    pthread_mutex_lock(&g_initgate_m);
}

void ocerz_init_gate_postfork_parent(void)
{
    pthread_mutex_unlock(&g_initgate_m);
}

void ocerz_init_gate_postfork_child(void)
{
    g_init_released = 1;
    pthread_mutex_unlock(&g_initgate_m);
}

uint64_t ocerz_guest_base;
uint64_t ocerz_arena_lo;
uint64_t ocerz_arena_hi;
uint64_t ocerz_guest_slide;
uint64_t ocerz_low_base;
uint64_t ocerz_top_base;
int ocerz_low_spec_ok;
uint8_t *ocerz_commpage;

static uint64_t bump_next;
static uint64_t alloc_floor;

static uint64_t align_up(uint64_t value, uint64_t align)
{
    return (value + (align - 1)) & ~(align - 1);
}

#define MEM_SLOT_OWNER_MASK 0x00ffffffu
#define MEM_SLOT_PROT_SHIFT 24
#define MEM_SLOT_PROT_MASK  0x07000000u
#define MEM_SLOT_GUARD      0x80000000u

#define MEM_SHARED_SLOT_MASK 0x0fu
#define MEM_SHARED_PADDED    0x40u
#define MEM_SHARED_PHYSICAL  0x80u

typedef struct {
    uint64_t guard_lo;
    uint64_t guard_hi;
    uint32_t live_slots;
    uint32_t next_free;
    uint16_t region;
    uint8_t active;
} MemOwner;

typedef struct {
    uint64_t glo;
    uint64_t ghi;
    uint8_t *bm;
    uint8_t *shared;
    uint8_t *armed;
    uint32_t *slots;
    uint64_t *used;
    uint64_t *edge;
} MemRegion;

#define MEM_REGION_MAX 128
static MemRegion regions[MEM_REGION_MAX];
static long g_armed_live;
static int region_n;

static MemOwner *owners;
static uint32_t owner_n;
static uint32_t owner_cap;
static uint32_t owner_free;

#define OCERZ_CP_BOOTTIME_USEC 0xc8

void ocerz_commpage_init(void)
{
    if (ocerz_commpage)
        return;
    uint8_t *cp = (uint8_t *)calloc(1, 0x4000);
    if (!cp)
        return;
    static const uint8_t tmpl[0x70] = {
        0x63, 0x6f, 0x6d, 0x6d, 0x70, 0x61, 0x67, 0x65, 0x20, 0x36, 0x34, 0x2d, 0x62, 0x69, 0x74, 0x00,
        0xaf, 0x1f, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0e, 0x00,
        0xaf, 0x1f, 0x0c, 0x00, 0x00, 0x00, 0x40, 0x00, 0xad, 0xdb, 0xba, 0x00, 0x00, 0x00, 0x00, 0x00,
        0xe8, 0x03, 0x00, 0x00, 0x0c, 0x0c, 0x0c, 0x03, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00,
        0xec, 0x5e, 0x3b, 0x57, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x0e, 0x0c, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x01, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    memcpy(cp, tmpl, sizeof tmpl);
    /* The CPU counts and the memory size are this Mac's, as the kernel's commpage (Rosetta's) has them.  The
       template's are another machine's, 12 CPUs and 32 GB against this one's 10 and 16 GB from sysctl, and a
       program that sized its threads or caches from the commpage got the other machine's. */
    int n = 0;
    size_t nl = sizeof n;
    if (sysctlbyname("hw.logicalcpu_max", &n, &nl, NULL, 0) == 0 && n > 0 && n < 256)
        cp[0x12] = cp[0x22] = cp[0x36] = (uint8_t)n;
    nl = sizeof n;
    if (sysctlbyname("hw.activecpu", &n, &nl, NULL, 0) == 0 && n > 0 && n < 256)
        cp[0x34] = (uint8_t)n;
    nl = sizeof n;
    if (sysctlbyname("hw.physicalcpu_max", &n, &nl, NULL, 0) == 0 && n > 0 && n < 256)
        cp[0x35] = (uint8_t)n;
    uint64_t mem = 0;
    size_t ml = sizeof mem;
    if (sysctlbyname("hw.memsize", &mem, &ml, NULL, 0) == 0 && mem)
        memcpy(cp + 0x38, &mem, sizeof mem);
    struct timeval bt;
    size_t btl = sizeof bt;
    if (sysctlbyname("kern.boottime", &bt, &btl, NULL, 0) == 0 && btl == sizeof bt) {
        uint64_t us = (uint64_t)bt.tv_sec * 1000000u + (uint64_t)bt.tv_usec;
        memcpy(cp + OCERZ_CP_BOOTTIME_USEC, &us, sizeof us);
    }
    ocerz_commpage = cp;
}

static uint64_t round_down(uint64_t v)
{
    return v & ~(OCERZ_HOST_PAGE - 1);
}

static uint64_t round_up(uint64_t v)
{
    return (v + OCERZ_HOST_PAGE - 1) & ~(OCERZ_HOST_PAGE - 1);
}

static uint64_t guest_round_down(uint64_t v)
{
    return v & ~(OCERZ_GUEST_PAGE - 1);
}

static uint64_t guest_round_up(uint64_t v)
{
    return (v + OCERZ_GUEST_PAGE - 1) & ~(OCERZ_GUEST_PAGE - 1);
}

static int host_prot(int prot)
{
    int p = 0;
    if (prot & PROT_READ)
        p |= PROT_READ;
    if (prot & PROT_WRITE)
        p |= PROT_READ | PROT_WRITE;
    if (prot & PROT_EXEC)
        p |= PROT_READ;
    return p;
}
static int page_host_prot(const MemRegion *r, size_t i, int guest_prot)
{
    int p = host_prot(guest_prot);
    if (r->armed && r->armed[i])
        p &= ~PROT_WRITE;
    return p;
}

static MemRegion *region_for_range(uint64_t lo, uint64_t hi)
{
    if (hi <= lo)
        return NULL;
    int n = __atomic_load_n(&region_n, __ATOMIC_ACQUIRE);
    for (int k = 0; k < n; k++)
        if (lo >= regions[k].glo && hi <= regions[k].ghi)
            return &regions[k];
    return NULL;
}

static size_t pg_index(const MemRegion *r, uint64_t gaddr)
{
    return (size_t)((round_down(gaddr) - r->glo) / OCERZ_HOST_PAGE);
}

static size_t slot_index(const MemRegion *r, uint64_t gaddr)
{
    return (size_t)((guest_round_down(gaddr) - r->glo) / OCERZ_GUEST_PAGE);
}

static uint32_t slot_load(const MemRegion *r, size_t i)
{
    return r->slots ? __atomic_load_n(&r->slots[i], __ATOMIC_ACQUIRE) : 0;
}

static uint32_t slot_owner(uint32_t state)
{
    return state & MEM_SLOT_OWNER_MASK;
}

static int slot_is_data(uint32_t state)
{
    return slot_owner(state) != 0 && !(state & MEM_SLOT_GUARD);
}

static uint32_t slot_data_state(uint32_t owner, int prot)
{
    return owner | ((uint32_t)(prot & 7) << MEM_SLOT_PROT_SHIFT);
}

static unsigned slot_class(uint32_t state)
{
    return slot_is_data(state) ? 8u | ((state & MEM_SLOT_PROT_MASK) >> MEM_SLOT_PROT_SHIFT) : 0u;
}

static size_t region_slots(const MemRegion *r)
{
    return (size_t)((r->ghi - r->glo) / OCERZ_GUEST_PAGE);
}

static void word_bit_put(uint64_t *w, size_t i, int on)
{
    if (on)
        w[i >> 6] |= 1ull << (i & 63);
    else
        w[i >> 6] &= ~(1ull << (i & 63));
}

static void word_bits_fill(uint64_t *w, size_t i0, size_t i1, int on)
{
    for (; i0 < i1 && (i0 & 63); i0++)
        word_bit_put(w, i0, on);
    for (; i0 + 64 <= i1; i0 += 64)
        w[i0 >> 6] = on ? ~0ull : 0;
    for (; i0 < i1; i0++)
        word_bit_put(w, i0, on);
}

static size_t word_bit_next(const uint64_t *w, size_t i, size_t n, int on)
{
    while (i < n) {
        uint64_t v = (on ? w[i >> 6] : ~w[i >> 6]) & (~0ull << (i & 63));
        if (v) {
            size_t j = (i & ~(size_t)63) + (size_t)__builtin_ctzll(v);
            return j < n ? j : n;
        }
        i = (i | 63) + 1;
    }
    return n;
}

static size_t word_bit_prev(const uint64_t *w, size_t i)
{
    for (;;) {
        uint64_t v = w[i >> 6] & (~0ull >> (63 - (i & 63)));
        if (v)
            return (i & ~(size_t)63) + 63 - (size_t)__builtin_clzll(v);
        if (i < 64)
            return 0;
        i = (i & ~(size_t)63) - 1;
    }
}

static void slot_edge_sync(const MemRegion *r, size_t i)
{
    if (i >= region_slots(r))
        return;
    unsigned prev = i ? slot_class(slot_load(r, i - 1)) : 0;
    word_bit_put(r->edge, i, slot_class(slot_load(r, i)) != prev);
}

static void slot_edges_uniform(const MemRegion *r, size_t i0, size_t i1)
{
    if (i0 >= i1)
        return;
    word_bits_fill(r->edge, i0, i1, 0);
    slot_edge_sync(r, i0);
    slot_edge_sync(r, i1);
}

static void slot_store(const MemRegion *r, size_t i, uint32_t value)
{
    if (!r->slots)
        return;
    __atomic_store_n(&r->slots[i], value, __ATOMIC_RELEASE);
    word_bit_put(r->used, i, value != 0);
    slot_edge_sync(r, i);
    slot_edge_sync(r, i + 1);
}

static int bit_test(const MemRegion *r, size_t i)
{
    return r->bm && (__atomic_load_n(&r->bm[i >> 3], __ATOMIC_ACQUIRE) &
                     (uint8_t)(1u << (i & 7)));
}

static void bit_set(const MemRegion *r, size_t i)
{
    if (r->bm)
        __atomic_fetch_or(&r->bm[i >> 3], (uint8_t)(1u << (i & 7)),
                          __ATOMIC_RELEASE);
}

static void bit_clr(const MemRegion *r, size_t i)
{
    if (r->bm)
        __atomic_fetch_and(&r->bm[i >> 3], (uint8_t)~(1u << (i & 7)),
                           __ATOMIC_RELEASE);
}

static uint8_t shared_load(const MemRegion *r, size_t i)
{
    return r->shared ? r->shared[i] : 0;
}

static void shared_store(const MemRegion *r, size_t i, uint8_t value)
{
    if (r->shared)
        r->shared[i] = value;
}

static uint8_t shared_slot_bit(uint64_t gaddr)
{
    return (uint8_t)(1u << ((gaddr & (OCERZ_HOST_PAGE - 1)) /
                             OCERZ_GUEST_PAGE));
}

static MemRegion *region_add(uint64_t glo, uint64_t ghi)
{
    if (region_n >= MEM_REGION_MAX)
        return NULL;
    uint64_t npages = (ghi - glo) / OCERZ_HOST_PAGE;
    uint64_t nslots = (ghi - glo) / OCERZ_GUEST_PAGE;
    uint8_t *bm = (uint8_t *)calloc(1, (size_t)((npages + 7) / 8));
    uint8_t *shared = (uint8_t *)calloc((size_t)npages, sizeof(*shared));
    uint8_t *armed = (uint8_t *)calloc((size_t)npages, sizeof(*armed));
    uint32_t *slots = (uint32_t *)calloc((size_t)nslots, sizeof(*slots));
    uint64_t *used = (uint64_t *)calloc((size_t)((nslots + 63) / 64), sizeof(*used));
    uint64_t *edge = (uint64_t *)calloc((size_t)((nslots + 63) / 64), sizeof(*edge));
    if (!bm || !shared || !armed || !slots || !used || !edge) {
        free(bm);
        free(shared);
        free(armed);
        free(slots);
        free(used);
        free(edge);
        return NULL;
    }
    regions[region_n].glo = glo;
    regions[region_n].ghi = ghi;
    regions[region_n].bm = bm;
    regions[region_n].shared = shared;
    regions[region_n].armed = armed;
    regions[region_n].slots = slots;
    regions[region_n].used = used;
    regions[region_n].edge = edge;
    MemRegion *result = &regions[region_n];
    __atomic_store_n(&region_n, region_n + 1, __ATOMIC_RELEASE);
    return result;
}

static int guest_range(uint64_t gaddr, uint64_t len, uint64_t *lo, uint64_t *hi)
{
    if (len == 0 || gaddr > UINT64_MAX - len)
        return 0;
    uint64_t end = gaddr + len;
    if (end > UINT64_MAX - (OCERZ_GUEST_PAGE - 1))
        return 0;
    *lo = guest_round_down(gaddr);
    *hi = guest_round_up(end);
    return *lo < *hi;
}

static int allocation_guard_end(uint64_t data_hi, uint64_t *guard_hi)
{
    if (data_hi > UINT64_MAX - (OCERZ_HOST_PAGE - 1))
        return 0;
    uint64_t aligned = round_up(data_hi);
    if (aligned > UINT64_MAX - OCERZ_HOST_PAGE)
        return 0;
    *guard_hi = aligned + OCERZ_HOST_PAGE;
    return 1;
}

static int map_refuse(int site, uint64_t lo, uint64_t hi, int rc)
{
    static int lg = -1;
    if (lg < 0) lg = getenv("OCERZ_MAPFAILLOG") ? 1 : 0;
    if (lg)
        fprintf(stderr, "ocerz: MAPFAIL[%d] site=%d range=[%#llx,%#llx) rc=%d\n",
                (int)getpid(), site, (unsigned long long)lo,
                (unsigned long long)hi, rc);
    return rc;
}

#define PIN_MAX 256
static struct { uint64_t lo, hi; } g_pin[PIN_MAX];
static int g_pin_n;
uint8_t *ocerz_pin_map;

static int pinned_overlap(uint64_t lo, uint64_t hi)
{
    for (int i = 0; i < g_pin_n; i++)
        if (lo < g_pin[i].hi && hi > g_pin[i].lo)
            return 1;
    return 0;
}

int ocerz_mem_pinned(uint64_t gaddr, uint64_t len)
{
    return g_pin_n && len && pinned_overlap(gaddr, gaddr + len);
}

/* Calls fn on each part of [lo, hi) outside the pinned ranges, in order, and
   answers the first failure. */
static int for_unpinned(uint64_t lo, uint64_t hi, int (*fn)(uint64_t, uint64_t, int), int arg)
{
    while (lo < hi) {
        uint64_t end = hi, skip = 0;
        for (int i = 0; i < g_pin_n; i++) {
            if (g_pin[i].hi <= lo || g_pin[i].lo >= hi)
                continue;
            if (g_pin[i].lo <= lo) {
                if (g_pin[i].hi > skip)
                    skip = g_pin[i].hi;
            } else if (g_pin[i].lo < end) {
                end = g_pin[i].lo;
            }
        }
        if (skip) {
            lo = skip;
            continue;
        }
        int rc = fn(lo, end, arg);
        if (rc != OCERZ_OK)
            return rc;
        lo = end;
    }
    return OCERZ_OK;
}

static uint32_t owner_create_locked(const MemRegion *r, uint32_t live_slots,
                                    uint64_t guard_lo, uint64_t guard_hi)
{
    uint32_t id;
    if (owner_free) {
        id = owner_free;
        owner_free = owners[id - 1].next_free;
    } else {
        if (owner_n == MEM_SLOT_OWNER_MASK)
            return 0;
        if (owner_n == owner_cap) {
            uint32_t new_cap = owner_cap ? owner_cap * 2 : 256;
            if (new_cap < owner_cap || new_cap > MEM_SLOT_OWNER_MASK)
                new_cap = MEM_SLOT_OWNER_MASK;
            MemOwner *grown = (MemOwner *)realloc(owners,
                                                  (size_t)new_cap * sizeof(*grown));
            if (!grown)
                return 0;
            memset(grown + owner_cap, 0,
                   (size_t)(new_cap - owner_cap) * sizeof(*grown));
            owners = grown;
            owner_cap = new_cap;
        }
        id = ++owner_n;
    }

    MemOwner *owner = &owners[id - 1];
    owner->guard_lo = guard_lo;
    owner->guard_hi = guard_hi;
    owner->live_slots = live_slots;
    owner->next_free = 0;
    owner->region = (uint16_t)(r - regions);
    owner->active = 1;
    return id;
}

static void owner_cancel_locked(uint32_t id)
{
    if (!id || id > owner_n || !owners[id - 1].active)
        return;
    owners[id - 1].active = 0;
    owners[id - 1].next_free = owner_free;
    owner_free = id;
}

static void affected_include(uint64_t lo, uint64_t hi,
                             uint64_t *affected_lo, uint64_t *affected_hi)
{
    if (lo >= hi)
        return;
    if (*affected_lo > lo)
        *affected_lo = lo;
    if (*affected_hi < hi)
        *affected_hi = hi;
}

static void owner_retire_locked(uint32_t id, uint64_t *affected_lo,
                                uint64_t *affected_hi)
{
    if (!id || id > owner_n)
        return;
    MemOwner *owner = &owners[id - 1];
    if (!owner->active)
        return;
    MemRegion *r = &regions[owner->region];
    for (uint64_t p = owner->guard_lo; p < owner->guard_hi;
         p += OCERZ_GUEST_PAGE) {
        size_t i = slot_index(r, p);
        uint32_t state = slot_load(r, i);
        if (slot_owner(state) == id && (state & MEM_SLOT_GUARD))
            slot_store(r, i, 0);
    }
    affected_include(owner->guard_lo, owner->guard_hi,
                     affected_lo, affected_hi);
    owner->active = 0;
    owner->next_free = owner_free;
    owner_free = id;
}

static void release_slot_locked(MemRegion *r, uint64_t gaddr,
                                uint64_t *affected_lo, uint64_t *affected_hi)
{
    size_t i = slot_index(r, gaddr);
    uint32_t state = slot_load(r, i);
    uint32_t id = slot_owner(state);
    if (!id || (state & MEM_SLOT_GUARD))
        return;
    slot_store(r, i, 0);
    size_t page_i = pg_index(r, gaddr);
    uint8_t shared = shared_load(r, page_i);
    if (shared & shared_slot_bit(gaddr))
        shared_store(r, page_i,
                     (uint8_t)(shared & ~shared_slot_bit(gaddr)));
    affected_include(gaddr, gaddr + OCERZ_GUEST_PAGE,
                     affected_lo, affected_hi);
    if (id <= owner_n) {
        MemOwner *owner = &owners[id - 1];
        if (owner->active && owner->live_slots && --owner->live_slots == 0)
            owner_retire_locked(id, affected_lo, affected_hi);
    }
}

static void release_owner_run_locked(uint32_t id, uint64_t n, uint64_t *affected_lo,
                                     uint64_t *affected_hi)
{
    if (!id || id > owner_n)
        return;
    MemOwner *owner = &owners[id - 1];
    if (!owner->active || !owner->live_slots)
        return;
    owner->live_slots = n >= owner->live_slots ? 0 : owner->live_slots - (uint32_t)n;
    if (owner->live_slots == 0)
        owner_retire_locked(id, affected_lo, affected_hi);
}

static void release_range_locked(MemRegion *r, uint64_t lo, uint64_t hi,
                                 uint64_t *affected_lo, uint64_t *affected_hi)
{
    if (!r->slots) {
        for (uint64_t p = lo; p < hi; p += OCERZ_GUEST_PAGE)
            release_slot_locked(r, p, affected_lo, affected_hi);
        return;
    }
    size_t i0 = slot_index(r, lo);
    uint32_t *slots = r->slots + i0;
    uint64_t n = (hi - lo) / OCERZ_GUEST_PAGE;
    uint32_t run_id = 0;
    uint64_t run_n = 0, first = UINT64_MAX, last = 0;
    for (uint64_t k = 0; k < n; k++) {
        uint32_t state = slots[k];
        uint32_t id = slot_owner(state);
        if (!id || (state & MEM_SLOT_GUARD))
            continue;
        uint64_t p = lo + k * OCERZ_GUEST_PAGE;
        if (r->shared) {
            size_t page_i = pg_index(r, p);
            uint8_t shared = r->shared[page_i];
            if (shared & shared_slot_bit(p))
                shared_store(r, page_i, (uint8_t)(shared & ~shared_slot_bit(p)));
        }
        slots[k] = 0;
        word_bit_put(r->used, i0 + (size_t)k, 0);
        if (first == UINT64_MAX)
            first = p;
        last = p + OCERZ_GUEST_PAGE;
        if (id != run_id) {
            release_owner_run_locked(run_id, run_n, affected_lo, affected_hi);
            run_id = id;
            run_n = 0;
        }
        run_n++;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    slot_edges_uniform(r, i0, i0 + (size_t)n);
    if (first < last)
        affected_include(first, last, affected_lo, affected_hi);
    release_owner_run_locked(run_id, run_n, affected_lo, affected_hi);
}

static int slots_are_free(const MemRegion *r, uint64_t lo, uint64_t hi)
{
    if (!r->slots || hi <= lo)
        return 1;
    const uint32_t *s = r->slots + slot_index(r, lo);
    size_t n = (size_t)((guest_round_up(hi) - guest_round_down(lo)) / OCERZ_GUEST_PAGE);
    uint32_t any = 0;
    for (size_t k = 0; k < n; k++)
        any |= s[k];
    return any == 0;
}

static int host_pages_plain_locked(const MemRegion *r, uint64_t lo, uint64_t hi)
{
    size_t i0 = pg_index(r, lo), i1 = pg_index(r, hi);
    uint8_t any = 0;
    if (r->shared)
        for (size_t i = i0; i < i1; i++)
            any |= r->shared[i];
    if (r->armed)
        for (size_t i = i0; i < i1; i++)
            any |= r->armed[i];
    return any == 0;
}

static void bits_set_range(const MemRegion *r, size_t i0, size_t i1)
{
    if (!r->bm)
        return;
    size_t i = i0;
    for (; i < i1 && (i & 7); i++)
        bit_set(r, i);
    for (; i + 8 <= i1; i += 8)
        __atomic_store_n(&r->bm[i >> 3], (uint8_t)0xff, __ATOMIC_RELEASE);
    for (; i < i1; i++)
        bit_set(r, i);
}

static void bits_clr_range(const MemRegion *r, size_t i0, size_t i1)
{
    if (!r->bm)
        return;
    size_t i = i0;
    for (; i < i1 && (i & 7); i++)
        bit_clr(r, i);
    for (; i + 8 <= i1; i += 8)
        __atomic_store_n(&r->bm[i >> 3], (uint8_t)0, __ATOMIC_RELEASE);
    for (; i < i1; i++)
        bit_clr(r, i);
}

static int install_fresh_locked(MemRegion *r, uint64_t lo, uint64_t hi, uint64_t guard_hi,
                                int prot, uint32_t *owner_out)
{
    uint64_t dhi = round_up(hi), hlo = round_down(lo);
    if ((lo != hlo && (r->glo > hlo || !slots_are_free(r, hlo, lo))) || guard_hi != round_down(guard_hi) ||
        dhi > guard_hi || !host_pages_plain_locked(r, hlo, guard_hi))
        return -1;
    for (uint64_t p = dhi; p < guard_hi; p += OCERZ_HOST_PAGE)
        if (bit_test(r, pg_index(r, p)))
            return -1;
    uint64_t nslots = (hi - lo) / OCERZ_GUEST_PAGE;
    uint32_t owner = owner_create_locked(r, (uint32_t)nslots, hi, guard_hi);
    if (!owner)
        return -1;
    void *hp = ocerz_g2h(hlo);
    if (mmap(hp, (size_t)(dhi - hlo), host_prot(prot), MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1,
             0) != hp) {
        owner_cancel_locked(owner);
        return -1;
    }
    bits_set_range(r, pg_index(r, hlo), pg_index(r, dhi));
    if (r->slots) {
        size_t i0 = slot_index(r, lo);
        uint32_t *s = r->slots + i0;
        uint32_t v = slot_data_state(owner, prot);
        for (uint64_t k = 0; k < nslots; k++)
            s[k] = v;
        uint64_t ng = (guard_hi - hi) / OCERZ_GUEST_PAGE;
        for (uint64_t k = 0; k < ng; k++)
            s[nslots + k] = owner | MEM_SLOT_GUARD;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        word_bits_fill(r->used, i0, i0 + (size_t)(nslots + ng), 1);
        slot_edges_uniform(r, i0, i0 + (size_t)nslots);
        slot_edges_uniform(r, i0 + (size_t)nslots, i0 + (size_t)(nslots + ng));
    }
    if (owner_out)
        *owner_out = owner;
    return 0;
}

static uint32_t claim_slots_locked(MemRegion *r, uint64_t lo, uint64_t hi,
                                   uint64_t guard_hi, int prot,
                                   uint64_t *affected_lo, uint64_t *affected_hi)
{
    if (!slots_are_free(r, lo, guard_hi))
        return 0;
    uint64_t nslots64 = (hi - lo) / OCERZ_GUEST_PAGE;
    if (nslots64 == 0 || nslots64 > UINT32_MAX)
        return 0;
    uint32_t id = owner_create_locked(r, (uint32_t)nslots64, hi, guard_hi);
    if (!id)
        return 0;

    for (uint64_t p = lo; p < hi; p += OCERZ_GUEST_PAGE)
        slot_store(r, slot_index(r, p), slot_data_state(id, prot));
    for (uint64_t p = hi; p < guard_hi; p += OCERZ_GUEST_PAGE)
        slot_store(r, slot_index(r, p), id | MEM_SLOT_GUARD);
    affected_include(lo, guard_hi, affected_lo, affected_hi);
    return id;
}

static int host_make_writable(void *hp)
{
    if (mprotect(hp, (size_t)OCERZ_HOST_PAGE, PROT_READ | PROT_WRITE) == 0)
        return 0;
    return mmap(hp, (size_t)OCERZ_HOST_PAGE, PROT_READ | PROT_WRITE,
                MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == hp ? 0 : -1;
}

extern uint64_t ocerz_current_guest_rip(void);
extern uint64_t ocerz_current_guest_rsp(void);

extern const char *ocerz_dyld_name_for_addr(uint64_t addr, uint64_t *base_out);

static void memlog(const char *op, uint64_t gaddr, uint64_t len, int prot)
{
    static int init;
    static uint64_t probe, lowlog;
    if (!init) {
        init = 1;
        const char *e = getenv("OCERZ_MEMLOG");
        probe = e ? strtoull(e, NULL, 0) : 0;
        const char *l = getenv("OCERZ_LOWLOG");
        lowlog = l ? strtoull(l, NULL, 0) : 0;
    }
    if (!probe && !lowlog)
        return;
    uint64_t lo = round_down(gaddr);
    uint64_t hi = round_up(gaddr + len);
    uint64_t ppg = round_down(probe);
    int hit_probe = probe && ppg >= lo && ppg < hi;
    int hit_low   = lowlog && lo < lowlog && hi > 0x100000ull;
    if (!hit_probe && !hit_low)
        return;
    uint64_t rip = ocerz_current_guest_rip(), ibase = 0;
    const char *iname = rip ? ocerz_dyld_name_for_addr(rip, &ibase) : NULL;

    int sane = iname && (rip - ibase) < 0x8000000ull;
    uint64_t cmp = hit_probe ? probe : gaddr;
    fprintf(stderr, "ocerz: MEMLOG[%d/%04lx] %-7s gaddr=%#llx len=%#llx prot=%d rip=%#llx (%s+%#llx) -> probe(%#llx)committed=%d\n",
            (int)getpid(), (unsigned long)((uintptr_t)pthread_self() >> 8) & 0xffff,
            op, (unsigned long long)gaddr, (unsigned long long)len, prot,
            (unsigned long long)rip,
            sane ? iname : "<shared-cache>", (unsigned long long)(sane ? rip - ibase : 0),
            (unsigned long long)cmp, ocerz_addr_committed(cmp));

    if (op[0] == 'u' && !sane) {
        uint64_t sp = ocerz_current_guest_rsp();
        int shown = 0;
        for (int i = 0; sp && i < 160 && shown < 6; i++) {
            uint64_t a = sp + (uint64_t)i * 8;
            if (!ocerz_addr_readable(a)) break;
            uint64_t v = *(uint64_t *)ocerz_g2h(a);
            if (v < 0x300000000ull) continue;
            uint64_t b = 0; const char *n = ocerz_dyld_name_for_addr(v, &b);
            if (n && (v - b) < 0x8000000ull) {
                const char *bn = strrchr(n, '/');
                fprintf(stderr, "ocerz:   stk[+%#x]=%#llx (%s+%#llx)\n",
                        (unsigned)(i * 8), (unsigned long long)v,
                        bn ? bn + 1 : n, (unsigned long long)(v - b));
                shown++;
            }
        }
    }
}

static int ocerz_no_batch_vm(void)
{
    static int v = -1;
    if (v < 0)
        v = getenv("OCERZ_NO_BATCH_VM") ? 1 : 0;
    return v;
}

static int commit_range(const MemRegion *r, uint64_t lo, uint64_t hi, int hprot,
                        uint64_t zlo, uint64_t zhi)
{
    int needs_overlap_zero = 0;
    if (zlo < zhi)
        for (uint64_t p = lo; p < hi; p += OCERZ_HOST_PAGE)
            if (bit_test(r, pg_index(r, p))) {
                needs_overlap_zero = 1;
                break;
            }
    if (!ocerz_no_batch_vm() && !needs_overlap_zero && hi > lo &&
        mprotect(ocerz_g2h(lo), (size_t)(hi - lo), hprot) == 0) {
        for (uint64_t p = lo; p < hi; p += OCERZ_HOST_PAGE) {
            bit_set(r, pg_index(r, p));
            if (r->armed && r->armed[pg_index(r, p)])
                mprotect(ocerz_g2h(p), (size_t)OCERZ_HOST_PAGE, hprot & ~PROT_WRITE);
        }
        return OCERZ_OK;
    }
    uint64_t blo = round_up(zlo > lo ? zlo : lo);
    uint64_t bhi = round_down(zhi < hi ? zhi : hi);
    if (ocerz_no_batch_vm())
        bhi = blo;
    for (uint64_t p = blo; p < bhi; p += OCERZ_HOST_PAGE)
        if (shared_load(r, pg_index(r, p)) & MEM_SHARED_PHYSICAL) {
            bhi = blo;
            break;
        }
    if (blo < bhi) {
        void *bp = ocerz_g2h(blo);
        if (mmap(bp, (size_t)(bhi - blo), hprot,
                 MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) != bp)
            return OCERZ_ENOMEM;
        for (uint64_t p = blo; p < bhi; p += OCERZ_HOST_PAGE) {
            bit_set(r, pg_index(r, p));
            if (r->armed && r->armed[pg_index(r, p)]) {
                r->armed[pg_index(r, p)] = 0;
                __atomic_sub_fetch(&g_armed_live, 1, __ATOMIC_RELAXED);
            }
        }
    }

    for (uint64_t p = lo; p < hi; p += OCERZ_HOST_PAGE) {
        if (p >= blo && p < bhi)
            continue;
        size_t i = pg_index(r, p);
        void *hp = ocerz_g2h(p);
        int committed = bit_test(r, i) ? 1 : 0;
        int physical = (shared_load(r, i) & MEM_SHARED_PHYSICAL) != 0;
        uint64_t mlo = p > zlo ? p : zlo;
        uint64_t mhi = p + OCERZ_HOST_PAGE < zhi ? p + OCERZ_HOST_PAGE : zhi;
        int padded = (shared_load(r, i) & MEM_SHARED_PADDED) != 0;
        if (committed && mlo < mhi && !padded) {
            if (physical
                    ? mprotect(hp, (size_t)OCERZ_HOST_PAGE,
                               PROT_READ | PROT_WRITE) != 0
                    : host_make_writable(hp) != 0)
                return OCERZ_ENOMEM;
            memset(ocerz_g2h(mlo), 0, (size_t)(mhi - mlo));
        }
        if (mprotect(hp, (size_t)OCERZ_HOST_PAGE, hprot) != 0) {
            if (physical ||
                mmap(hp, (size_t)OCERZ_HOST_PAGE, hprot,
                     MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) != hp)
                return OCERZ_ENOMEM;
            if (r->armed && r->armed[i]) {
                r->armed[i] = 0;
                __atomic_sub_fetch(&g_armed_live, 1, __ATOMIC_RELAXED);
            }
        } else if (r->armed && r->armed[i]) {
            mprotect(hp, (size_t)OCERZ_HOST_PAGE, hprot & ~PROT_WRITE);
        }
        if (!committed)
            bit_set(r, i);
    }
    return OCERZ_OK;
}

static int host_page_guest_prot(const MemRegion *r, uint64_t page,
                                int *has_data)
{
    int prot = 0;
    *has_data = 0;
    for (uint64_t p = page; p < page + OCERZ_HOST_PAGE;
         p += OCERZ_GUEST_PAGE) {
        uint32_t state = slot_load(r, slot_index(r, p));
        if (!slot_is_data(state))
            continue;
        *has_data = 1;
        prot |= (int)((state & MEM_SLOT_PROT_MASK) >> MEM_SLOT_PROT_SHIFT);
    }
    return prot;
}

static int sync_host_page_locked(const MemRegion *r, uint64_t page)
{
    size_t i = pg_index(r, page);
    int has_data;
    int prot = page_host_prot(r, i, host_page_guest_prot(r, page, &has_data));
    if (!has_data && r->armed && r->armed[i]) {
        r->armed[i] = 0;
        __atomic_sub_fetch(&g_armed_live, 1, __ATOMIC_RELAXED);
    }
    void *hp = ocerz_g2h(page);
    uint8_t shared = shared_load(r, i);
    if ((shared & MEM_SHARED_PHYSICAL) &&
        !(shared & MEM_SHARED_SLOT_MASK)) {
        if (mmap(hp, (size_t)OCERZ_HOST_PAGE, prot,
                 MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) != hp)
            return OCERZ_ENOMEM;
        shared_store(r, i, 0);
        if (has_data)
            bit_set(r, i);
        else
            bit_clr(r, i);
        return OCERZ_OK;
    }
    if (!has_data) {
        if (!bit_test(r, i))
            return OCERZ_OK;
        if (mmap(hp, (size_t)OCERZ_HOST_PAGE, PROT_NONE,
                 MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) != hp)
            return OCERZ_ENOMEM;
        bit_clr(r, i);
        return OCERZ_OK;
    }
    if (mprotect(hp, (size_t)OCERZ_HOST_PAGE, prot) != 0) {
        if (shared & MEM_SHARED_PHYSICAL)
            return OCERZ_ENOMEM;
        if (mmap(hp, (size_t)OCERZ_HOST_PAGE, prot,
                 MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) != hp)
            return OCERZ_ENOMEM;
    }
    bit_set(r, i);
    return OCERZ_OK;
}

static int sync_host_gap_locked(const MemRegion *r, uint64_t lo, uint64_t hi)
{
    if (hi - lo > OCERZ_HOST_PAGE &&
        mmap(ocerz_g2h(lo), (size_t)(hi - lo), PROT_NONE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) ==
            ocerz_g2h(lo)) {
        for (uint64_t q = lo; q < hi; q += OCERZ_HOST_PAGE) {
            size_t i = pg_index(r, q);
            if (r->armed && r->armed[i]) {
                r->armed[i] = 0;
                __atomic_sub_fetch(&g_armed_live, 1, __ATOMIC_RELAXED);
            }
            bit_clr(r, i);
        }
        return OCERZ_OK;
    }
    int rc = OCERZ_OK;
    for (uint64_t q = lo; q < hi; q += OCERZ_HOST_PAGE)
        if (sync_host_page_locked(r, q) != OCERZ_OK)
            rc = OCERZ_ENOMEM;
    return rc;
}

static int sync_host_range_locked(const MemRegion *r, uint64_t lo, uint64_t hi)
{
    if (lo >= hi)
        return OCERZ_OK;
    lo = round_down(lo);
    hi = round_up(hi);
    if (hi - lo > 2 * OCERZ_HOST_PAGE && slots_are_free(r, lo, hi) &&
        host_pages_plain_locked(r, lo, hi) &&
        mmap(ocerz_g2h(lo), (size_t)(hi - lo), PROT_NONE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1,
             0) == ocerz_g2h(lo)) {
        bits_clr_range(r, pg_index(r, lo), pg_index(r, hi));
        return OCERZ_OK;
    }
    int rc = OCERZ_OK;
    for (uint64_t p = lo; p < hi; p += OCERZ_HOST_PAGE) {
        uint8_t shared = shared_load(r, pg_index(r, p));
        if ((shared & MEM_SHARED_PHYSICAL) &&
            !(shared & MEM_SHARED_SLOT_MASK) &&
            sync_host_page_locked(r, p) != OCERZ_OK)
            rc = OCERZ_ENOMEM;
    }
    uint64_t run_lo = 0;
    int run_prot = 0;
    int have_run = 0;
    uint64_t gap_lo = 0;
    int have_gap = 0;
    for (uint64_t p = lo; p <= hi; p += OCERZ_HOST_PAGE) {
        int has_data = 0;
        int prot = 0;
        if (p < hi)
            prot = page_host_prot(r, pg_index(r, p), host_page_guest_prot(r, p, &has_data));
        int in_gap = p < hi && !has_data && bit_test(r, pg_index(r, p));
        if (have_gap && !in_gap) {
            if (sync_host_gap_locked(r, gap_lo, p) != OCERZ_OK)
                rc = OCERZ_ENOMEM;
            have_gap = 0;
        }
        if (have_run && (p == hi || !has_data || prot != run_prot)) {
            if (mprotect(ocerz_g2h(run_lo), (size_t)(p - run_lo),
                         run_prot) == 0) {
                for (uint64_t q = run_lo; q < p; q += OCERZ_HOST_PAGE)
                    bit_set(r, pg_index(r, q));
            } else {
                for (uint64_t q = run_lo; q < p; q += OCERZ_HOST_PAGE)
                    if (sync_host_page_locked(r, q) != OCERZ_OK)
                        rc = OCERZ_ENOMEM;
            }
            have_run = 0;
        }
        if (p == hi)
            break;
        if (has_data) {
            if (!have_run) {
                run_lo = p;
                run_prot = prot;
                have_run = 1;
            }
            continue;
        }
        if (in_gap && !have_gap) {
            gap_lo = p;
            have_gap = 1;
        }
    }
    return rc;
}

static int shared_replacement_allowed_locked(const MemRegion *r,
                                             uint64_t lo, uint64_t hi)
{
    for (uint64_t page = round_down(lo); page < round_up(hi);
         page += OCERZ_HOST_PAGE) {
        uint8_t shared = shared_load(r, pg_index(r, page));
        if (!(shared & MEM_SHARED_PHYSICAL))
            continue;
        if (lo <= page && hi >= page + OCERZ_HOST_PAGE)
            continue;
        uint64_t first = lo > page ? lo : page;
        uint64_t end = hi < page + OCERZ_HOST_PAGE
                     ? hi : page + OCERZ_HOST_PAGE;
        uint8_t replaced = 0;
        for (uint64_t p = first; p < end; p += OCERZ_GUEST_PAGE)
            replaced |= shared_slot_bit(p);
        if (shared & MEM_SHARED_PADDED) {
            if (shared & replaced)
                return 0;
            continue;
        }
        if ((shared & MEM_SHARED_SLOT_MASK & (uint8_t)~replaced) != 0)
            return 0;
    }
    return 1;
}

static int preserves_padded_page_locked(const MemRegion *r, uint64_t page,
                                        uint64_t lo, uint64_t hi)
{
    uint8_t shared = shared_load(r, pg_index(r, page));
    return (shared & (MEM_SHARED_PHYSICAL | MEM_SHARED_PADDED)) ==
               (MEM_SHARED_PHYSICAL | MEM_SHARED_PADDED) &&
           (lo > page || hi < page + OCERZ_HOST_PAGE);
}

static void update_padded_slots_locked(const MemRegion *r, uint64_t lo,
                                       uint64_t hi, int add)
{
    for (uint64_t page = round_down(lo); page < round_up(hi);
         page += OCERZ_HOST_PAGE) {
        if (!preserves_padded_page_locked(r, page, lo, hi))
            continue;
        size_t i = pg_index(r, page);
        uint8_t shared = shared_load(r, i);
        uint64_t first = lo > page ? lo : page;
        uint64_t end = hi < page + OCERZ_HOST_PAGE
                     ? hi : page + OCERZ_HOST_PAGE;
        uint8_t mask = 0;
        for (uint64_t p = first; p < end; p += OCERZ_GUEST_PAGE)
            mask |= shared_slot_bit(p);
        shared_store(r, i, add ? (uint8_t)(shared | mask)
                               : (uint8_t)(shared & ~mask));
    }
}

static int detach_replaced_shared_pages_locked(const MemRegion *r,
                                               uint64_t lo, uint64_t hi)
{
    for (uint64_t page = round_down(lo); page < round_up(hi);
         page += OCERZ_HOST_PAGE) {
        size_t i = pg_index(r, page);
        if (!(shared_load(r, i) & MEM_SHARED_PHYSICAL))
            continue;
        if (preserves_padded_page_locked(r, page, lo, hi))
            continue;
        void *hp = ocerz_g2h(page);
        if (mmap(hp, (size_t)OCERZ_HOST_PAGE,
                 PROT_READ | PROT_WRITE,
                 MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) != hp)
            return OCERZ_ENOMEM;
        shared_store(r, i, 0);
        bit_set(r, i);
    }
    return OCERZ_OK;
}

/* A replacement of exactly one owner's data, in host pages that hold nothing else, is a fresh mapping that takes
   over the old owner's slots in one pass. Wine maps its 8 GB reserve a second time over the one it was loaded
   with; the general path makes some ten passes over every page of it, 14 ms in each Wine process. */
static int replace_whole_owner_locked(MemRegion *r, uint64_t lo, uint64_t hi, int prot,
                                      uint64_t zero_lo, uint64_t zero_hi, uint32_t *owner_out)
{
    uint64_t hlo = round_down(lo), dhi = round_up(hi), n = (hi - lo) / OCERZ_GUEST_PAGE;
    if (!r->slots || n < 64 || zero_lo > lo || zero_hi < hi || hlo < r->glo || dhi > r->ghi ||
        ocerz_no_batch_vm())
        return -1;
    size_t i0 = slot_index(r, lo);
    uint32_t *s = r->slots + i0, old = slot_owner(s[0]), diff = 0;
    if (!slot_is_data(s[0]) || old > owner_n || !owners[old - 1].active || owners[old - 1].live_slots != n)
        return -1;
    for (uint64_t k = 0; k < n; k++)
        diff |= (s[k] & (MEM_SLOT_OWNER_MASK | MEM_SLOT_GUARD)) ^ old;
    if (diff || !slots_are_free(r, hlo, lo) || !slots_are_free(r, hi, dhi) || !host_pages_plain_locked(r, hlo, dhi))
        return -1;
    uint32_t owner = owner_create_locked(r, (uint32_t)n, hi, hi);
    if (!owner)
        return -1;
    void *hp = ocerz_g2h(hlo);
    if (mmap(hp, (size_t)(dhi - hlo), host_prot(prot), MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) != hp) {
        owner_cancel_locked(owner);
        return -1;
    }
    bits_set_range(r, pg_index(r, hlo), pg_index(r, dhi));
    uint32_t v = slot_data_state(owner, prot);
    for (uint64_t k = 0; k < n; k++)
        s[k] = v;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    slot_edges_uniform(r, i0, i0 + (size_t)n);
    owners[old - 1].live_slots = 0;
    uint64_t alo = UINT64_MAX, ahi = 0;
    owner_retire_locked(old, &alo, &ahi);
    (void)sync_host_range_locked(r, alo, ahi);
    if (owner_out)
        *owner_out = owner;
    return 0;
}

static int install_mapping_locked(MemRegion *r, uint64_t lo, uint64_t hi,
                                  uint64_t guard_hi, int prot, int replace,
                                  uint64_t zero_lo, uint64_t zero_hi,
                                  uint32_t *owner_out)
{
    if (!r || lo < r->glo || lo >= hi || guard_hi < hi ||
        guard_hi > r->ghi)
        return map_refuse(3, lo, hi, OCERZ_ENOMEM);
    uint64_t nslots64 = (hi - lo) / OCERZ_GUEST_PAGE;
    if (nslots64 == 0 || nslots64 > UINT32_MAX)
        return map_refuse(4, lo, hi, OCERZ_ENOMEM);
    if ((!replace && !slots_are_free(r, lo, guard_hi)) ||
        (replace && guard_hi > hi && !slots_are_free(r, hi, guard_hi)))
        return map_refuse(5, lo, hi, OCERZ_ENOMEM);
    if (replace && guard_hi == hi && replace_whole_owner_locked(r, lo, hi, prot, zero_lo, zero_hi, owner_out) == 0)
        return OCERZ_OK;
    if (!shared_replacement_allowed_locked(r, lo, hi))
        return map_refuse(6, lo, hi, OCERZ_EUNSUP);
    if ((!replace || slots_are_free(r, lo, guard_hi)) &&
        install_fresh_locked(r, lo, hi, guard_hi, prot, owner_out) == 0)
        return OCERZ_OK;

    uint32_t *old_states = NULL;
    if (replace) {
        old_states = (uint32_t *)malloc((size_t)nslots64 * sizeof(*old_states));
        if (!old_states)
            return map_refuse(7, lo, hi, OCERZ_ENOMEM);
        for (uint64_t slot = 0; slot < nslots64; slot++)
            old_states[slot] = slot_load(
                r, slot_index(r, lo + slot * OCERZ_GUEST_PAGE));
    }

    uint32_t owner = owner_create_locked(r, (uint32_t)nslots64, hi, guard_hi);
    if (!owner) {
        free(old_states);
        return map_refuse(8, lo, hi, OCERZ_ENOMEM);
    }

    int rc = detach_replaced_shared_pages_locked(r, lo, hi);
    if (rc != OCERZ_OK) {
        owner_cancel_locked(owner);
        free(old_states);
        return map_refuse(9, lo, hi, rc);
    }

    int prepare_prot = host_prot(prot);
    for (uint64_t page = round_down(lo); page < round_up(hi);
         page += OCERZ_HOST_PAGE) {
        int has_data;
        prepare_prot |= host_prot(host_page_guest_prot(r, page, &has_data));
    }
    rc = commit_range(r, round_down(lo), round_up(hi), prepare_prot,
                      zero_lo, zero_hi);
    if (rc != OCERZ_OK) {
        owner_cancel_locked(owner);
        (void)sync_host_range_locked(r, lo, hi);
        free(old_states);
        return map_refuse(10, lo, hi, rc);
    }

    uint64_t affected_lo = UINT64_MAX;
    uint64_t affected_hi = 0;
    affected_include(lo, guard_hi, &affected_lo, &affected_hi);
    for (uint64_t slot = 0; replace && slot < nslots64; slot++) {
        if (slot_is_data(old_states[slot])) {
            uint32_t old_owner = slot_owner(old_states[slot]);
            if (old_owner <= owner_n && owners[old_owner - 1].active &&
                owners[old_owner - 1].live_slots)
                owners[old_owner - 1].live_slots--;
        }
    }
    if (r->slots) {
        /* every slot the same state: one fill, as install_fresh_locked makes it, not a store and two edge
           syncs per page */
        size_t i0 = slot_index(r, lo);
        uint32_t *sl = r->slots + i0, v = slot_data_state(owner, prot);
        uint64_t ng = (guard_hi - hi) / OCERZ_GUEST_PAGE;
        for (uint64_t k = 0; k < nslots64; k++)
            sl[k] = v;
        for (uint64_t k = 0; k < ng; k++)
            sl[nslots64 + k] = owner | MEM_SLOT_GUARD;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        word_bits_fill(r->used, i0, i0 + (size_t)(nslots64 + ng), 1);
        slot_edges_uniform(r, i0, i0 + (size_t)nslots64);
        slot_edges_uniform(r, i0 + (size_t)nslots64, i0 + (size_t)(nslots64 + ng));
    }

    update_padded_slots_locked(r, lo, hi, 1);

    rc = sync_host_range_locked(r, affected_lo, affected_hi);
    if (rc != OCERZ_OK) {
        update_padded_slots_locked(r, lo, hi, 0);
        for (uint64_t p = hi; p < guard_hi; p += OCERZ_GUEST_PAGE) {
            size_t i = slot_index(r, p);
            if (slot_owner(slot_load(r, i)) == owner)
                slot_store(r, i, 0);
        }
        for (uint64_t slot = 0; slot < nslots64; slot++) {
            uint64_t p = lo + slot * OCERZ_GUEST_PAGE;
            if (replace) {
                slot_store(r, slot_index(r, p), old_states[slot]);
                if (slot_is_data(old_states[slot])) {
                    uint32_t old_owner = slot_owner(old_states[slot]);
                    if (old_owner <= owner_n && owners[old_owner - 1].active)
                        owners[old_owner - 1].live_slots++;
                }
            } else {
                slot_store(r, slot_index(r, p), 0);
            }
        }
        owner_cancel_locked(owner);
        (void)sync_host_range_locked(r, affected_lo, affected_hi);
        free(old_states);
        return map_refuse(11, lo, hi, rc);
    }

    if (replace) {
        for (uint64_t slot = 0; slot < nslots64; slot++) {
            uint32_t old_owner = slot_owner(old_states[slot]);
            if (slot_is_data(old_states[slot]) && old_owner <= owner_n &&
                owners[old_owner - 1].active &&
                owners[old_owner - 1].live_slots == 0)
                owner_retire_locked(old_owner, &affected_lo, &affected_hi);
        }
        (void)sync_host_range_locked(r, affected_lo, affected_hi);
    }
    free(old_states);
    if (owner_out)
        *owner_out = owner;
    return OCERZ_OK;
}

int ocerz_commit_fault_page(uint64_t gaddr)
{
    uint64_t p = gaddr & ~((uint64_t)OCERZ_HOST_PAGE - 1);
    MemRegion *r = region_for_range(p, p + OCERZ_HOST_PAGE);
    if (!r)
        return 0;
    uint32_t state = slot_load(r, slot_index(r, gaddr));
    if (!slot_is_data(state))
        return 0;
    size_t i = pg_index(r, p);
    if (bit_test(r, i))
        return 1;
    void *hp = ocerz_g2h(p);
    bit_set(r, i);
    if (mprotect(hp, (size_t)OCERZ_HOST_PAGE, PROT_READ | PROT_WRITE) != 0 &&
        mmap(hp, (size_t)OCERZ_HOST_PAGE, PROT_READ | PROT_WRITE,
             MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) != hp) {
        bit_clr(r, i);
        return 0;
    }
    if (slot_load(r, slot_index(r, gaddr)) != state) {
        int has_data;
        int prot = host_prot(host_page_guest_prot(r, p, &has_data));
        if (!has_data) {
            (void)mmap(hp, (size_t)OCERZ_HOST_PAGE, PROT_NONE,
                       MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
            bit_clr(r, i);
        } else {
            (void)mprotect(hp, (size_t)OCERZ_HOST_PAGE, prot);
            bit_set(r, i);
        }
        return 0;
    }
    return 1;
}

int ocerz_mem_init(uint64_t lo, uint64_t hi)
{
    size_t len = (size_t)(hi - lo);
    void *p = mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) {
        OCERZ_FATAL("could not reserve a %#zx-byte guest arena\n", len);
        return OCERZ_ENOMEM;
    }
    uint64_t host_base = (uint64_t)(uintptr_t)p;
    ocerz_guest_base = host_base - lo;
    ocerz_arena_lo = lo;
    ocerz_arena_hi = hi;
    alloc_floor = lo + (len / 4);
    bump_next = alloc_floor;
    if (!region_add(lo, hi))
        return OCERZ_ENOMEM;
    OCERZ_LOG("guest arena [%#llx, %#llx) -> host %#llx, guest_base %#llx\n",
              (unsigned long long)lo, (unsigned long long)hi,
              (unsigned long long)host_base,
              (unsigned long long)ocerz_guest_base);
    ocerz_init_gate_arm();
    return OCERZ_OK;
}

int ocerz_wine_process;

static int identity_arena(void *p, uint64_t size);

/* Identity memory reserved at base exactly, for a static image that cannot move (-fex). */
int ocerz_mem_init_identity_at(uint64_t base, uint64_t size)
{
    base &= ~(uint64_t)(OCERZ_HOST_PAGE - 1);
    void *p = base ? mmap((void *)base, (size_t)size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0) : MAP_FAILED;
    if (p != MAP_FAILED && (uint64_t)(uintptr_t)p != base) {
        munmap(p, (size_t)size);
        p = MAP_FAILED;
    }
    if (p == MAP_FAILED) {
        OCERZ_FATAL("could not reserve identity memory at %#llx, where the image wants to be\n",
                    (unsigned long long)base);
        return OCERZ_ENOMEM;
    }
    return identity_arena(p, size);
}

int ocerz_mem_init_identity(uint64_t size)
{
    void *p = MAP_FAILED;
    if (ocerz_wine_process) {
        p = mmap((void *)OCERZ_WINE_ARENA_BASE, (size_t)size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p != MAP_FAILED && (uint64_t)(uintptr_t)p != OCERZ_WINE_ARENA_BASE) {
            munmap(p, (size_t)size);
            p = MAP_FAILED;
        }
    }
    if (p == MAP_FAILED)
        p = mmap((void *)OCERZ_LOW_LIMIT, (size_t)size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) {
        OCERZ_FATAL("could not reserve a %#llx-byte identity arena\n", (unsigned long long)size);
        return OCERZ_ENOMEM;
    }
    return identity_arena(p, size);
}

static int identity_arena(void *p, uint64_t size)
{
    uint64_t lo = (uint64_t)(uintptr_t)p;
    if (lo < OCERZ_LOW_LIMIT) {
        OCERZ_FATAL("identity arena landed at %#llx, below the low-shadow limit\n",
                    (unsigned long long)lo);
        return OCERZ_ENOMEM;
    }
    ocerz_guest_base = 0;
    ocerz_arena_lo = lo;
    ocerz_arena_hi = lo + size;

    uint64_t loader_reserve = size / 4;
    if (loader_reserve > (1ull << 30))
        loader_reserve = 1ull << 30;
    alloc_floor = lo + loader_reserve;
    const char *gs = getenv("OCERZ_GUEST_SLIDE");
    ocerz_guest_slide = gs ? strtoull(gs, NULL, 0) & ~(uint64_t)(OCERZ_HOST_PAGE - 1) : 0;
    if (ocerz_guest_slide > (256ull << 20) || ocerz_guest_slide >= loader_reserve / 2)
        ocerz_guest_slide = 0;
    bump_next = alloc_floor + ocerz_guest_slide;
    if (!region_add(lo, lo + size))
        return OCERZ_ENOMEM;
    OCERZ_LOG("identity guest arena [%#llx, %#llx), bump %#llx, guest_base 0\n",
              (unsigned long long)lo, (unsigned long long)ocerz_arena_hi, (unsigned long long)bump_next);
    ocerz_init_gate_arm();
    return OCERZ_OK;
}

/* The top of the arena that allocations without an address may use: all of it unless
   ocerz_mem_set_alloc_ceiling kept a window at the top for something placed there by address,
   the x86_64 cache's images in native mode (src/cacheguest.c). */
static uint64_t alloc_ceiling;

static uint64_t alloc_top(void)
{
    return alloc_ceiling && alloc_ceiling < ocerz_arena_hi ? alloc_ceiling : ocerz_arena_hi;
}

static uint64_t find_free_span_locked(uint64_t start, uint64_t end,
                                      uint64_t glen, uint64_t align)
{
    if (start < alloc_floor)
        start = alloc_floor;
    if (end > alloc_top())
        end = alloc_top();
    if (glen == 0 || glen > UINT64_MAX - OCERZ_HOST_PAGE)
        return 0;
    if (start >= end)
        return 0;

    const MemRegion *r = region_for_range(alloc_floor, ocerz_arena_hi);
    if (!r)
        return 0;

    if (start > UINT64_MAX - (align - 1))
        return 0;
    uint64_t candidate = align_up(start, align);
    size_t end_i = slot_index(r, end);
    while (candidate < end) {
        if (glen > end - candidate)
            break;
        uint64_t data_hi = candidate + glen;
        uint64_t guard_hi;
        if (!allocation_guard_end(data_hi, &guard_hi) || guard_hi > end)
            break;

        size_t guard_i = slot_index(r, guard_hi);
        size_t occupied = word_bit_next(r->used, slot_index(r, candidate), guard_i, 1);
        if (occupied == guard_i)
            return candidate;

        size_t free_i = word_bit_next(r->used, occupied, end_i, 0);
        if (free_i >= end_i)
            break;
        uint64_t next = r->glo + (uint64_t)free_i * OCERZ_GUEST_PAGE;
        if (next > UINT64_MAX - (align - 1))
            break;
        candidate = align_up(next, align);
    }
    return 0;
}

static uint64_t find_anywhere_locked(uint64_t glen, uint64_t align)
{
    uint64_t start = bump_next;
    if (start < alloc_floor || start >= alloc_top())
        start = alloc_floor;

    uint64_t gaddr = find_free_span_locked(start, alloc_top(), glen, align);
    if (!gaddr && start > alloc_floor)
        gaddr = find_free_span_locked(alloc_floor, start, glen, align);
    return gaddr;
}

static uint64_t reserve_host_fixed(uint64_t base, uint64_t size)
{
    mach_vm_address_t addr = base;
    kern_return_t kr = mach_vm_allocate(mach_task_self(), &addr, size, VM_FLAGS_FIXED);
    if (kr != KERN_SUCCESS) {
        static int rlog = -1;
        static _Atomic unsigned long long rn;
        if (rlog < 0) rlog = getenv("OCERZ_RESVLOG") ? 1 : 0;
        unsigned long long c = ++rn;
        if (rlog && ((c & 0x3ff) == 0 || c < 8))
            fprintf(stderr, "ocerz: RESV-FAIL n=%llu base=%#llx size=%#llx kr=%d\n",
                    c, (unsigned long long)base, (unsigned long long)size, (int)kr);
        return 0;
    }
    if (mprotect((void *)(uintptr_t)addr, (size_t)size, PROT_NONE) != 0) {
        mach_vm_deallocate(mach_task_self(), addr, size);
        return 0;
    }
    return (uint64_t)addr;
}

void ocerz_low_fill_host_holes(void)
{
    static int off = -1;
    if (off < 0)
        off = getenv("OCERZ_NO_LOW_HOLE_FILL") ? 1 : 0;
    if (off || !ocerz_low_base)
        return;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    uint64_t a = 0x100000000ull, filled = 0;
    while (a < OCERZ_LOW_LIMIT) {
        mach_vm_address_t addr = a;
        mach_vm_size_t size = 0;
        natural_t depth = 0;
        vm_region_submap_short_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
        kern_return_t kr = mach_vm_region_recurse(mach_task_self(), &addr, &size, &depth,
                                                  (vm_region_recurse_info_t)&info, &cnt);
        uint64_t next = kr == KERN_SUCCESS && addr < OCERZ_LOW_LIMIT ? (uint64_t)addr : OCERZ_LOW_LIMIT;
        if (next > a && reserve_host_fixed(a, next - a) == a)
            filled += next - a;
        if (kr != KERN_SUCCESS || addr + size <= a)
            break;
        a = addr + size;
    }
    pthread_mutex_unlock(&lock);
    if (filled)
        OCERZ_LOG("low shadow: reserved %#llx bytes of free host space below %#llx\n",
                  (unsigned long long)filled, (unsigned long long)OCERZ_LOW_LIMIT);
}

static void pin_add(uint64_t lo, uint64_t hi)
{
    static uint8_t map[OCERZ_LOW_LIMIT >> 17];
    for (uint64_t p = lo & ~(OCERZ_HOST_PAGE - 1); p < hi; p += OCERZ_HOST_PAGE)
        map[p >> 17] |= (uint8_t)(1u << ((p >> 14) & 7));
    __atomic_store_n(&ocerz_pin_map, map, __ATOMIC_RELEASE);
    if (g_pin_n && g_pin[g_pin_n - 1].hi == lo)
        g_pin[g_pin_n - 1].hi = hi;
    else if (g_pin_n < PIN_MAX)
        g_pin[g_pin_n].lo = lo, g_pin[g_pin_n].hi = hi, g_pin_n++;
    else
        g_pin[g_pin_n - 1].hi = hi;
}

static uint64_t pin_alias(uint64_t lo, uint64_t hi)
{
    mach_vm_address_t dst = ocerz_low_base + lo;
    vm_prot_t cur = 0, max = 0;
    kern_return_t kr = mach_vm_remap(mach_task_self(), &dst, hi - lo, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                     mach_task_self(), lo, FALSE, &cur, &max, VM_INHERIT_DEFAULT);
    if (getenv("OCERZ_PINLOG"))
        fprintf(stderr, "ocerz: PIN[%d] %#llx-%#llx kr=%d\n", (int)getpid(), (unsigned long long)lo,
                (unsigned long long)hi, kr);
    if (kr != KERN_SUCCESS || dst != ocerz_low_base + lo)
        return 0;
    pin_add(lo, hi);
    return hi - lo;
}

int ocerz_mem_range_in_use(uint64_t gaddr, uint64_t len)
{
    if (!len || gaddr > UINT64_MAX - len)
        return 1;
    if (g_pin_n && pinned_overlap(gaddr, gaddr + len))
        return 1;
    const MemRegion *r = region_for_range(guest_round_down(gaddr), guest_round_up(gaddr + len));
    if (!r)
        return 0;
    for (uint64_t p = guest_round_down(gaddr); p < gaddr + len; p += OCERZ_GUEST_PAGE)
        if (slot_owner(slot_load(r, slot_index(r, p))))
            return 1;
    return 0;
}

int ocerz_mem_unpinned_parts(uint64_t lo, uint64_t hi, uint64_t *out, int max)
{
    const uint64_t gran = 0x10000;
    int n = 0;
    uint64_t at = lo;
    while (at < hi && n < max) {
        uint64_t next = hi, resume = 0;
        for (int i = 0; i < g_pin_n; i++) {
            if (g_pin[i].hi <= at || g_pin[i].lo >= hi)
                continue;
            if (g_pin[i].lo <= at) {
                if (g_pin[i].hi > resume)
                    resume = g_pin[i].hi;
            } else if (g_pin[i].lo < next) {
                next = g_pin[i].lo;
            }
        }
        if (resume) {
            at = (resume + gran - 1) & ~(gran - 1);
            continue;
        }
        uint64_t end = next == hi ? hi : next & ~(gran - 1);
        if (end > at + gran) {
            out[2 * n] = at;
            out[2 * n + 1] = end - at;
            n++;
        }
        at = next == hi ? hi : next;
    }
    return n;
}

/* A fork gives the child its own copy-on-write copy of each pinned host range
   and of its alias in the shadow, and the two copies no longer share pages:
   Wine's process launcher builds argv in a forked child, through the alias, in
   a malloc block of the first heap region, and the host's execv read the
   other copy, all zeros.  The child aliases its own ranges again before any
   guest code runs (ocerz_fork_child). */
void ocerz_mem_pin_refresh(void)
{
    int failed = 0;
    for (int i = 0; i < g_pin_n; i++) {
        mach_vm_address_t dst = ocerz_low_base + g_pin[i].lo;
        vm_prot_t cur = 0, max = 0;
        if (mach_vm_remap(mach_task_self(), &dst, g_pin[i].hi - g_pin[i].lo, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                          mach_task_self(), g_pin[i].lo, FALSE, &cur, &max, VM_INHERIT_DEFAULT) != KERN_SUCCESS ||
            dst != ocerz_low_base + g_pin[i].lo)
            failed++;
    }
    if (failed)
        OCERZ_LOG("native Wine: %d of %d pinned ranges could not be aliased again after fork\n", failed, g_pin_n);
}

int ocerz_host_low_readable(uint64_t lo, uint64_t hi)
{
    mach_vm_address_t a = lo;
    while (a < hi) {
        mach_vm_address_t rlo = a;
        mach_vm_size_t size = 0;
        natural_t depth = 999;
        vm_region_submap_short_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
        if (mach_vm_region_recurse(mach_task_self(), &rlo, &size, &depth, (vm_region_recurse_info_t)&info, &cnt) !=
                KERN_SUCCESS || rlo >= hi || size == 0)
            return 0;
        if (info.protection & VM_PROT_READ)
            return 1;
        a = rlo + size;
    }
    return 0;
}

void ocerz_mem_pin_host_low(void)
{
    if (ocerz_mode != OCERZ_MODE_NATIVE || !ocerz_low_base || g_pin_n || getenv("OCERZ_NO_LOW_PIN"))
        return;
    map_lock_acquire();
    MemRegion *r = region_for_range(0, OCERZ_LOW_LIMIT);
    uint64_t pinned = 0, lost = 0;
    int failed = 0;
    mach_vm_address_t a = 0x100000000ull;
    while (a < OCERZ_LOW_LIMIT) {
        mach_vm_address_t rlo = a;
        mach_vm_size_t size = 0;
        natural_t depth = 999;
        vm_region_submap_short_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
        if (mach_vm_region_recurse(mach_task_self(), &rlo, &size, &depth, (vm_region_recurse_info_t)&info, &cnt) !=
                KERN_SUCCESS || rlo >= OCERZ_LOW_LIMIT || size == 0)
            break;
        uint64_t rhi = rlo + size > OCERZ_LOW_LIMIT ? OCERZ_LOW_LIMIT : rlo + size;
        a = rhi;
        if (!(info.protection & VM_PROT_READ))
            continue;
        for (uint64_t p = rlo; p < rhi;) {
            uint64_t q = p;
            int held = 0;
            for (uint64_t g = p; r && g < p + OCERZ_HOST_PAGE; g += OCERZ_GUEST_PAGE)
                held |= slot_owner(slot_load(r, slot_index(r, g))) != 0;
            while (q < rhi) {
                int h = 0;
                for (uint64_t g = q; r && g < q + OCERZ_HOST_PAGE; g += OCERZ_GUEST_PAGE)
                    h |= slot_owner(slot_load(r, slot_index(r, g))) != 0;
                if (h != held)
                    break;
                q += OCERZ_HOST_PAGE;
            }
            if (held) {
                lost += q - p;
            } else {
                uint64_t got = pin_alias(p, q);
                pinned += got;
                failed += got == 0;
            }
            p = q;
        }
    }
    map_lock_release();
    ocerz_low_fill_host_holes();
    OCERZ_LOG("native Wine: %#llx bytes of host memory below %#llx aliased into the shadow and pinned in %d ranges;"
              " %#llx bytes left to guest segments, %d remaps refused\n",
              (unsigned long long)pinned, (unsigned long long)OCERZ_LOW_LIMIT, g_pin_n,
              (unsigned long long)lost, failed);
}

int ocerz_mem_init_low_shadow(void)
{

    static const uint64_t candidates[] = {
        0x8000000000ull, 0x10000000000ull, 0x500000000ull, 0x600000000000ull,
    };
    uint64_t topsz = OCERZ_TOP_HI - OCERZ_TOP_LO;
    /* with OCERZ_LOWSPEC the top strip's shadow lies below the window, so that nothing but the window stands
       at its base and everything above the window, to twice the base, can be kept unmapped (below) */
    int spec = getenv("OCERZ_LOWSPEC") != NULL;
    uint64_t strip = spec ? round_up(topsz) : 0;
    uint64_t blocksz = spec ? strip + OCERZ_LOW_LIMIT : OCERZ_LOW_LIMIT + topsz;
    map_lock_acquire();
    if (ocerz_low_base) {
        map_lock_release();
        return OCERZ_OK;
    }
    uint64_t base = 0;
    const char *env = getenv("OCERZ_LOWBASE");
    if (env && env[0]) {
        uint64_t want = strtoull(env, NULL, 0);
        base = reserve_host_fixed(want - strip, blocksz);
        if (base)
            base += strip;
        if (base != want) {
            map_lock_release();
            OCERZ_FATAL("cannot reserve inherited low-shadow base %#llx\n",
                        (unsigned long long)want);
            return OCERZ_ENOMEM;
        }
    } else {
        for (size_t k = 0; k < sizeof candidates / sizeof candidates[0] && !base; k++) {
            base = reserve_host_fixed(candidates[k] - strip, blocksz);
            if (base)
                base += strip;
        }
        if (!base) {
            map_lock_release();
            OCERZ_FATAL("no host base accepts the %#llx-byte shadow block\n",
                        (unsigned long long)blocksz);
            return OCERZ_ENOMEM;
        }
        char buf[24];
        snprintf(buf, sizeof buf, "%#llx", (unsigned long long)base);
        setenv("OCERZ_LOWBASE", buf, 1);
    }
    if (!region_add(0, OCERZ_LOW_LIMIT) || !region_add(OCERZ_TOP_LO, OCERZ_TOP_HI)) {
        map_lock_release();
        return OCERZ_ENOMEM;
    }
    ocerz_top_base = spec ? base - strip : base + OCERZ_LOW_LIMIT;
    ocerz_low_base = base;
    /*
     * OCERZ_LOWSPEC=1: translated code may form a host address as addr | base without asking which side of
     * 12 GB addr is on.  That is the window for an address below it and the address itself for one above it
     * that has the bit already, as Wine's own high memory does.  For one above it without the bit the result
     * is the address plus base, which must fault so that the access can be learned (ocerz_jit_note_lowspec_fault):
     * everything from the window's end to twice the base is reserved and never mapped, and so is what stands
     * that far above the system's small-object heap.  Only when the base is one bit and both could be had.
     */
    if (spec && !(base & (base - 1)) && base >= (OCERZ_LOW_LIMIT << 2)) {
        uint64_t window_end = base + OCERZ_LOW_LIMIT;
        uint64_t nano = 0x600000000000ull + base;
        ocerz_low_spec_ok = reserve_host_fixed(window_end, 2 * base - window_end) == window_end &&
                            reserve_host_fixed(nano, 64ull << 30) == nano;
    }
    if (spec)
        OCERZ_LOG("low window: an address may be given the window's bit untested: %s\n",
                  ocerz_low_spec_ok ? "yes" : "no, the window's base is not one bit or what must stay unmapped could not be reserved");
    map_lock_release();
    ocerz_low_fill_host_holes();
    OCERZ_LOG("low shadow window guest [0, %#llx) -> host %#llx; top strip [%#llx, %#llx) -> host %#llx\n",
              (unsigned long long)OCERZ_LOW_LIMIT, (unsigned long long)base,
              (unsigned long long)OCERZ_TOP_LO, (unsigned long long)OCERZ_TOP_HI,
              (unsigned long long)ocerz_top_base);
    return OCERZ_OK;
}

int ocerz_mem_register_range(uint64_t glo, uint64_t ghi)
{
    uint64_t lo = round_down(glo);
    uint64_t hi = round_up(ghi);
    map_lock_acquire();
    if (region_for_range(lo, hi)) {
        map_lock_release();
        return OCERZ_OK;
    }
    if (lo < OCERZ_LOW_LIMIT || reserve_host_fixed(lo, hi - lo) != lo) {
        map_lock_release();
        return OCERZ_ENOMEM;
    }
    int ok = region_add(lo, hi) != NULL;
    if (!ok)
        mach_vm_deallocate(mach_task_self(), lo, hi - lo);
    map_lock_release();
    if (ok)
        OCERZ_LOG("registered identity guest range [%#llx, %#llx)\n",
                  (unsigned long long)lo, (unsigned long long)hi);
    return ok ? OCERZ_OK : OCERZ_ENOMEM;
}

int ocerz_guest_vm_region(uint64_t *addr, uint64_t *size, unsigned *prot,
                          unsigned *max_prot)
{
    uint64_t query = guest_round_down(*addr);
    const uint64_t tail_end = 0x1000000000000ull;
    map_lock_acquire();
    for (int guard = 0; guard <= MEM_REGION_MAX; guard++) {
        const MemRegion *cls = NULL;
        const MemRegion *next = NULL;
        for (int k = 0; k < region_n; k++) {
            if (!cls && query >= regions[k].glo && query < regions[k].ghi)
                cls = &regions[k];
            else if (regions[k].glo > query &&
                     (!next || regions[k].glo < next->glo))
                next = &regions[k];
        }
        if (cls) {
            size_t n = region_slots(cls);
            size_t qi = slot_index(cls, query);
            size_t pi = slot_is_data(slot_load(cls, qi))
                ? qi : word_bit_next(cls->edge, qi + 1, n, 1);
            if (pi < n) {
                uint32_t state = slot_load(cls, pi);
                unsigned run_prot =
                    (state & MEM_SLOT_PROT_MASK) >> MEM_SLOT_PROT_SHIFT;
                size_t bi = pi == qi ? word_bit_prev(cls->edge, pi) : pi;
                size_t ei = word_bit_next(cls->edge, pi + 1, n, 1);
                *addr = cls->glo + (uint64_t)bi * OCERZ_GUEST_PAGE;
                *size = (uint64_t)(ei - bi) * OCERZ_GUEST_PAGE;
                *prot = run_prot;
                *max_prot = PROT_READ | PROT_WRITE | PROT_EXEC;
                map_lock_release();
                return 1;
            }
            query = cls->ghi;
            continue;
        }
        if (next && query < next->glo) {
            query = next->glo;
            continue;
        }
        break;
    }
    map_lock_release();
    *addr = query;
    *size = query < tail_end ? tail_end - query : OCERZ_HOST_PAGE;
    *prot = 0;
    *max_prot = 0;
    return 1;
}

static int map_fixed_locked(uint64_t gaddr, uint64_t len, int prot, int zero_overlap)
{
    uint64_t lo, hi;
    if (!guest_range(gaddr, len, &lo, &hi))
        return map_refuse(1, gaddr, gaddr + len, OCERZ_ENOMEM);
    if (g_pin_n && pinned_overlap(round_down(lo), round_up(hi)))
        return map_refuse(12, lo, hi, OCERZ_ENOMEM);
    MemRegion *r = region_for_range(round_down(lo), round_up(hi));
    if (!r)
        return map_refuse(2, lo, hi, OCERZ_ENOMEM);
    return install_mapping_locked(r, lo, hi, hi, prot, 1,
                                  zero_overlap ? gaddr : 0,
                                  zero_overlap ? gaddr + len : 0, NULL);
}

int ocerz_map_fixed(uint64_t gaddr, uint64_t len, int prot)
{
    map_lock_acquire();
    int rc = map_fixed_locked(gaddr, len, prot, 1);
    map_lock_release();
    memlog(prot == 0 ? "reserve" : "commit", gaddr, len, prot);
    return rc;
}

static int map_shared_overlay(uint64_t gaddr, uint64_t len, int prot,
                              int fd, uint64_t off, int padded,
                              const char *op)
{
    uint64_t data_lo, data_hi;
    if (!guest_range(gaddr, len, &data_lo, &data_hi))
        return OCERZ_ENOMEM;
    if (gaddr != data_lo || (fd >= 0 && (off & (OCERZ_GUEST_PAGE - 1))))
        return OCERZ_EUNSUP;
    uint64_t lo = round_down(data_lo);
    uint64_t hi = round_up(data_hi);
    uint64_t map_off = 0;
    if (g_pin_n && pinned_overlap(lo, hi))
        return OCERZ_ENOMEM;
    if (fd >= 0) {
        uint64_t prefix = data_lo - lo;
        if (off < prefix)
            return OCERZ_EUNSUP;
        map_off = off - prefix;
        if ((map_off & (OCERZ_HOST_PAGE - 1)) || map_off > INT64_MAX)
            return OCERZ_EUNSUP;
    }
    map_lock_acquire();
    MemRegion *r = region_for_range(lo, hi);
    if (!r) {
        map_lock_release();
        return OCERZ_ENOMEM;
    }
    for (uint64_t p = data_lo; p < data_hi; p += OCERZ_GUEST_PAGE) {
        if (!slot_is_data(slot_load(r, slot_index(r, p)))) {
            map_lock_release();
            return OCERZ_ENOMEM;
        }
    }
    for (uint64_t page = lo; page < hi; page += OCERZ_HOST_PAGE) {
        if (shared_load(r, pg_index(r, page)) & MEM_SHARED_PHYSICAL) {
            map_lock_release();
            return OCERZ_EUNSUP;
        }
        for (uint64_t p = page; p < page + OCERZ_HOST_PAGE;
             p += OCERZ_GUEST_PAGE) {
            if (p >= data_lo && p < data_hi)
                continue;
            uint32_t state = slot_load(r, slot_index(r, p));
            unsigned sibling_prot =
                (state & MEM_SLOT_PROT_MASK) >> MEM_SLOT_PROT_SHIFT;
            if (slot_is_data(state) && sibling_prot != PROT_NONE) {
                map_lock_release();
                return OCERZ_EUNSUP;
            }
        }
    }
    if (padded) {
        int fd_flags = fcntl(fd, F_GETFL);
        struct stat st;
        uint64_t map_len = hi - lo;
        if (fd < 0 || fd_flags < 0 || (fd_flags & O_ACCMODE) == O_RDONLY ||
            map_off > INT64_MAX - map_len || fstat(fd, &st) != 0 ||
            st.st_size < 0) {
            map_lock_release();
            return OCERZ_EUNSUP;
        }
        uint64_t need = map_off + map_len;
        if ((uint64_t)st.st_size < need &&
            ftruncate(fd, (off_t)need) != 0) {
            map_lock_release();
            return OCERZ_EUNSUP;
        }
    }
    void *want = ocerz_g2h(lo);
    int flags = MAP_SHARED | MAP_FIXED | (fd < 0 ? MAP_ANON : 0);
    void *got = mmap(want, (size_t)(hi - lo), host_prot(prot),
                     flags, fd, (off_t)map_off);
    if (got == MAP_FAILED || got != want) {
        map_lock_release();
        return OCERZ_ENOMEM;
    }
    for (uint64_t page = lo; page < hi; page += OCERZ_HOST_PAGE) {
        uint8_t mask = 0;
        uint64_t first = page > data_lo ? page : data_lo;
        uint64_t end = page + OCERZ_HOST_PAGE < data_hi
                     ? page + OCERZ_HOST_PAGE : data_hi;
        for (uint64_t p = first; p < end; p += OCERZ_GUEST_PAGE)
            mask |= shared_slot_bit(p);
        shared_store(r, pg_index(r, page),
                     (uint8_t)(MEM_SHARED_PHYSICAL |
                               (padded ? MEM_SHARED_PADDED : 0) | mask));
        bit_set(r, pg_index(r, page));
    }
    for (uint64_t p = data_lo; p < data_hi; p += OCERZ_GUEST_PAGE) {
        size_t i = slot_index(r, p);
        uint32_t state = slot_load(r, i);
        slot_store(r, i, slot_data_state(slot_owner(state), prot));
    }
    int rc = sync_host_range_locked(r, lo, hi);
    map_lock_release();
    memlog(op, gaddr, len, prot);
    return rc;
}

int ocerz_map_shared_anon(uint64_t gaddr, uint64_t len, int prot)
{
    return map_shared_overlay(gaddr, len, prot, -1, 0, 0, "shared-anon");
}

int ocerz_map_shared_file(uint64_t gaddr, uint64_t len, int prot, int fd, uint64_t off)
{
    return map_shared_overlay(gaddr, len, prot, fd, off, 0, "shared-file");
}

int ocerz_map_shared_file_padded(uint64_t gaddr, uint64_t len, int prot,
                                 int fd, uint64_t off)
{
    return map_shared_overlay(gaddr, len, prot, fd, off, 1,
                              "shared-file-padded");
}

uint64_t ocerz_map_anywhere(uint64_t len, int prot)
{
    if (len == 0 || len > UINT64_MAX - (OCERZ_GUEST_PAGE - 1))
        return 0;
    uint64_t glen = guest_round_up(len);
    map_lock_acquire();
    uint64_t gaddr = find_anywhere_locked(glen, OCERZ_HOST_PAGE);
    if (!gaddr) {
        if (getenv("OCERZ_OOMLOG")) {
            fprintf(stderr,
                    "ocerz: MAPOOM[%d] len=%#llx bump_next=%#llx arena=[%#llx,%#llx) free_above_bump=%#llx\n",
                    (int)getpid(), (unsigned long long)len, (unsigned long long)bump_next,
                    (unsigned long long)ocerz_arena_lo, (unsigned long long)ocerz_arena_hi,
                    (unsigned long long)(ocerz_arena_hi - bump_next));
        }
        map_lock_release();
        return 0;
    }
    uint64_t data_hi = gaddr + glen;
    uint64_t guard_hi;
    int rc = allocation_guard_end(data_hi, &guard_hi)
        ? install_mapping_locked(region_for_range(gaddr, guard_hi),
                                 gaddr, data_hi, guard_hi, prot, 0,
                                 gaddr, data_hi, NULL)
        : OCERZ_ENOMEM;
    if (rc == OCERZ_OK)
        bump_next = guard_hi;
    map_lock_release();
    return rc == OCERZ_OK ? gaddr : 0;
}

uint64_t ocerz_map_anywhere_aligned(uint64_t len, int prot, uint64_t align)
{
    if (align < OCERZ_HOST_PAGE)
        align = OCERZ_HOST_PAGE;
    if ((align & (align - 1)) != 0 || len == 0 ||
        len > UINT64_MAX - (OCERZ_GUEST_PAGE - 1))
        return 0;
    uint64_t glen = guest_round_up(len);
    map_lock_acquire();
    uint64_t gaddr = find_anywhere_locked(glen, align);
    if (!gaddr) {
        map_lock_release();
        return 0;
    }
    uint64_t data_hi = gaddr + glen;
    uint64_t guard_hi;
    int rc = allocation_guard_end(data_hi, &guard_hi)
        ? install_mapping_locked(region_for_range(gaddr, guard_hi),
                                 gaddr, data_hi, guard_hi, prot, 0,
                                 gaddr, data_hi, NULL)
        : OCERZ_ENOMEM;
    if (rc == OCERZ_OK)
        bump_next = guard_hi;
    map_lock_release();
    return rc == OCERZ_OK ? gaddr : 0;
}

void ocerz_mem_prefork(void)
{
    map_lock_acquire();
}

void ocerz_mem_postfork(void)
{
    map_lock_release();
}

int ocerz_map_hint(uint64_t gaddr, uint64_t len, int prot)
{
    if (len == 0 || gaddr > UINT64_MAX - len ||
        gaddr + len > UINT64_MAX - (OCERZ_HOST_PAGE - 1))
        return OCERZ_ENOMEM;
    uint64_t lo = gaddr & ~(OCERZ_HOST_PAGE - 1);
    uint64_t hi = round_up(gaddr + len);
    if (lo == 0 || hi <= lo || lo < OCERZ_LOW_LIMIT)
        return OCERZ_ENOMEM;
    map_lock_acquire();
    if (region_for_range(lo, hi)) {
        map_lock_release();
        return OCERZ_ENOMEM;
    }
    if (reserve_host_fixed(lo, hi - lo) != lo) {
        map_lock_release();
        return OCERZ_ENOMEM;
    }
    if (!region_add(lo, hi)) {
        map_lock_release();
        return OCERZ_ENOMEM;
    }
    int rc = map_fixed_locked(lo, hi - lo, prot, 0);
    map_lock_release();
    return rc;
}

int ocerz_map_claim_fixed(uint64_t gaddr, uint64_t len, int prot)
{
    uint64_t lo, hi;
    if (!guest_range(gaddr, len, &lo, &hi))
        return OCERZ_ENOMEM;
    uint64_t guard_hi;
    if (!allocation_guard_end(hi, &guard_hi))
        return OCERZ_ENOMEM;
    map_lock_acquire();
    MemRegion *r = region_for_range(round_down(lo), guard_hi);
    if (!r || lo < alloc_floor || guard_hi > ocerz_arena_hi) {
        map_lock_release();
        return OCERZ_ENOMEM;
    }
    int rc = install_mapping_locked(r, lo, hi, guard_hi, prot, 0,
                                    lo, hi, NULL);
    if (rc == OCERZ_OK && lo == bump_next)
        bump_next = guard_hi;
    map_lock_release();
    return rc;
}

uint64_t ocerz_map_donate(uint64_t len)
{
    if (len == 0 || len > UINT64_MAX - (OCERZ_HOST_PAGE - 1))
        return 0;
    uint64_t glen = round_up(len);
    map_lock_acquire();
    uint64_t gaddr = find_anywhere_locked(glen, OCERZ_HOST_PAGE);
    if (!gaddr) {
        map_lock_release();
        return 0;
    }
    uint64_t data_hi = gaddr + glen;
    uint64_t guard_hi;
    MemRegion *r = NULL;
    uint64_t affected_lo = UINT64_MAX, affected_hi = 0;
    uint32_t owner = 0;
    if (allocation_guard_end(data_hi, &guard_hi)) {
        r = region_for_range(gaddr, guard_hi);
        if (r)
            owner = claim_slots_locked(r, gaddr, data_hi, guard_hi,
                                       PROT_READ | PROT_WRITE,
                                       &affected_lo, &affected_hi);
    }
    if (!owner) {
        map_lock_release();
        return 0;
    }
    bump_next = guard_hi;
    for (uint64_t p = gaddr; p < data_hi; p += OCERZ_HOST_PAGE)
        bit_set(r, pg_index(r, p));
    map_lock_release();
    return gaddr;
}

int ocerz_map_claim_region(uint64_t gaddr, uint64_t len, int prot)
{
    uint64_t lo, hi;
    if (!guest_range(gaddr, len, &lo, &hi))
        return OCERZ_ENOMEM;
    if (g_pin_n && pinned_overlap(round_down(lo), round_up(hi)))
        return OCERZ_ENOMEM;
    map_lock_acquire();
    MemRegion *r = region_for_range(round_down(lo), round_up(hi));
    if (!r || (r->glo == ocerz_arena_lo && r->ghi == ocerz_arena_hi)) {
        map_lock_release();
        return OCERZ_ENOMEM;
    }
    int rc = install_mapping_locked(r, lo, hi, hi, prot, 0,
                                    lo, hi, NULL);
    map_lock_release();
    return rc;
}

static int protect_part(uint64_t lo, uint64_t hi, int prot)
{
    return ocerz_protect(lo, hi - lo, prot);
}

int ocerz_protect(uint64_t gaddr, uint64_t len, int prot)
{
    uint64_t lo, hi;
    if (!guest_range(gaddr, len, &lo, &hi))
        return OCERZ_ENOMEM;
    if (g_pin_n && pinned_overlap(round_down(lo), round_up(hi)))
        return for_unpinned(lo, hi, protect_part, prot);
    map_lock_acquire();
    MemRegion *r = region_for_range(round_down(lo), round_up(hi));
    int rc = r ? OCERZ_OK : OCERZ_ENOMEM;
    uint32_t seen[64];
    const size_t seen_cap = sizeof seen / sizeof seen[0];
    size_t n = 0;
    uint8_t shared = 0;
    for (uint64_t p = lo; rc == OCERZ_OK && p < hi;
         p += OCERZ_GUEST_PAGE, n++) {
        uint32_t state = slot_load(r, slot_index(r, p));
        if (!slot_is_data(state))
            rc = OCERZ_ENOMEM;
        if (p == lo || !(p & (OCERZ_HOST_PAGE - 1)))
            shared = shared_load(r, pg_index(r, p));
        if ((shared & MEM_SHARED_PHYSICAL) &&
            !(shared & shared_slot_bit(p)) && prot != PROT_NONE)
            rc = OCERZ_EUNSUP;
        if (n < seen_cap)
            seen[n] = slot_owner(state);
    }
    if (rc == OCERZ_OK) {
        n = 0;
        for (uint64_t p = lo; p < hi; p += OCERZ_GUEST_PAGE, n++) {
            size_t i = slot_index(r, p);
            uint32_t owner = n < seen_cap ? seen[n]
                                          : slot_owner(slot_load(r, i));
            slot_store(r, i, slot_data_state(owner, prot));
        }
        rc = sync_host_range_locked(r, lo, hi);
    }
    map_lock_release();
    memlog(host_prot(prot) == (PROT_READ | PROT_WRITE) ? "prot-rw" : "prot-ro",
           gaddr, len, prot);
    return rc;
}

static int unmap_part(uint64_t lo, uint64_t hi, int unused)
{
    (void)unused;
    return ocerz_unmap(lo, hi - lo);
}

int ocerz_unmap(uint64_t gaddr, uint64_t len)
{
    uint64_t lo, hi;
    if (!guest_range(gaddr, len, &lo, &hi))
        return OCERZ_ENOMEM;
    if (g_pin_n && pinned_overlap(round_down(lo), round_up(hi)))
        return for_unpinned(lo, hi, unmap_part, 0);
    map_lock_acquire();
    MemRegion *r = region_for_range(round_down(lo), round_up(hi));
    if (!r) {
        map_lock_release();
        return OCERZ_ENOMEM;
    }
    uint64_t affected_lo = UINT64_MAX, affected_hi = 0;
    release_range_locked(r, lo, hi, &affected_lo, &affected_hi);
    int rc = sync_host_range_locked(r, affected_lo, affected_hi);
    map_lock_release();
    memlog("unmap", gaddr, len, 0);

    if (gaddr <= 0x10000ull && hi >= 0x100000000ull)
        ocerz_init_gate_release();
    return rc;
}

static unsigned long g_armstat_armed, g_armstat_faults;
int ocerz_mem_armed_any(void) { return __atomic_load_n(&g_armed_live, __ATOMIC_RELAXED) > 0; }
static void armstat_dump(void)
{
    fprintf(stderr, "ocerz: ARMSTAT[%d] armed=%lu write-faults=%lu\n", (int)getpid(),
            g_armstat_armed, g_armstat_faults);
}
int ocerz_mem_arm_exec(uint64_t lo, uint64_t hi)
{
    static int dis = -1;
    if (dis < 0) {
        dis = getenv("OCERZ_NO_ARM_EXEC") ? 1 : 0;
        if (getenv("OCERZ_ARMSTAT")) atexit(armstat_dump);
    }
    if (dis || hi <= lo) return 0;
    uint64_t plo = round_down(lo), phi = round_up(hi);
    if (!region_for_range(plo, phi))   /* the shared cache's code, which no region holds: every block a launch loads */
        return 0;
    map_lock_acquire();
    MemRegion *r = region_for_range(plo, phi);
    int n = 0;
    if (r && r->armed) {
        for (uint64_t page = plo; page < phi; page += OCERZ_HOST_PAGE) {
            size_t i = pg_index(r, page);
            if (r->armed[i]) continue;
            if (!bit_test(r, i)) continue;
            if (shared_load(r, i) & MEM_SHARED_PHYSICAL) continue;
            int code_writable = 0;
            uint64_t slo = lo > page ? lo : page;
            uint64_t shi = hi < page + OCERZ_HOST_PAGE ? hi : page + OCERZ_HOST_PAGE;
            for (uint64_t p = slo & ~(OCERZ_GUEST_PAGE - 1); p < shi; p += OCERZ_GUEST_PAGE) {
                uint32_t st = slot_load(r, slot_index(r, p));
                if (slot_is_data(st) && ((st & MEM_SLOT_PROT_MASK) >> MEM_SLOT_PROT_SHIFT) & PROT_WRITE) {
                    code_writable = 1;
                    break;
                }
            }
            if (!code_writable) continue;
            int has_data;
            int gp = host_page_guest_prot(r, page, &has_data);
            if (!has_data) continue;
            r->armed[i] = 1;
            if (mprotect(ocerz_g2h(page), (size_t)OCERZ_HOST_PAGE, host_prot(gp) & ~PROT_WRITE) != 0)
                r->armed[i] = 0;
            else {
                n++, g_armstat_armed++;
                __atomic_add_fetch(&g_armed_live, 1, __ATOMIC_RELAXED);
            }
        }
    }
    map_lock_release();
    return n;
}

int ocerz_mem_disarm_range(uint64_t lo, uint64_t hi, uint64_t *pages, int max)
{
    if (hi <= lo || __atomic_load_n(&g_armed_live, __ATOMIC_RELAXED) <= 0) return 0;
    uint64_t plo = round_down(lo), phi = round_up(hi);
    int n = 0;
    map_lock_acquire();
    MemRegion *r = region_for_range(plo, phi);
    if (r && r->armed) {
        for (uint64_t page = plo; page < phi && n < max; page += OCERZ_HOST_PAGE) {
            size_t i = pg_index(r, page);
            if (!r->armed[i]) continue;
            r->armed[i] = 0;
            __atomic_sub_fetch(&g_armed_live, 1, __ATOMIC_RELAXED);
            int has_data;
            int gp = host_page_guest_prot(r, page, &has_data);
            if (has_data)
                mprotect(ocerz_g2h(page), (size_t)OCERZ_HOST_PAGE, host_prot(gp));
            pages[n++] = page;
        }
    }
    map_lock_release();
    return n;
}

static int disarm_ri;
static size_t disarm_pi;

int ocerz_mem_disarm_all(uint64_t *pages, int max)
{
    if (__atomic_load_n(&g_armed_live, __ATOMIC_RELAXED) <= 0) return 0;
    int n = 0;
    map_lock_acquire();
    int sri = disarm_ri;
    size_t spi = disarm_pi;
    for (int pass = 0; pass < 2 && n < max; pass++) {
        int rend = pass ? sri + 1 : region_n;
        for (int ri = pass ? 0 : sri; ri < rend && n < max; ri++) {
            MemRegion *r = &regions[ri];
            if (!r->armed) continue;
            size_t np = (size_t)((r->ghi - r->glo) / OCERZ_HOST_PAGE);
            size_t i = !pass && ri == sri ? spi : 0;
            if (pass && ri == sri && spi < np) np = spi;
            for (; i < np && n < max; i++) {
                if (!r->armed[i]) continue;
                r->armed[i] = 0;
                __atomic_sub_fetch(&g_armed_live, 1, __ATOMIC_RELAXED);
                uint64_t page = r->glo + (uint64_t)i * OCERZ_HOST_PAGE;
                int has_data;
                int gp = host_page_guest_prot(r, page, &has_data);
                if (has_data)
                    mprotect(ocerz_g2h(page), (size_t)OCERZ_HOST_PAGE, host_prot(gp));
                pages[n++] = page;
            }
            disarm_ri = ri, disarm_pi = i;
        }
    }
    map_lock_release();
    return n;
}

int ocerz_mem_exec_write_fault(uint64_t gaddr)
{
    if (gaddr == UINT64_MAX) return 0;
    uint64_t page = round_down(gaddr);
    map_lock_acquire();
    MemRegion *r = region_for_range(page, page + OCERZ_HOST_PAGE);
    int hit = 0;
    if (r && r->armed) {
        size_t i = pg_index(r, page);
        int has_data;
        int gp = host_page_guest_prot(r, page, &has_data);
        if (r->armed[i]) {
            r->armed[i] = 0;
            __atomic_sub_fetch(&g_armed_live, 1, __ATOMIC_RELAXED);
            g_armstat_faults++;
            if (has_data && mprotect(ocerz_g2h(page), (size_t)OCERZ_HOST_PAGE, host_prot(gp)) == 0)
                hit = 1;
        } else if (has_data && bit_test(r, i) && (gp & PROT_WRITE) &&
                   !(shared_load(r, i) & MEM_SHARED_PHYSICAL)) {
            hit = 2;
        }
    }
    map_lock_release();
    return hit;
}

int ocerz_addr_committed(uint64_t gaddr)
{
    if (gaddr == UINT64_MAX)
        return -1;
    const MemRegion *r = region_for_range(round_down(gaddr), round_up(gaddr + 1));
    if (!r)
        return -1;
    return slot_is_data(slot_load(r, slot_index(r, gaddr))) ? 1 : 0;
}

int ocerz_addr_prot(uint64_t gaddr)
{
    if (gaddr == UINT64_MAX)
        return -1;
    const MemRegion *r = region_for_range(round_down(gaddr),
                                          round_up(gaddr + 1));
    if (!r)
        return -1;
    uint32_t state = slot_load(r, slot_index(r, gaddr));
    if (!slot_is_data(state))
        return -1;
    return (int)((state & MEM_SLOT_PROT_MASK) >> MEM_SLOT_PROT_SHIFT);
}

/* 1 if a mapping, of any protection, or an allocation's guard covers the guest page at gaddr, 0 if it is free,
 * -1 outside the arena: what mincore and an mmap hint ask, where ocerz_addr_prot sees only readable data */
int ocerz_addr_mapped(uint64_t gaddr)
{
    if (gaddr == UINT64_MAX)
        return -1;
    const MemRegion *r = region_for_range(round_down(gaddr), round_up(gaddr + 1));
    if (!r)
        return -1;
    return slot_load(r, slot_index(r, gaddr)) != 0;
}

/* Raises the address ocerz_map_anywhere hands memory out from, leaving what lies below to fixed mappings. */
void ocerz_mem_set_alloc_floor(uint64_t floor)
{
    map_lock_acquire();
    if (floor > alloc_floor && floor < ocerz_arena_hi) {
        alloc_floor = floor;
        if (bump_next < floor)
            bump_next = floor;
    }
    map_lock_release();
}

int ocerz_mem_set_alloc_ceiling(uint64_t ceiling)
{
    map_lock_acquire();
    int ok = ceiling > alloc_floor && ceiling <= alloc_top() && bump_next <= ceiling;
    if (ok)
        alloc_ceiling = ceiling;
    map_lock_release();
    return ok ? OCERZ_OK : OCERZ_ENOMEM;
}

int ocerz_addr_readable(uint64_t gaddr)
{
    int prot = ocerz_addr_prot(gaddr);
    return prot >= 0 && (prot & PROT_READ) != 0;
}

int ocerz_mem_overlaps(uint64_t gaddr, uint64_t len)
{
    if (len == 0 || gaddr > UINT64_MAX - len)
        return 0;
    uint64_t lo = round_down(gaddr), hi = gaddr + len;
    int n = __atomic_load_n(&region_n, __ATOMIC_ACQUIRE);
    for (int k = 0; k < n; k++)
        if (lo < regions[k].ghi && hi > regions[k].glo)
            return 1;
    return 0;
}

unsigned ocerz_host_region_prot(uint64_t gaddr, uint64_t *base, uint64_t *size)
{
    mach_vm_address_t a = (mach_vm_address_t)(uintptr_t)ocerz_g2h(gaddr);
    mach_vm_size_t sz = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj = MACH_PORT_NULL;
    kern_return_t kr = mach_vm_region(mach_task_self(), &a, &sz,
                                      VM_REGION_BASIC_INFO_64,
                                      (vm_region_info_t)&info, &cnt, &obj);
    if (kr != KERN_SUCCESS)
        return ~0u;
    if (base) *base = (uint64_t)a;
    if (size) *size = (uint64_t)sz;
    return (unsigned)(info.protection & 0xff) | ((unsigned)(info.max_protection & 0xff) << 8);
}
