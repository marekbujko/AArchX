/*
 * The JIT tier: basic blocks of guest x86_64 translated to native arm64.
 *
 * ocerz_jit_retire_count goes up every time an invalidation retires
 * translations, whether a range was hit or everything was, before any code is
 * patched.  A caller that runs code which may invalidate, a bridged call from
 * inside a block above all, reads it before and after, and an unchanged count
 * means the translated continuation it is about to return to is still the
 * translation of the bytes that are there.
 */
#ifndef OCERZ_JIT_H
#define OCERZ_JIT_H

#include <setjmp.h>

#include "ocerz/cpu.h"

struct OcerzVM;

extern __thread sigjmp_buf *ocerz_jit_decode_recover;
/* Set while translate or a run of tcache loads (tc_load_ahead) has this
   thread's JIT pages writable; a fault recovered through
   ocerz_jit_decode_recover skips sigreturn, so the handler reopens them. */
extern __thread int ocerz_jit_wx_open;

typedef struct OcerzJit OcerzJit;

typedef struct OcerzJitFaultInfo {
    uint64_t block_rip;
    uint64_t insn_rip;
    uint32_t host_word;
    int32_t insn_index;
    uint8_t host_holds[8];
    uint8_t n_pinned;
    uint8_t pin_class;
} OcerzJitFaultInfo;

int ocerz_jit_prof_op(const struct OcerzVM *vm, const void *host_pc, unsigned *op, unsigned *word, unsigned *mem);
OcerzJit *ocerz_jit_create(struct OcerzVM *vm);
void ocerz_jit_destroy(OcerzJit *jit);
int ocerz_jit_step(struct OcerzVM *vm, OcerzCPU *cpu);
typedef struct OcerzJitAotStats {
    uint64_t blocks, failed, saved, present, profiled, ms;
    int models, full;
} OcerzJitAotStats;
int ocerz_jit_aot(struct OcerzVM *vm, const uint64_t *seed, size_t nseed, const uint64_t (*rng)[2], int nrng,
                  const uint64_t *pseed, size_t npseed, OcerzJitAotStats *st);
uint64_t ocerz_jit_blocks(const OcerzJit *jit);
void ocerz_jit_prof_stats(const struct OcerzVM *vm, uint64_t *translated, uint64_t *live,
                          uint64_t *retires, uint64_t *flips);
extern int ocerz_jit_time_xlat;
extern uint64_t ocerz_jit_xlat_ns;
extern uint64_t ocerz_jit_retire_ns;
int ocerz_jit_lock_held_self(void);
const int *ocerz_jit_lock_depth_ptr(void);
struct OcerzCPU *ocerz_jit_lock_owner_cpu(void);
void ocerz_jit_prefork(void);
void ocerz_jit_postfork(void);

void ocerz_jit_request_stop(struct OcerzVM *vm);
void ocerz_jit_request_stop_ex(struct OcerzVM *vm, int patch_sites);
int ocerz_jit_signal_stop(struct OcerzVM *vm, OcerzCPU *cpu, const void *host_pc);
void ocerz_jit_signal_unstop(struct OcerzVM *vm, OcerzCPU *cpu);

void ocerz_jit_require_ordered(struct OcerzVM *vm);
/* A thread that may run guest code next to the others appeared (thread, workqueue, callback, spawn): ordered memory
   from here on, unless OCERZ_SINGLE_RUNNER keeps plain code while only one thread runs guest code. */
void ocerz_jit_thread_appears(struct OcerzVM *vm);
void ocerz_jit_fork_appears(struct OcerzVM *vm);
void ocerz_jit_note_inherit_share(void);
void ocerz_jit_guest_suspends(struct OcerzVM *vm);
/* Hardware TSO (src/cpu.c): the calling thread asks for it before running guest code, and a refusal while the process
   relies on it makes ordered code order in software from here on (ocerz_jit_hwtso_lost) before the thread goes on. */
void ocerz_jit_hwtso_thread(struct OcerzVM *vm);
void ocerz_jit_hwtso_lost(struct OcerzVM *vm);
/* OCERZ_SINGLE_RUNNER: this thread stops (a system call) and starts again running guest code; leave answers whether
   it was counted, and only then does the matching enter count it again. */
int ocerz_jit_sr_leave(void);
void ocerz_jit_sr_enter(void);
int ocerz_jit_sr_thread_start(void);
void ocerz_jit_sr_thread_end(void);
void ocerz_jit_start_ordered(struct OcerzVM *vm);
void ocerz_jit_prefault(struct OcerzVM *vm, size_t records);
void ocerz_jit_prefault_lazy(void);
void ocerz_jit_invalidate_all(struct OcerzVM *vm);
void ocerz_jit_invalidate_range(struct OcerzVM *vm, uint64_t addr, uint64_t len);
extern uint64_t ocerz_jit_retire_count;
static inline uint64_t ocerz_jit_retire_epoch(void)
{
    return __atomic_load_n(&ocerz_jit_retire_count, __ATOMIC_ACQUIRE);
}
void ocerz_jit_forget(struct OcerzVM *vm);

int ocerz_jit_code_range(struct OcerzVM *vm, const uint32_t **lo, const uint32_t **hi);
int ocerz_jit_owner_pid(struct OcerzVM *vm);
int ocerz_jit_fault_rip(const struct OcerzVM *vm, const void *host_pc, uint64_t *out_rip);
int ocerz_jit_note_commpage_fault(struct OcerzVM *vm, const void *host_pc, uint64_t fault_rip);
int ocerz_jit_fault_pair(const void *host_pc);
int ocerz_jit_note_align_fault(struct OcerzVM *vm, const void *host_pc, uint64_t fault_rip);
int ocerz_jit_hotpatch_align(struct OcerzVM *vm, const void *host_pc);
void ocerz_jit_fault_recover_xmm(const struct OcerzVM *vm, const void *host_pc,
                                 const void *host_v, OcerzCPU *cpu);
int ocerz_jit_fault_info(const struct OcerzVM *vm, const void *host_pc,
                         OcerzJitFaultInfo *out);

int ocerz_jit_pc_in_arena(const struct OcerzVM *vm, const void *host_pc);
/* the access an alignment arm stands for when host_pc is inside one, else host_pc itself */
const void *ocerz_jit_arm_site(const struct OcerzVM *vm, const void *host_pc);
/* the second tier (src/jit.c, "two tiers"): whether it is on, and the host pcs n busy guest threads were sampled at */
int ocerz_jit_tier_on(void);
/* a fork's child has no sampler until it has translated some blocks of its own (src/vm.c) */
extern int ocerz_tier_forked;
void ocerz_vm_tier_forked(struct OcerzVM *vm);
int ocerz_jit_tier_feed(struct OcerzVM *vm, const void *const *pcs, int n);
void ocerz_jit_tier_stats(uint64_t out[15]);
int ocerz_jit_note_lowspec_fault(struct OcerzVM *vm, const void *host_pc, uint64_t fault_rip, uint64_t host_addr,
                                 int kept);
void ocerz_jit_postfork_child(void);
uint64_t ocerz_jit_thread_mark(void);
void ocerz_jit_thread_restore(uint64_t mark);
/* whether a translated ret can read cpu->ras below ras_top 0 (the ring kept in the cpu rather than on the host stack,
 * OCERZ_NO_HOST_RAS=1, pops without an empty check) */
int ocerz_jit_ras_wraps(void);

int ocerz_jit_guest_gprs_at(const struct OcerzVM *vm, const void *host_pc,
                            const uint64_t *host_x, const OcerzCPU *cpu, uint64_t out[16]);
void ocerz_jit_fault_recover_regs(const struct OcerzVM *vm, const void *host_pc,
                                  const uint64_t *host_x, OcerzCPU *cpu);

void ocerz_jit_fault_recover_flags(const struct OcerzVM *vm,
                                   const void *host_pc, OcerzCPU *cpu);

#endif
