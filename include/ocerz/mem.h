/*
 * Guest memory: an affine guest-to-host mapping plus a reserved arena.
 *
 * The address predicates come in several strengths on purpose.  Fault
 * attribution counts guest addresses below the arena (a NULL dereference is
 * still the guest's fault), while the strict test covers only the actual
 * reservation and excludes host allocations.  In identity mode a plain-form JIT
 * access to the guest commpage range faults on an unmappable host address and
 * the fault handler resolves it, so that range is deliberately not treated as
 * invalid here.  The Wine layout does the same for the top strip and the
 * commpage above it: a translated access there arrives at its identity
 * address, beyond the highest address an arm64 process can map, and faults
 * into the handler, which teaches that block the full translation.
 */
#ifndef OCERZ_MEM_H
#define OCERZ_MEM_H

#include "ocerz/types.h"

extern uint64_t ocerz_guest_base;
extern uint64_t ocerz_arena_lo;
extern uint64_t ocerz_arena_hi;
extern uint64_t ocerz_guest_slide;
extern uint64_t ocerz_low_base;
extern uint64_t ocerz_top_base;
/* the low window's base is one bit and what a high address with that bit set by mistake would reach is kept
   unmapped, so a translated access may set the bit without testing the address (src/jit.c, "an orr for a guard") */
extern int ocerz_low_spec_ok;
extern uint8_t *ocerz_commpage;
extern uint8_t *ocerz_pin_map;

#define OCERZ_COMMPAGE_LO 0x00007fffffe00000ull
#define OCERZ_COMMPAGE_HI 0x00007fffffe04000ull
#define OCERZ_LOW_LIMIT   0x0000000300000000ull
#define OCERZ_NULL_LIMIT  0x0000000000010000ull
#define OCERZ_TOP_LO      0x00007ffffe000000ull
#define OCERZ_TOP_HI      0x00007fffffe00000ull
#define OCERZ_GUEST_PAGE_SIZE 0x1000ull
#define OCERZ_HOST_PAGE_SIZE  0x4000ull

/* A host page below the low limit that native mode pinned (mem.c): the guest
   reads it through its alias in the shadow, and its number is the host's. */
static inline int ocerz_pinned_page(uint64_t gaddr)
{
    return ocerz_pin_map && gaddr < OCERZ_LOW_LIMIT && ((ocerz_pin_map[gaddr >> 17] >> ((gaddr >> 14) & 7)) & 1);
}

/* In native mode, which pins host memory below 12 GB, a value in the first 64 KB
   is nobody's memory but often a sentinel handed to host code (objc's empty
   autorelease pool is token 1), so it crosses as it is.  Cache mode keeps it in
   the shadow, where its translated code puts it too. */
static inline void *ocerz_g2h(uint64_t gaddr)
{
    if (ocerz_commpage && gaddr >= OCERZ_COMMPAGE_LO && gaddr < OCERZ_COMMPAGE_HI)
        return ocerz_commpage + (gaddr - OCERZ_COMMPAGE_LO);
    if (ocerz_low_base) {
        if (gaddr < OCERZ_LOW_LIMIT) {
            if ((gaddr < OCERZ_NULL_LIMIT && ocerz_pin_map) || ocerz_pinned_page(gaddr))
                return (void *)(uintptr_t)gaddr;
            return (void *)(uintptr_t)(gaddr + ocerz_low_base);
        }
        if (gaddr - OCERZ_TOP_LO < OCERZ_TOP_HI - OCERZ_TOP_LO)
            return (void *)(uintptr_t)(gaddr - OCERZ_TOP_LO + ocerz_top_base);
    }
    return (void *)(uintptr_t)(gaddr + ocerz_guest_base);
}

void ocerz_commpage_init(void);

static inline uint64_t ocerz_h2g(const void *haddr)
{
    uint64_t h = (uint64_t)(uintptr_t)haddr;
    if (ocerz_low_base) {
        if (h - ocerz_low_base < OCERZ_LOW_LIMIT)
            return h - ocerz_low_base;
        if (h - ocerz_top_base < OCERZ_TOP_HI - OCERZ_TOP_LO)
            return h - ocerz_top_base + OCERZ_TOP_LO;
    }
    return h - ocerz_guest_base;
}

static inline int ocerz_host_in_guest_space(const void *haddr)
{
    uint64_t h = (uint64_t)(uintptr_t)haddr;
    if (ocerz_commpage) {
        uint64_t c = (uint64_t)(uintptr_t)ocerz_commpage;
        if (h - c < OCERZ_COMMPAGE_HI - OCERZ_COMMPAGE_LO)
            return 1;
        if (ocerz_guest_base == 0 && h - OCERZ_COMMPAGE_LO < OCERZ_COMMPAGE_HI - OCERZ_COMMPAGE_LO)
            return 1;
    }
    if (ocerz_low_base) {
        if (h - ocerz_low_base < OCERZ_LOW_LIMIT)
            return 1;
        if (h - ocerz_top_base < OCERZ_TOP_HI - OCERZ_TOP_LO)
            return 1;
        if (h - OCERZ_TOP_LO < OCERZ_COMMPAGE_HI - OCERZ_TOP_LO)
            return 1;
        /* an address above the window that was given the window's bit by mistake (ocerz_low_spec_ok): the guest's
           access, to be learned and repeated in full */
        if (ocerz_low_spec_ok && (h & ocerz_low_base) && h - ocerz_low_base >= OCERZ_LOW_LIMIT)
            return 1;
    }
    return h - ocerz_guest_base < ocerz_arena_hi;
}

static inline int ocerz_host_in_guest_reservation(const void *haddr)
{
    uint64_t h = (uint64_t)(uintptr_t)haddr;
    if (ocerz_low_base) {
        if (h - ocerz_low_base < OCERZ_LOW_LIMIT)
            return 1;
        if (h - ocerz_top_base < OCERZ_TOP_HI - OCERZ_TOP_LO)
            return 1;
    }
    uint64_t g = h - ocerz_guest_base;
    return g >= ocerz_arena_lo && g < ocerz_arena_hi;
}

int ocerz_mem_init(uint64_t lo, uint64_t hi);
void ocerz_mem_set_alloc_floor(uint64_t floor);
/* keeps allocations without an address below ceiling, leaving the arena above it to callers that map by address */
int ocerz_mem_set_alloc_ceiling(uint64_t ceiling);
int ocerz_addr_mapped(uint64_t gaddr);
int ocerz_mem_init_identity(uint64_t size);
int ocerz_mem_init_identity_at(uint64_t base, uint64_t size);
extern int ocerz_wine_process;
#define OCERZ_WINE_ARENA_BASE 0x7a0000000000ull
int ocerz_mem_init_low_shadow(void);
void ocerz_mem_pin_host_low(void);
void ocerz_mem_pin_refresh(void);
int ocerz_host_low_readable(uint64_t lo, uint64_t hi);
int ocerz_mem_unpinned_parts(uint64_t lo, uint64_t hi, uint64_t *out, int max);
int ocerz_mem_range_in_use(uint64_t gaddr, uint64_t len);
int ocerz_mem_pinned(uint64_t gaddr, uint64_t len);
void ocerz_low_fill_host_holes(void);
int ocerz_mem_register_range(uint64_t glo, uint64_t ghi);
int ocerz_map_fixed(uint64_t gaddr, uint64_t len, int prot);
int ocerz_map_shared_anon(uint64_t gaddr, uint64_t len, int prot);
int ocerz_map_shared_file(uint64_t gaddr, uint64_t len, int prot, int fd, uint64_t off);
int ocerz_map_shared_file_padded(uint64_t gaddr, uint64_t len, int prot,
                                 int fd, uint64_t off);
int ocerz_map_hint(uint64_t gaddr, uint64_t len, int prot);
int ocerz_map_claim_fixed(uint64_t gaddr, uint64_t len, int prot);
int ocerz_map_claim_region(uint64_t gaddr, uint64_t len, int prot);
uint64_t ocerz_map_donate(uint64_t len);
void ocerz_mem_prefork(void);
void ocerz_mem_postfork(void);
uint64_t ocerz_map_anywhere(uint64_t len, int prot);
uint64_t ocerz_map_anywhere_aligned(uint64_t len, int prot, uint64_t align);
int ocerz_protect(uint64_t gaddr, uint64_t len, int prot);
int ocerz_unmap(uint64_t gaddr, uint64_t len);
int ocerz_addr_committed(uint64_t gaddr);
int ocerz_mem_arm_exec(uint64_t lo, uint64_t hi);
int ocerz_mem_exec_write_fault(uint64_t gaddr);
int ocerz_mem_disarm_all(uint64_t *pages, int max);
int ocerz_mem_disarm_range(uint64_t lo, uint64_t hi, uint64_t *pages, int max);
int ocerz_mem_armed_any(void);
int ocerz_addr_prot(uint64_t gaddr);
int ocerz_addr_readable(uint64_t gaddr);
int ocerz_mem_overlaps(uint64_t gaddr, uint64_t len);
int ocerz_commit_fault_page(uint64_t gaddr);
unsigned ocerz_host_region_prot(uint64_t gaddr, uint64_t *base, uint64_t *size);
int ocerz_guest_vm_region(uint64_t *addr, uint64_t *size, unsigned *prot,
                          unsigned *max_prot);

void ocerz_init_gate_arm(void);
void ocerz_init_gate_release(void);
void ocerz_init_gate_wait(void);
void ocerz_init_gate_prefork(void);
void ocerz_init_gate_postfork_parent(void);
void ocerz_init_gate_postfork_child(void);

static inline uint64_t ocerz_ld(uint64_t gaddr, int size)
{
    const void *p = ocerz_g2h(gaddr);
    switch (size) {
    case 1:
        return __atomic_load_n((const uint8_t *)p, __ATOMIC_ACQUIRE);
    case 2:
        if (((uintptr_t)p & 1) == 0)
            return __atomic_load_n((const uint16_t *)p, __ATOMIC_ACQUIRE);
        break;
    case 4:
        if (((uintptr_t)p & 3) == 0)
            return __atomic_load_n((const uint32_t *)p, __ATOMIC_ACQUIRE);
        break;
    case 8:
        if (((uintptr_t)p & 7) == 0)
            return __atomic_load_n((const uint64_t *)p, __ATOMIC_ACQUIRE);
        break;
    default:
        break;
    }
    uint64_t v = 0;
    __builtin_memcpy(&v, p, (size_t)size);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return v;
}

extern uint64_t ocerz_watch_addr;
extern uint64_t ocerz_watch_len;
extern uint64_t ocerz_watch_val;
extern uint64_t ocerz_watch_shadow;
void ocerz_watch_hit(uint64_t gaddr, int size, uint64_t lo, uint64_t hi);

static inline void ocerz_st(uint64_t gaddr, int size, uint64_t v)
{
    if (ocerz_watch_addr && gaddr < ocerz_watch_addr + ocerz_watch_len &&
        gaddr + (uint64_t)size > ocerz_watch_addr)
        ocerz_watch_hit(gaddr, size, v, 0);
    if (ocerz_watch_val && v == ocerz_watch_val)
        ocerz_watch_hit(gaddr, size, v, 0);
    if (ocerz_watch_shadow && ocerz_low_base && size == 8 &&
        v - ocerz_low_base < OCERZ_LOW_LIMIT)
        ocerz_watch_hit(gaddr, size, v, 0);
    void *p = ocerz_g2h(gaddr);
    switch (size) {
    case 1:
        __atomic_store_n((uint8_t *)p, (uint8_t)v, __ATOMIC_RELEASE);
        return;
    case 2:
        if (((uintptr_t)p & 1) == 0) {
            __atomic_store_n((uint16_t *)p, (uint16_t)v, __ATOMIC_RELEASE);
            return;
        }
        break;
    case 4:
        if (((uintptr_t)p & 3) == 0) {
            __atomic_store_n((uint32_t *)p, (uint32_t)v, __ATOMIC_RELEASE);
            return;
        }
        break;
    case 8:
        if (((uintptr_t)p & 7) == 0) {
            __atomic_store_n((uint64_t *)p, v, __ATOMIC_RELEASE);
            return;
        }
        break;
    default:
        break;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __builtin_memcpy(p, &v, (size_t)size);
}

static inline Ocerz128 ocerz_ld128(uint64_t gaddr)
{
    const void *p = ocerz_g2h(gaddr);
    Ocerz128 v;
    if (((uintptr_t)p & 7) == 0) {
        v.lo = __atomic_load_n((const uint64_t *)p, __ATOMIC_ACQUIRE);
        v.hi = __atomic_load_n((const uint64_t *)p + 1, __ATOMIC_ACQUIRE);
    } else {
        __builtin_memcpy(&v, p, 16);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
    }
    return v;
}

static inline void ocerz_st128(uint64_t gaddr, Ocerz128 v)
{
    if (ocerz_watch_addr && ocerz_watch_addr - gaddr < 16)
        ocerz_watch_hit(gaddr, 16, v.lo, v.hi);
    if (ocerz_watch_val && (v.lo == ocerz_watch_val || v.hi == ocerz_watch_val))
        ocerz_watch_hit(gaddr, 16, v.lo, v.hi);
    if (ocerz_watch_shadow && ocerz_low_base &&
        (v.lo - ocerz_low_base < OCERZ_LOW_LIMIT ||
         v.hi - ocerz_low_base < OCERZ_LOW_LIMIT))
        ocerz_watch_hit(gaddr, 16, v.lo, v.hi);
    void *p = ocerz_g2h(gaddr);
    if (((uintptr_t)p & 7) == 0) {
        __atomic_store_n((uint64_t *)p, v.lo, __ATOMIC_RELEASE);
        __atomic_store_n((uint64_t *)p + 1, v.hi, __ATOMIC_RELEASE);
    } else {
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __builtin_memcpy(p, &v, 16);
    }
}

#endif
