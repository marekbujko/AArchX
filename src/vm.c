/*
 * The master run loop and crash containment.
 *
 * ---- suspending a guest thread ----
 * JavaScriptCore's garbage collector suspends each mutator, reads its
 * registers with thread_get_state and scans its stack.  Handed to the host
 * kernel, thread_suspend froze the ocerz thread wherever it happened to be:
 * Safari's main thread stopped inside the translator holding jit_lock and
 * every other cpu, the collector included, then blocked on that lock for good
 * - and an x86 thread_get_state on an arm64 thread fails outright anyway.  So
 * a suspend of a thread running guest code reports done only once the target
 * holds no ocerz lock: parked at a safe point, inside a raw host wait, or
 * stopped by the kernel with its pc in a translated block, where the pinned
 * host registers are its guest registers.  Anywhere else - translator, C
 * helper, interpreter - it is let go and caught a moment later.
 *
 * ---- signals ----
 * ocerz emulates the guest's signal mask itself, so the HOST thread must never
 * block asynchronous signals: wineserver suspends and APC-kicks guest threads
 * with SIGUSR1 sent to the host thread, and a host mask that blocks it leaves
 * the thread "suspended" server-side forever (Steam's CEF browser deadlocked
 * that way, 2026-09-06).  XNU starts libdispatch workqueue threads with all
 * asynchronous signals blocked, and a pthread created from one inherits that
 * mask, so the mask is cleared whenever a host thread starts running guest
 * code.  Guest sigaction() is also mirrored onto the host for plain
 * asynchronous signals, because the HOST kernel decides what SIGPIPE does to
 * the process and its default is to kill it silently: wineserver ignores
 * SIGPIPE and relies on EPIPE, and without the mirror the whole server
 * vanished the first time a client died with a reply in flight.
 *
 * The host handler only marks the signal pending on the thread's cpu, and the
 * run loops deliver it between two steps, where the guest state is all in the
 * cpu, as well as after a system call.  Until 2026-10-14 only system calls and
 * bridged calls delivered: a thread spinning in a loop got one or two of 130
 * SIGALRMs, and under Wine the SuspendThread that Mono's collector sends a busy
 * thread waited for the loop to end.  A thread in translated code reaches the
 * run loop only when its blocks exit to it, so the handler also has the JIT
 * stop the loop the thread is in (ocerz_jit_signal_stop), and the dispatch stub
 * returns to the run loop while a signal the thread does not block is pending.
 * The dynamic test loop_signal pins it; OCERZ_NO_SIGNAL_STOP=1 goes back.
 *
 * ---- faults ----
 * The fault handler is where most of the emulation's hard edges meet.  A first
 * touch of a lazily-slid shared-cache data page unpacks it and retries.  Any
 * other fault while the translator is reading guest bytes (a decode, or a
 * stored translation's dependency check) abandons that read, before anything
 * that would take the JIT lock the translator already holds.  A raw host
 * pointer the guest was handed inline (IOSurface's per-client page, mapped
 * into the task by the kernel) is aliased at its guest address and retried.
 * An alignment fault in translated code means an ordered access
 * crossed a 16-byte boundary: the one access is hot-patched into an
 * alignment-checked arm and re-executed.  A host-stack RAS overflow means the
 * CALL's shadow push hit the stack guard before anything of the CALL ran, so
 * the CALL is interpreted and the JIT frame abandoned.  A store into a page
 * armed read-only because code was translated out of it IS the
 * self-modifying-code notification: grant write, drop the stale translations,
 * retry.  A plain-form access to the emulated commpage marks the block for
 * guarded retranslation.
 *
 * None of that applies to a fault that arrives from inside a bridged call.  In
 * native mode a guest call into a system library runs the host's own arm64 code
 * on a guest thread, so a bad pointer the guest handed strcpy faults in Apple's
 * code with no guest instruction to blame: delivering it to the guest would
 * raise an access violation at whatever rip the crossing trapped from, and a
 * JIT recovery would reconstruct guest state from a host pc that was never in
 * the arena.  Neither is resumable in any case - the thread is several native
 * frames deep in code ocerz can neither continue nor unwind - so a crossing in
 * flight is looked for before anything attributes the fault, and the process
 * stops there naming the library, symbol and signature, and which side of the
 * guest boundary the fault address fell on, which is what separates a bad
 * argument from the guest from a marshalling bug in ocerz.
 *
 * It is looked for after the recoveries that resume the faulting instruction,
 * though, and that order is load-bearing rather than incidental.  A guest that
 * writes into a page it has already executed faults on the write protection
 * that guards a translation, and it makes no difference whether the store came
 * from translated code or from a bridged memcpy: the page is invalidated and
 * the faulting instruction runs again, which a native frame can do perfectly
 * well since nothing has to be reconstructed.  Checking for a crossing first
 * would turn every self-modifying guest in native mode into a crash report.
 *
 * One fault inside native code is not an error at all, and is checked before
 * everything else: the native Swift runtime calling a guest Swift class's
 * destroy function when a native release drops an object's last reference.
 * The jump into guest memory faults on the instruction fetch, and
 * ocerz_objcbridge_swift_destroy_fault recognizes the destroy function from the
 * object in x20; the handler then resumes the thread in
 * ocerz_objcbridge_swift_destroy, which runs the guest function and returns to
 * the native caller, as src/objcclass.c explains.
 *
 * What is not recognised is handed to the guest as an access violation at the
 * faulting instruction rather than killing the thread: killing it leaves every
 * lock it held taken forever, and a V8 background job died that way holding a
 * JitPage mutex with its LocalHeap still Running, after which the renderer's GC
 * safepoint waited on it until the end of time.  SIGILL/SIGTRAP/SIGSYS are
 * routed through the crash reporter too - a jump to a garbage code pointer used
 * to kill the process silently, with a macOS .ips file as the only trace.  A
 * fatal in 32-bit guest code takes the whole process down on purpose: it
 * usually lands on a WoW64 thread, and leaving the process half-alive wedges
 * the guest's parent, which waits for the child forever.  The report's first
 * line names ocerz's own load address, so a host program counter in it can be
 * handed to atos -l and read as a function in ocerz.
 *
 * ---- the unstick monitor ----
 * A guest thread parks in a blocking host wait whose wakeup was lost (waiter/
 * waker alias, kevent edge), and an EINTR shake always revived the session by
 * hand.  The monitor automates it: any cpu inside one blocking host call for
 * more than 800 ms is kicked with a host signal deliberately installed without
 * SA_RESTART.  Only waits whose callers already loop on a spurious return are
 * kicked; a cpu in a read, recvmsg, poll or fcntl lock sets block_nokick and is
 * left alone, because those never return EINTR on their own and apps rightly do
 * not expect it.  OCERZ_UNSTICK_ALL=1 kicks those too.  A native-mode ulock wait
 * (bridge.c) sets block_sigonly instead: it is kicked only once a guest signal
 * is pending for it.  Any blocked cpu with a guest signal pending for 50 ms is
 * kicked, read and recvmsg included: that is a signal that landed between the
 * guest's last check and the kernel wait (or whose host handler restarted it),
 * and the EINTR lets its handler run; a call the handler asked to restart
 * (SA_RESTART) is made again rather than returning it (syscall.c).  A SIGUSR1
 * into a thread parked in read(), as wineserver suspends one, was lost about
 * once in thirty runs of tests/dynamic/thread_signal.c.  The same no-op handler
 * doubles as a context-synchronization event, so a thread spinning in JIT code
 * observes the stop-site patches made by ocerz_jit_request_stop.
 *
 * ---- diagnostics ----
 * SIGINFO is always armed and dumps every guest thread - host tid, rip/rsp, the
 * syscall it is blocked in, and its Windows-side stack - so a hung Wine process
 * can be inspected without attaching a debugger.  Reading that stack means
 * knowing where Wine keeps things: the TEB is in pthread TSD slot 6 with
 * NtTib.Self pointing back at it (the old test read it from rsp&~0xffff, which
 * is only true near the start of a thread and mid-stack mistook a real Windows
 * thread for a host worker), and the PE caller's registers sit in the syscall
 * frame at TEB+0x378 because Wine runs unix-side code on a separate stack.  A
 * Wine that switches gs between the TSD and the TEB itself leaves slot 6 empty,
 * so the TEB ocerz saw it install is used instead.  Each cpu also records its
 * host thread's TSD base, which is how a host thread_info answer is mapped back
 * to the guest thread it describes, and the asynchronous-signal handler records
 * a signal on the cpu of the thread that received it (see syscall.c).
 * OCERZ_WINEFAULTLOG prints the faulting thread's first TSD slots next to its
 * TEB, which tells a missing TEB from a wrong gs.
 * OCERZ_PORTDUMP names the conversation behind a lost-wakeup wedge; the
 * OCERZ_BTRACE freeze latch stops every block-entry ring once a cpu has entered
 * no guest block for 5 s while others keep running, which is the only
 * instrument that can see control flow that never leaves the code arena; and
 * OCERZ_PEEK answers the first question worth asking when a guest assertion
 * fires on a constant - was this global already wrong before the guest ran.
 * Backtraces deliberately include the callee-saved registers: "a register the
 * ABI says survives a call did not" is a whole class of emulation bug.
 * OCERZ_HOSTSIG_PROBE adds each thread's real host signal mask and pending set,
 * read by a SIGPROF handler on that thread, and the last 512 host signals the
 * process received with the thread and cpu each was recorded on; that is what
 * tells a signal that was blocked or went to the wrong thread from one that
 * arrived where it should and was lost afterwards.
 *
 * OCERZ_GUESTPROF=<usec> starts a sampler thread with the first registered
 * cpu.  At a jittered interval around that it suspends each guest thread the
 * kernel reports running, reads its host pc, and attributes to that place the
 * CPU time the thread used since the sampler last looked at it, not a count of
 * one: a thread that sleeps a millisecond at a time wakes on the same timer
 * ticks as the sampler, and counting samples billed winedevice's SDL poller
 * 39% of a core while it used 4.7%.  A pc inside a translated block counts
 * against that block's guest rip, anything else against the cpu's current
 * guest rip with the host symbol beside it and, when the thread is inside
 * ocerz_jit_exec_one, the form of the instruction being interpreted - opcode,
 * operand kinds, operand size and immediate, or the number of a syscall.  Every OCERZ_GUESTPROF_PERIOD seconds (10 by default)
 * it prints the translator's counts for the period (blocks translated, blocks
 * live, retirements, branch flips and the time spent translating), the images
 * the CPU went to - an unnamed one, which is Windows code under Wine, bucketed
 * by its 16 MB region - the hottest rips with their image, the hottest host
 * symbols and the hottest interpreted forms, then starts counting again.  A
 * process that ends before a period does reports what was counted at exit - an
 * atexit handler covers the host main thread, and the exit syscall reports
 * first on any other thread, because it leaves with _exit - which is what shows
 * where a Wine program's half second of startup goes.  The forms are
 * what found the Wine-only gaps: Steam's webhelper interpreted pinsrw from
 * memory for 15% of its samples because the emitter had no path for a memory
 * operand in the low shadow window.  OCERZ_GUESTPROF_HOT=1 samples, in each
 * period, only the thread that used the most CPU in the one before, and says
 * which: a game's frame rate follows its main thread, and the process-wide
 * figures mix that thread with the render thread and every worker.  The
 * sampler keeps the cpu registry locked while it samples: a thread that exits
 * frees its cpu, and reading a sampled thread's rip after letting go of the
 * registry crashed R.E.P.O.'s process.
 *
 * ---- threads and fork ----
 * The thread that runs this loop is a guest CPU like any other - for a dynamic
 * binary it is where main() itself runs - so it registers in the cpu registry;
 * without that, SIGINFO reported cpus=0 for a process whose main thread was
 * wedged.  Its FPCR is set from the guest's MXCSR rounding mode before any JIT
 * SSE op runs, because a worker inherits the host default.  The host mask is
 * cleared before sigsetjmp captures it, since every fault recovery siglongjmps
 * back and restores whatever was saved.  The same jump brings back a slow-path
 * call that returns after the JIT arena was flushed under it
 * (ocerz_vm_jit_escape), carrying the call's result into the loop as if the
 * step had returned it, and both this loop and ocerz_vm_call put the thread's
 * count of translated frames back to what it was at their recovery point,
 * since a jump skips the decrements.  A fork child drops the inherited
 * MAP_JIT arena: its pages read fine but executing them raises SIGBUS.
 *
 * ---- calling into guest code ----
 * ocerz_vm_call runs guest code to completion from C: libSystem's initializer
 * and every other one, +load methods, the callbacks objc registers with dyld,
 * and main.  It runs a copy of the thread's current cpu, so a register it does
 * not place keeps the caller's value, and it is done when the guest returns to
 * the sentinel address it was handed as its return address.  The copy records
 * the host pthread, port and thread id and starts with none of the suspend
 * state of the cpu it was copied from, and the outer cpu's port is hidden until
 * the call returns, because JavaScriptCore's collector finds a thread by its
 * port and the main thread used to answer with port 0.  The copy registers in
 * the cpu registry, the host mask is cleared, and the call installs its own
 * recovery point.  On the way out it unregisters, gives the outer cpu its port
 * back, and puts back the thread's previous recovery point and previous cpu, so
 * calls nest to any depth: guest code inside a native callback can call a
 * bridged function that calls another guest callback, and each level unwinds to
 * the state the level above it left.
 *
 * While the copy runs it is the thread's current cpu, so a host signal that
 * arrives meanwhile is recorded on the copy.  The copy therefore takes the
 * outer cpu's pending signals when it starts and hands back whatever it did not
 * deliver when it ends, with its signal counts; dropping the copy used to drop
 * those signals with it.  Code that saves a whole cpu around host work that runs
 * guest code - the dyld API's dlopen paths - puts it back with
 * ocerz_cpu_restore_saved rather than a struct copy, because a copy also rolls
 * back what the host signal handler and other threads wrote in the meantime.
 * That lost a wineserver suspend: Chromium's stack sampler suspends Steam's CEF
 * browser main thread every 100 ms, a SIGUSR1 that landed during a dlopen was
 * erased, the thread never reported its context, the sampler waited in
 * NtGetContextThread for good, and the server, which still counted the main
 * thread as suspended, never woke it for its own finished I/O (2026-10-02).
 * The restore keeps the live pending set and signal counts, terminate,
 * interrupt and suspend requests and the syscall ring, with host signals
 * blocked across the copy so none lands halfway through it.
 *
 * ocerz_vm_call_abi is the same call with the whole System V placement, for
 * native code calling a guest function, as native qsort calls a guest
 * comparator.  Integer arguments go in RDI..R9, floating-point ones in the low
 * half of XMM0..XMM7 with the high half zeroed, and stacked ones in an area
 * built below the stack top, so that at entry [RSP] is the sentinel, [RSP+8] is
 * the first stacked argument, and RSP is 8 modulo 16 as it is after a caller's
 * call.  It hands back RAX, RDX, XMM0 and XMM1, since only the callee's
 * signature says which carry the result, and reports whether the guest actually
 * returned or the process began exiting under it.  With nothing stacked that
 * frame is exactly the one ocerz_vm_call has always built, which is why both
 * are thin wrappers around one core rather than two copies of it: several of
 * the steps above are there because a real program broke without them, and a
 * second copy would be one fix behind the first the next time that happens.
 * ocerz_vm_call_swift_context is the third wrapper, for the one Swift
 * convention native code reaches guest code through: a heap object's destroy
 * function takes the object in the context register, which is R13 on x86-64,
 * and nothing else (src/objcclass.c).
 *
 * OCERZ_ICAP and OCERZ_PROFILE are read once, like the knobs beside them.  An
 * initializer enters guest code once, but a callback enters it once per
 * comparison, and a sort of a few thousand elements made tens of thousands of
 * entries that each called getenv twice.
 *
 * ---- attaching a native thread ----
 * In native mode a guest function pointer is called on threads ocerz never
 * started: libdispatch's workers, the thread a native pthread_create made for a
 * guest start routine, a framework's own run loop thread.  Such a thread cannot
 * enter guest code as it stands.  A guest call runs a copy of the thread's
 * current cpu on the guest stack that cpu points at, and this thread has neither,
 * while borrowing the main thread's cpu would put two threads' frames on one
 * guest stack and hand both the same gs.  ocerz_thread_attach gives it a
 * personality of its own the first time and the same one on every call after: a
 * cpu in the state the main thread's starts in, a 2 MB guest region holding its
 * stack and its thread block, and a place in the cpu registry, so a guest
 * thread_suspend, the unstick monitor and SIGINFO see it as they see any guest
 * thread.  All of it is allocated then, so a callback made once per comparison
 * allocates nothing.
 *
 * The thread block is ocerz's own layout, not x86 libpthread's.  In native mode
 * there is no x86 libpthread in the process: the guest's pthread calls are
 * bridged to the host's, which keeps its thread state in arm64 structures, so
 * nothing will ever read a pointer cookie or a TSD slot past gs, and writing them
 * would only invent state for a library that is not there.  What is kept is what
 * the main thread already gets from dyld.c: the word at gs points back at the
 * start of the block that holds it, and the host thread id sits just below gs,
 * so ocerz's own dumps and a guest reading its thread pointer off gs find every
 * thread shaped alike.  The stack is the rest of the region, below the block, and
 * RSP starts at its top on a 16-byte boundary.
 *
 * Every attach retires plain memory mode before its cpu runs a guest instruction,
 * exactly as starting a guest thread does in cache mode, and only the first one
 * finds anything to retire.  Plain forms are correct only while one thread
 * observes guest memory, and a native thread running a guest callback is a second
 * observer the JIT was never told about; missing it crashes nothing, it leaves two
 * threads racing on guest memory through code translated for one.
 *
 * ocerz_thread_detach removes a personality attach created and nothing else; on
 * the main thread, or on a thread ocerz started itself, it does nothing at all.
 * Those cpus belong to the VM or to the worker running their loop, and are not
 * attach's to unmap or free - freeing one would pull a cpu out from under a run
 * loop still using it.  Nor does it act while guest code runs on the thread.  A
 * guest call makes the thread's current cpu its own local copy until it returns,
 * so the attached cpu is current exactly when no call is in flight; a detach that
 * finds anything else current was made from inside a callback, is refused by
 * name, and leaves the personality attached rather than freeing a cpu in use.
 *
 * Teardown at thread exit is a pthread key destructor, and it trusts only its
 * argument.  A thread's __thread storage is freed by a key dyld created when the
 * image loaded, and keys are destroyed in creation order, so by the time ocerz's
 * later key runs, this file's thread variables read back as zero from a fresh
 * block (checked with a standalone probe, 2026-09-16).  So the key's value is the
 * record: attach looks there before building a second personality for a thread
 * whose thread storage is already gone, as when a guest destructor is called back
 * during the same exit, and teardown unregisters every cpu the dying thread
 * registered, not only the attached one, because a thread that leaves through
 * pthread_exit from inside a callback leaves the call's local copy registered with
 * nothing left to unregister it.  Teardown also frees the thread's thread-local
 * variable blocks, and the table behind gs that holds them, before the region that
 * table's slot sits in is unmapped: the slot is the only record of them, so a
 * program that starts and ends threads over and over would otherwise leave a block
 * per image behind every one.
 *
 * The sentinel return address is a page of int3 bytes at 0x500000000 when that
 * address is free, and 0xdeadca11, which nothing maps, when it is not.  The page
 * is asked for with the address as a hint and never with MAP_FIXED.  MAP_FIXED
 * replaces whatever is already there without a word, and in roughly one dynamic
 * run in five the host's own allocator had already put something at that
 * address, so the fill wrote breakpoint bytes over live ocerz memory.  Most of
 * the time the damage was silent.  When it landed on the JIT's block hash
 * chains, a later lookup followed a pointer of 0xcccccccccccccccc, faulted
 * inside the translator while it held the JIT lock, and the wild-fault path left
 * with the lock still held, so the thread then waited on itself forever.  In a
 * Wine process whose low-shadow block took 0x500000000 as its base, the same
 * fill turned guest address zero into a readable page and a guest null
 * dereference into a read of 0xcc.
 *
 * The choice between the two is made once for the process, under pthread_once.
 * It used to be a lazily set static, and two native callback threads making
 * their first guest call together could each see it unset: the first mapped
 * the page and chose 0x500000000, the second found that address taken and
 * chose 0xdeadca11, and whichever wrote last decided what every call compared
 * against.  A call that had pushed the other address as its return address then
 * never saw its guest return, and ran on into int3 bytes at 0x500000000 or into
 * the unmapped 0xdeadca11, a few times in a hundred runs of dispatch_apply_f
 * under the interpreter.
 */
#include "ocerz/vm.h"
#include "ocerz/dyld.h"
#include "ocerz/fex.h"
#include "ocerz/interp.h"
#include "ocerz/jit.h"
#include "ocerz/leaf.h"
#include "ocerz/mode.h"
#include "ocerz/flags.h"
#include "ocerz/mem.h"
#include "ocerz/cache.h"
#include "ocerz/syscall.h"
#include "ocerz/dyldapi.h"
#include "ocerz/abi.h"
#include "ocerz/bridge.h"
#include "ocerz/objcbridge.h"
#include "ocerz/m32.h"

#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <setjmp.h>
#include <unistd.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <sched.h>
#include <errno.h>
#include <time.h>
#include <sys/sysctl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <malloc/malloc.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>

#define OCERZ_CALL_SENTINEL 0x00000000deadca11ull
#define ENV_SET(name) ({ static int set_ = -1; if (set_ < 0) set_ = getenv(name) != NULL; set_; })

static OcerzVM *g_vm;
static __thread OcerzCPU *g_cur_cpu;
__thread const char *ocerz_internal_thread;

#define OCERZ_MAX_CPUS 512
static uint64_t g_image_slide;
static OcerzCPU *g_cpus[OCERZ_MAX_CPUS];
static pthread_t g_cpu_threads[OCERZ_MAX_CPUS];
static int g_cpus_n;
static pthread_mutex_t g_cpus_lock = PTHREAD_MUTEX_INITIALIZER;
static void guestprof_start(OcerzVM *vm);
static void tier_start(OcerzVM *vm);
uint64_t ocerz_exc_trap_rip;
uint64_t ocerz_cxa_throw_rip;
static volatile int g_btrace_req;
static int g_btrace_on = -1;
static OcerzCPU *g_fork_surviving_cpu;
static int g_unstick_started;

static void ocerz_cpu_register(OcerzCPU *cpu)
{
    cpu->slow_op = 0;
    if (g_btrace_on < 0) g_btrace_on = getenv("OCERZ_BTRACE") ? 1 : 0;
    if (!cpu->btrace && g_btrace_on > 0) {
        unsigned n = 1u << 16;
        cpu->btrace = (uint64_t *)calloc(n, sizeof(uint64_t));
        if (cpu->btrace) {
            cpu->btrace_n = 0;
            __atomic_store_n(&cpu->btrace_mask, n - 1, __ATOMIC_RELEASE);
        }
    }
    pthread_mutex_lock(&g_cpus_lock);
    for (int i = 0; i < g_cpus_n; i++)
        if (g_cpus[i] == cpu) {

            static _Atomic unsigned dups;
            if (getenv("OCERZ_CPUREG_LOG"))
                fprintf(stderr, "ocerz: CPUREG dup #%u cpu=%p (would have dangled)\n",
                        ++dups, (void *)cpu);
            pthread_mutex_unlock(&g_cpus_lock);
            return;
        }
    if (g_cpus_n < OCERZ_MAX_CPUS) {
        g_cpus[g_cpus_n] = cpu;
        g_cpu_threads[g_cpus_n] = pthread_self();
        g_cpus_n++;
    }

    pthread_mutex_unlock(&g_cpus_lock);
    guestprof_start(cpu->vm);
    tier_start(cpu->vm);
}

#define GP_SLOTS (1u << 16)
static uint64_t g_gp_key[GP_SLOTS];
static uint32_t g_gp_cnt[GP_SLOTS];
static uint64_t g_gh_key[GP_SLOTS];
static uint32_t g_gh_cnt[GP_SLOTS];
static uint64_t g_gp_samples, g_gp_jit;
static uint64_t g_gf_key[GP_SLOTS];
static uint32_t g_gf_cnt[GP_SLOTS];
static uint64_t g_go_key[GP_SLOTS];
static uint32_t g_go_cnt[GP_SLOTS];

static void gp_bump(uint64_t *keys, uint32_t *cnts, uint64_t key, uint32_t w)
{
    uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 48) & (GP_SLOTS - 1);
    for (uint32_t probe = 0; probe < GP_SLOTS; probe++, h = (h + 1) & (GP_SLOTS - 1)) {
        if (keys[h] == key) {
            cnts[h] += w;
            return;
        }
        if (!keys[h]) {
            keys[h] = key;
            cnts[h] = w;
            return;
        }
    }
}

typedef struct { uint64_t key; uint32_t cnt; } GpTop;

static int gp_top(const uint64_t *keys, const uint32_t *cnts, GpTop *top, int want)
{
    int n = 0;
    for (uint32_t i = 0; i < GP_SLOTS; i++) {
        if (!keys[i])
            continue;
        int at = n < want ? n : want;
        while (at > 0 && top[at - 1].cnt < cnts[i])
            at--;
        if (at >= want)
            continue;
        int last = n < want ? n : want - 1;
        for (int k = last; k > at; k--)
            top[k] = top[k - 1];
        top[at].key = keys[i];
        top[at].cnt = cnts[i];
        if (n < want)
            n++;
    }
    return n;
}

static OcerzVM *g_gp_vm;
static pthread_mutex_t g_gp_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_gp_start;

static void gp_report(double secs)
{
    uint64_t total = g_gp_samples ? g_gp_samples : 1;
    fprintf(stderr, "ocerz: GUESTPROF[%d] %.0fs cpu_ms=%llu translated=%.1f%% runtime=%.1f%%\n",
            (int)getpid(), secs, (unsigned long long)(g_gp_samples / 1000),
            100.0 * (double)g_gp_jit / (double)total,
            100.0 * (double)(g_gp_samples - g_gp_jit) / (double)total);
    {
        static uint64_t last_tr, last_ret, last_flip, last_ns, last_rns;
        uint64_t tr, live, ret, flip;
        ocerz_jit_prof_stats(g_gp_vm, &tr, &live, &ret, &flip);
        uint64_t ns = __atomic_load_n(&ocerz_jit_xlat_ns, __ATOMIC_RELAXED);
        uint64_t rns = __atomic_load_n(&ocerz_jit_retire_ns, __ATOMIC_RELAXED);
        fprintf(stderr, "ocerz: GUESTPROF[%d]   jit translated=%llu live=%llu retires=%llu flips=%llu xlat_ms=%llu retire_ms=%llu\n",
                (int)getpid(), (unsigned long long)(tr - last_tr), (unsigned long long)live,
                (unsigned long long)(ret - last_ret), (unsigned long long)(flip - last_flip),
                (unsigned long long)((ns - last_ns) / 1000000),
                (unsigned long long)((rns - last_rns) / 1000000));
        last_tr = tr; last_ret = ret; last_flip = flip; last_ns = ns; last_rns = rns;
    }
    static GpTop top[40];
    int n = gp_top(g_gp_key, g_gp_cnt, top, 40);
    for (int i = 0; i < n; i++) {
        uint64_t rip = top[i].key & ~(1ull << 63), base = 0;
        const char *img = ocerz_dyld_name_for_addr(rip, &base);
        const char *leaf = img ? strrchr(img, '/') : NULL;
        fprintf(stderr, "ocerz: GUESTPROF[%d]   %5.1f%% %s rip=%#llx %s+%#llx\n", (int)getpid(),
                100.0 * top[i].cnt / (double)total, (top[i].key >> 63) ? "rt " : "jit",
                (unsigned long long)rip, leaf ? leaf + 1 : (img ? img : "?"),
                (unsigned long long)(rip - base));
    }
    {
        static struct { const char *img; uint64_t lo; uint32_t jit, rt; } agg_img[48];
        int ni = 0;
        for (uint32_t i = 0; i < GP_SLOTS; i++) {
            if (!g_gp_key[i])
                continue;
            uint64_t rip = g_gp_key[i] & ~(1ull << 63), base = 0;
            const char *img = ocerz_dyld_name_for_addr(rip, &base);
            const char *leaf = img ? strrchr(img, '/') : NULL;
            img = leaf ? leaf + 1 : img;
            uint64_t lo = img ? 0 : rip >> 24;
            int k = 0;
            while (k < ni && !(agg_img[k].lo == lo && (img ? agg_img[k].img && strcmp(agg_img[k].img, img) == 0 : !agg_img[k].img)))
                k++;
            if (k == ni) {
                if (ni == 48)
                    continue;
                agg_img[ni].img = img;
                agg_img[ni].lo = lo;
                agg_img[ni].jit = agg_img[ni].rt = 0;
                ni++;
            }
            if (g_gp_key[i] >> 63) agg_img[k].rt += g_gp_cnt[i]; else agg_img[k].jit += g_gp_cnt[i];
        }
        for (int i = 0; i < ni && i < 12; i++) {
            int best = i;
            for (int k = i + 1; k < ni; k++)
                if (agg_img[k].jit + agg_img[k].rt > agg_img[best].jit + agg_img[best].rt)
                    best = k;
            if (best != i) {
                __typeof__(agg_img[0]) t = agg_img[i];
                agg_img[i] = agg_img[best];
                agg_img[best] = t;
            }
            char anon[32];
            if (!agg_img[i].img)
                snprintf(anon, sizeof anon, "?%#llx", (unsigned long long)(agg_img[i].lo << 24));
            fprintf(stderr, "ocerz: GUESTPROF[%d]   image %5.1f%% jit %5.1f%% rt %s\n", (int)getpid(),
                    100.0 * agg_img[i].jit / (double)total, 100.0 * agg_img[i].rt / (double)total,
                    agg_img[i].img ? agg_img[i].img : anon);
        }
    }
    static GpTop host[64];
    int hn = gp_top(g_gh_key, g_gh_cnt, host, 64);
    static struct { const void *sym; const char *name; uint32_t cnt; } agg[64];
    int an = 0;
    for (int i = 0; i < hn; i++) {
        Dl_info di;
        const void *sym = NULL;
        const char *name = "?";
        if (dladdr((const void *)(uintptr_t)host[i].key, &di) && di.dli_sname) {
            sym = di.dli_saddr;
            name = di.dli_sname;
        }
        int k = 0;
        while (k < an && agg[k].sym != sym)
            k++;
        if (k == an) {
            agg[an].sym = sym;
            agg[an].name = name;
            agg[an].cnt = 0;
            an++;
        }
        agg[k].cnt += host[i].cnt;
    }
    for (int i = 0; i < an && i < 30; i++) {
        int best = i;
        for (int k = i + 1; k < an; k++)
            if (agg[k].cnt > agg[best].cnt)
                best = k;
        if (best != i) {
            __typeof__(agg[0]) t = agg[i];
            agg[i] = agg[best];
            agg[best] = t;
        }
        fprintf(stderr, "ocerz: GUESTPROF[%d]   host %5.1f%% %s\n", (int)getpid(),
                100.0 * agg[i].cnt / (double)total, agg[i].name);
    }
    static GpTop form[16];
    int fn = gp_top(g_gf_key, g_gf_cnt, form, 16);
    for (int i = 0; i < fn; i++) {
        uint64_t f = form[i].key;
        static const char kc[8] = { '-', 'r', 'x', 's', 'm', 'i', 'M', '?' };
        char imm[8] = "";
        if ((f & 0xffff) == OCERZ_OP_SYSCALL) {
            fprintf(stderr, "ocerz: GUESTPROF[%d]   interp %5.1f%% syscall %#llx\n", (int)getpid(),
                    100.0 * form[i].cnt / (double)total, (unsigned long long)(f >> 32));
            continue;
        }
        if (f >> 48 & 1)
            snprintf(imm, sizeof imm, " %#x", (unsigned)(f >> 40 & 0xff));
        fprintf(stderr, "ocerz: GUESTPROF[%d]   interp %5.1f%% %s%s %c%c%c/%u%s\n", (int)getpid(),
                100.0 * form[i].cnt / (double)total, (f >> 16 & 1) ? "v" : "",
                ocerz_op_name((unsigned)(f & 0xffff)), kc[f >> 18 & 7], kc[f >> 21 & 7],
                kc[f >> 24 & 7], (unsigned)(f >> 32 & 0xff), imm);
    }
    {
        /* translated time by x86 operation and operand place, then by host word within the costliest ones */
        static const char *place[4] = { "", " [abs]", " [stack]", " [reg]" };
        static uint64_t ok[4096];
        static uint32_t oc[4096];
        memset(ok, 0, sizeof ok);
        memset(oc, 0, sizeof oc);
        uint64_t in_blocks = 0;
        for (uint32_t i = 0; i < GP_SLOTS; i++) {
            if (!g_go_key[i])
                continue;
            in_blocks += g_go_cnt[i];
            uint64_t k = g_go_key[i] >> 41 & 1 ? 0xfffff : (g_go_key[i] & 0xffff) | (g_go_key[i] >> 32 & 3) << 16;
            uint32_t h = (uint32_t)(k * 2654435761u) & 4095;
            while (ok[h] && ok[h] != k + 1)
                h = (h + 1) & 4095;
            ok[h] = k + 1;
            oc[h] += g_go_cnt[i];
        }
        for (int rank = 0; rank < 26 && in_blocks; rank++) {
            int best = -1;
            for (int h = 0; h < 4096; h++)
                if (ok[h] && (best < 0 || oc[h] > oc[best]))
                    best = h;
            if (best < 0 || !oc[best])
                break;
            uint64_t k = ok[best] - 1;
            char words[200] = "";
            int at = 0;
            for (int pass = 0; pass < 5 && k != 0xfffff; pass++) {
                uint32_t top = 0, top_word = 0, slot = 0;
                for (uint32_t i = 0; i < GP_SLOTS; i++)
                    if (g_go_key[i] && !(g_go_key[i] >> 41 & 1) &&
                        ((g_go_key[i] & 0xffff) | (g_go_key[i] >> 32 & 3) << 16) == k && g_go_cnt[i] > top) {
                        top = g_go_cnt[i];
                        top_word = (uint32_t)(g_go_key[i] >> 16 & 0xff);
                        slot = i;
                    }
                if (!top)
                    break;
                at += snprintf(words + at, sizeof words - (size_t)at, " +%u:%.1f%%", top_word,
                               100.0 * top / (double)total);
                g_go_cnt[slot] = 0;
            }
            fprintf(stderr, "ocerz: GUESTPROF[%d]   op %5.1f%% %s%s  words%s\n", (int)getpid(),
                    100.0 * oc[best] / (double)total,
                    k == 0xfffff ? "(block entry)" : ocerz_op_name((unsigned)(k & 0xffff)),
                    k == 0xfffff ? "" : place[k >> 16 & 3], words);
            oc[best] = 0;
        }
    }
    memset(g_go_key, 0, sizeof g_go_key);
    memset(g_go_cnt, 0, sizeof g_go_cnt);
    memset(g_gf_key, 0, sizeof g_gf_key);
    memset(g_gf_cnt, 0, sizeof g_gf_cnt);
    memset(g_gp_key, 0, sizeof g_gp_key);
    memset(g_gp_cnt, 0, sizeof g_gp_cnt);
    memset(g_gh_key, 0, sizeof g_gh_key);
    memset(g_gh_cnt, 0, sizeof g_gh_cnt);
    g_gp_samples = g_gp_jit = 0;
}

static void *guestprof_thread(void *arg)
{
    OcerzVM *vm = (OcerzVM *)arg;
    const char *iv = getenv("OCERZ_GUESTPROF");
    const char *pv = getenv("OCERZ_GUESTPROF_PERIOD");
    useconds_t us = (useconds_t)(iv ? strtoul(iv, NULL, 0) : 1000);
    if (us < 100)
        us = 1000;
    uint64_t period = (pv ? strtoull(pv, NULL, 0) : 10) * 1000000000ull;
    uint64_t start = g_gp_start, next = start + period;
    static struct { mach_port_t port; uint64_t cpu_us, period_us; } seen[256];
    int hot_only = getenv("OCERZ_GUESTPROF_HOT") != NULL;
    mach_port_t hot = MACH_PORT_NULL;
    uint64_t pstart = start;
    uint64_t seed = start | 1;
    for (;;) {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        usleep(us / 2 + (useconds_t)(seed % us));
        mach_port_t ports[OCERZ_MAX_CPUS];
        OcerzCPU *cpus[OCERZ_MAX_CPUS];
        int n = 0;
        pthread_mutex_lock(&g_cpus_lock);
        for (int i = 0; i < g_cpus_n; i++) {
            ports[n] = pthread_mach_thread_np(g_cpu_threads[i]);
            cpus[n] = g_cpus[i];
            n++;
        }
        pthread_mutex_lock(&g_gp_lock);
        for (int i = 0; i < n; i++) {
            thread_basic_info_data_t bi;
            mach_msg_type_number_t bc = THREAD_BASIC_INFO_COUNT;
            if (thread_info(ports[i], THREAD_BASIC_INFO, (thread_info_t)&bi, &bc) != KERN_SUCCESS)
                continue;
            uint64_t cpu_us = (uint64_t)(bi.user_time.seconds + bi.system_time.seconds) * 1000000u +
                              (uint64_t)(bi.user_time.microseconds + bi.system_time.microseconds);
            unsigned slot = (ports[i] * 2654435761u) & 255;
            while (seen[slot].port && seen[slot].port != ports[i])
                slot = (slot + 1) & 255;
            uint64_t prev = seen[slot].port ? seen[slot].cpu_us : cpu_us;
            seen[slot].port = ports[i];
            seen[slot].cpu_us = cpu_us;
            if (cpu_us > prev)
                seen[slot].period_us += cpu_us - prev;
            if (bi.run_state != TH_STATE_RUNNING || cpu_us <= prev)
                continue;
            if (hot_only && ports[i] != hot)
                continue;
            uint64_t w64 = cpu_us - prev;
            uint32_t w = (uint32_t)(w64 > 4ull * us ? 4ull * us : w64);
            if (thread_suspend(ports[i]) != KERN_SUCCESS)
                continue;
            arm_thread_state64_t st;
            mach_msg_type_number_t sc = ARM_THREAD_STATE64_COUNT;
            kern_return_t kr = thread_get_state(ports[i], ARM_THREAD_STATE64, (thread_state_t)&st, &sc);
            uint64_t grip = cpus[i]->rip;
            uint64_t sop = cpus[i]->slow_op;
            thread_resume(ports[i]);
            if (kr != KERN_SUCCESS)
                continue;
            const void *pc = (const void *)(uintptr_t)arm_thread_state64_get_pc(st);
            OcerzJitFaultInfo fi;
            g_gp_samples += w;
            if (ocerz_jit_pc_in_arena(vm, pc) && ocerz_jit_fault_info(vm, pc, &fi)) {
                g_gp_jit += w;
                gp_bump(g_gp_key, g_gp_cnt, fi.block_rip ? fi.block_rip : 1, w);
                unsigned op = 0, word = 0, mem = 0;
                if (ocerz_jit_prof_op(vm, pc, &op, &word, &mem))
                    gp_bump(g_go_key, g_go_cnt, (1ull << 40) | ((uint64_t)mem << 32) | ((uint64_t)word << 16) | op, w);
                else
                    gp_bump(g_go_key, g_go_cnt, 1ull << 41, w);
            } else {
                gp_bump(g_gp_key, g_gp_cnt, (grip ? grip : 1) | (1ull << 63), w);
                gp_bump(g_gh_key, g_gh_cnt, (uint64_t)(uintptr_t)pc, w);
                if (sop & 0xffff)
                    gp_bump(g_gf_key, g_gf_cnt, sop, w);
            }
        }
        pthread_mutex_unlock(&g_cpus_lock);
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (now >= next) {
            if (hot_only) {
                uint64_t best = 0;
                for (int k = 0; k < 256; k++) {
                    if (seen[k].port && seen[k].period_us > best) {
                        best = seen[k].period_us;
                        hot = seen[k].port;
                    }
                    seen[k].period_us = 0;
                }
                fprintf(stderr, "ocerz: GUESTPROF[%d] next period samples only thread %#x (%.0f%% of a core)\n",
                        (int)getpid(), (unsigned)hot, 100.0 * (double)best / ((double)(now - pstart) / 1000.0 + 1));
            }
            gp_report((double)(now - start) / 1e9);
            next = now + period;
            pstart = now;
        }
        pthread_mutex_unlock(&g_gp_lock);
    }
    return NULL;
}

void ocerz_guestprof_final(void);
static void guestprof_atexit(void)
{
    ocerz_guestprof_final();
}
void ocerz_guestprof_final(void)
{
    if (!g_gp_vm)
        return;
    pthread_mutex_lock(&g_gp_lock);
    if (g_gp_samples)
        gp_report((double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - g_gp_start) / 1e9);
    pthread_mutex_unlock(&g_gp_lock);
}

static void guestprof_start(OcerzVM *vm)
{
    static int started;
    if (started || !vm || !ENV_SET("OCERZ_GUESTPROF"))
        return;
    started = 1;
    g_gp_vm = vm;
    g_gp_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    ocerz_jit_time_xlat = 1;
    atexit(guestprof_atexit);
    pthread_t t;
    if (pthread_create(&t, NULL, guestprof_thread, vm) == 0)
        pthread_detach(t);
}

/*
 * The second tier's eyes (src/jit.c, "two tiers").  Every TIER_USEC or so it
 * reads the host pc of each guest thread that has been busy and hands those
 * inside translated code to ocerz_jit_tier_feed, which lays a function out
 * again when a thread is found in its first translation.  Which threads are
 * busy is asked of the kernel once in TIER_SCAN rounds (thread_info for every
 * thread costs more than the samples), and only a thread that used a
 * fiftieth of a core since then is stopped for the few microseconds a
 * thread_get_state takes.  A sample is not free: the kernel takes the thread
 * off its core to read it, which cost that thread about 100 microseconds when
 * the thread was suspended for it, 5% of a kernel that ran half a second with
 * a sample every 2 ms; read without the suspension a sample every 500
 * microseconds costs the kernels nothing measurable.  The faster the samples,
 * the sooner a program with many warm functions has them laid out: every
 * 500 microseconds instead of 2 ms, a call tree of 8,191 functions ran 9% faster
 * over 40 million rounds and a benchmark of 8,191 functions linked as Wine's
 * loader 2.7% faster after 30 seconds, with half again as many functions laid
 * out by then.  So the pace
 * follows what the samples find, TIER_WINDOW of them at a time: an eighth or
 * more in first-tier code that can be laid out, every TIER_USEC; some, eight
 * times slower; none, thirty-two times, which is sixty samples a second.
 * A thread found outside translated
 * code eight times running, a renderer in the host's own libraries, is looked
 * at one round in sixteen.  And while no thread is busy at all it only asks
 * the kernel again, after 20 ms and then less and less often down to four
 * times a second, so that an idle process is not woken five hundred times a
 * second for nothing: it is on in every process (OCERZ_TIER=0 turns it off).
 * It keeps the cpu registry locked while it samples, as the guest profile
 * does, so a fork (ocerz_vm_atfork_prepare takes that lock) never finds a
 * thread stopped.  The child of a fork has no sampler; it gets one once it
 * has translated TIER_FORK_BLOCKS blocks of its own (ocerz_vm_tier_forked),
 * which a child that only goes on to exec does not.
 */
#define TIER_USEC 500
#define TIER_SCAN 64
#define TIER_PCS 8
#define TIER_WINDOW 16
#define TIER_IDLE_USEC 20000
#define TIER_IDLE_MAX_USEC 250000
#define TIER_FORK_BLOCKS 32
static void *tier_sampler_main(void *arg)
{
    OcerzVM *vm = (OcerzVM *)arg;
    pthread_setname_np("ocerz-tier");
    ocerz_internal_thread = "tier sampler";
    /* with no class of its own its 2 ms sleeps took 140 ms inside a game's process: timers of such a thread wait
       for others to fire with */
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    const char *iv = getenv("OCERZ_TIER_USEC");
    useconds_t base = (useconds_t)(iv ? strtoul(iv, NULL, 0) : TIER_USEC);
    if (base < 200)
        base = 200;
    /* a thread can have several cpus registered (a callback runs on one of its own): each thread is looked at once
       a round, or the second look finds no time used since the first and calls it idle */
    static struct { mach_port_t port; uint64_t cpu_us; unsigned round; uint8_t busy, out; } seen[256];
    memset(seen, 0, sizeof seen);           /* a fork's child starts it again: the parent's threads are not its own */
    uint64_t seed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) | 1, scan_at = 0;
    unsigned round = 0, slow = 1, idle_streak = 0;
    uint64_t fed = 0, cold = 0;
    const char *dv = getenv("OCERZ_TIER_DELAY"), *lv = getenv("OCERZ_TIER_LOG");
    int log = lv ? atoi(lv) : 0;
    uint64_t said_at = 0, said_groups = 0, rounds = 0, empty = 0, outside = 0, idle = 0;
    if (dv)
        sleep((unsigned)strtoul(dv, NULL, 0));
    const char *fv = getenv("OCERZ_TIER_START_FILE");   /* or held back until a file appears: a measured before and after */
    while (fv && access(fv, F_OK) != 0)
        usleep(200000);
    for (;;) {
        if (log) {
            uint64_t t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (t - said_at >= 1000000000ull) {
                uint64_t s[15];
                struct timeval tv;
                ocerz_jit_tier_stats(s);
                gettimeofday(&tv, NULL);
                if (s[0] != said_groups || !said_at)
                    fprintf(stderr, "ocerz: TIER[%d] t=%lld.%03d groups=%llu blocks=%llu samples=%llu first_tier=%llu "
                                    "waits=%llu every=%uus rounds=%llu empty=%llu outside=%llu idle=%llu locked=%llu "
                                    "whole=%llu guards=%llu hoists=%llu words=%llu x86=%llu orrs=%llu learned=%llu inexact=%llu marked=%llu\n", (int)getpid(), (long long)tv.tv_sec,
                            (int)(tv.tv_usec / 1000), (unsigned long long)s[0], (unsigned long long)s[1],
                            (unsigned long long)s[2], (unsigned long long)s[3], (unsigned long long)s[4],
                            (unsigned)(base * slow), (unsigned long long)rounds, (unsigned long long)empty,
                            (unsigned long long)outside, (unsigned long long)idle, (unsigned long long)s[5],
                            (unsigned long long)s[6], (unsigned long long)s[7], (unsigned long long)s[8],
                            (unsigned long long)s[9], (unsigned long long)s[10], (unsigned long long)s[11],
                            (unsigned long long)s[12], (unsigned long long)s[13], (unsigned long long)s[14]);
                said_groups = s[0];
                said_at = t;
            }
        }
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        if (ocerz_engine_run || m32_active || !vm->jit_enabled)
            return NULL;                    /* another engine, an i386 program, the interpreter: nothing to lay out */
        useconds_t us = base * slow;
        if (idle_streak) {
            us = TIER_IDLE_USEC << (idle_streak - 1 < 4 ? idle_streak - 1 : 4);
            if (us > TIER_IDLE_MAX_USEC)
                us = TIER_IDLE_MAX_USEC;
        }
        usleep(us / 2 + (useconds_t)(seed % us));
        rounds++;
        const void *pcs[TIER_PCS];
        int npc = 0, nbusy = 0;
        int scan = (++round % TIER_SCAN) == 1 || idle_streak;
        uint64_t now = scan ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
        pthread_mutex_lock(&g_cpus_lock);
        for (int i = 0; i < g_cpus_n && npc < TIER_PCS; i++) {
            if (!g_cpus[i] || g_cpus[i]->vm != vm)
                continue;
            mach_port_t port = pthread_mach_thread_np(g_cpu_threads[i]);
            unsigned slot = (port * 2654435761u) & 255;
            int probes = 0;
            while (seen[slot].port && seen[slot].port != port && probes++ < 256)
                slot = (slot + 1) & 255;
            if (seen[slot].port != port) {
                if (seen[slot].port)
                    continue;
                seen[slot].port = port;
                seen[slot].cpu_us = 0;
                seen[slot].busy = 1;
                seen[slot].out = 0;
                seen[slot].round = 0;
            }
            if (seen[slot].round == round)
                continue;
            seen[slot].round = round;
            if (scan) {
                thread_basic_info_data_t bi;
                mach_msg_type_number_t bc = THREAD_BASIC_INFO_COUNT;
                if (thread_info(port, THREAD_BASIC_INFO, (thread_info_t)&bi, &bc) != KERN_SUCCESS) {
                    seen[slot].busy = 0;
                    continue;
                }
                uint64_t cpu_us = (uint64_t)(bi.user_time.seconds + bi.system_time.seconds) * 1000000u +
                                  (uint64_t)(bi.user_time.microseconds + bi.system_time.microseconds);
                uint64_t wall_us = scan_at ? (now - scan_at) / 1000 : 0;
                seen[slot].busy = !wall_us || (cpu_us - seen[slot].cpu_us) * 50 >= wall_us;
                seen[slot].cpu_us = cpu_us;
            }
            if (!seen[slot].busy) {
                idle++;
                continue;
            }
            nbusy++;
            if (seen[slot].out >= 8 && ((round ^ slot) & 15))
                continue;
            /* the kernel stops the thread itself to read it and lets it go: no suspend and resume around it */
            arm_thread_state64_t st;
            mach_msg_type_number_t sc = ARM_THREAD_STATE64_COUNT;
            if (thread_get_state(port, ARM_THREAD_STATE64, (thread_state_t)&st, &sc) != KERN_SUCCESS)
                continue;
            const void *pc = (const void *)(uintptr_t)arm_thread_state64_get_pc(st);
            if (ocerz_jit_pc_in_arena(vm, pc)) {
                pcs[npc++] = pc;
                seen[slot].out = 0;
            } else {
                outside++;
                if (seen[slot].out < 255)
                    seen[slot].out++;
            }
        }
        pthread_mutex_unlock(&g_cpus_lock);
        if (nbusy)
            idle_streak = 0;
        else if (idle_streak < 255)
            idle_streak++;
        if (scan)
            scan_at = now;
        if (!npc)
            empty++;
        if (npc) {
            fed += (uint64_t)npc;
            cold += (uint64_t)ocerz_jit_tier_feed(vm, pcs, npc);
        }
        if (fed >= TIER_WINDOW) {
            slow = cold * 8 >= fed ? 1 : cold ? 8 : 32;
            fed = cold = 0;
        }
    }
    return NULL;
}

/* With OCERZ_TIER_LOG the counts are printed once more as the process ends: a program of a second ends between two
   of the sampler's own lines.  The exit system call comes here itself, since it leaves with _exit. */
static int g_tier_log;
void ocerz_tier_final(void)
{
    if (!g_tier_log)
        return;
    g_tier_log = 0;
    uint64_t s[15];
    ocerz_jit_tier_stats(s);
    fprintf(stderr, "ocerz: TIER[%d] end groups=%llu blocks=%llu samples=%llu first_tier=%llu waits=%llu whole=%llu "
                    "orrs=%llu learned=%llu inexact=%llu marked=%llu\n",
            (int)getpid(), (unsigned long long)s[0], (unsigned long long)s[1], (unsigned long long)s[2],
            (unsigned long long)s[3], (unsigned long long)s[4], (unsigned long long)s[6], (unsigned long long)s[11],
            (unsigned long long)s[12], (unsigned long long)s[13], (unsigned long long)s[14]);
}

static int g_tier_started;
int ocerz_tier_forked;      /* set in a fork's child, which has no sampler: ocerz_vm_tier_forked counts its translations */
static void tier_start(OcerzVM *vm)
{
    if (g_tier_started || ocerz_tier_forked || !vm || !vm->jit_enabled || ocerz_engine_run || m32_active ||
        !ocerz_jit_tier_on())
        return;
    g_tier_started = 1;
    if (getenv("OCERZ_TIER_LOG")) {
        static int at_exit;
        g_tier_log = 1;
        if (!at_exit)
            atexit(ocerz_tier_final);
        at_exit = 1;
        fprintf(stderr, "ocerz: TIER[%d] sampler started\n", (int)getpid());
    }
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_create(&t, &at, tier_sampler_main, vm);
    pthread_attr_destroy(&at);
}

/* The dispatcher calls this for every block a fork's child translates (src/jit.c, ocerz_jit_step): the child is given
   a sampler of its own once it has translated TIER_FORK_BLOCKS of them, so not when all it does is exec. */
void ocerz_vm_tier_forked(OcerzVM *vm)
{
    static int n;
    if (++n < TIER_FORK_BLOCKS)
        return;
    n = 0;
    ocerz_tier_forked = 0;
    g_tier_started = 0;
    tier_start(vm);
}

static void ocerz_cpu_unregister(OcerzCPU *cpu)
{
    pthread_mutex_lock(&g_cpus_lock);
    for (int i = 0; i < g_cpus_n; i++) {
        if (g_cpus[i] == cpu) {
            int last = --g_cpus_n;
            g_cpus[i] = g_cpus[last];
            g_cpu_threads[i] = g_cpu_threads[last];
            g_cpus[last] = NULL;
            i--;
        }
    }
    pthread_mutex_unlock(&g_cpus_lock);
}

static pthread_mutex_t g_susp_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_susp_cv = PTHREAD_COND_INITIALIZER;

static uint64_t host_tsd_self(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(v));
    return v & ~7ull;
}

static uint64_t cpu_guest_tsd(const OcerzCPU *c)
{
    if (ocerz_gs_is_teb_band(c->gs_base))
        return c->unix_gs_base;
    return c->gs_base;
}

uint64_t ocerz_vm_guest_tsd_for_host(uint64_t host_tsd)
{
    if (!host_tsd)
        return 0;
    if (g_cur_cpu && g_cur_cpu->host_tsd == host_tsd)
        return cpu_guest_tsd(g_cur_cpu);
    uint64_t g = 0;
    pthread_mutex_lock(&g_cpus_lock);
    for (int i = 0; i < g_cpus_n && !g; i++)
        if (g_cpus[i]->host_tsd == host_tsd)
            g = cpu_guest_tsd(g_cpus[i]);
    pthread_mutex_unlock(&g_cpus_lock);
    return g;
}

static OcerzCPU *cpu_by_kport_locked(uint32_t port)
{
    for (int i = 0; i < g_cpus_n; i++)
        if (g_cpus[i]->host_kport == port)
            return g_cpus[i];
    return NULL;
}

void ocerz_vm_suspend_point(OcerzCPU *cpu)
{
    if (!__atomic_load_n(&cpu->suspend_count, __ATOMIC_ACQUIRE))
        return;
    pthread_mutex_lock(&g_susp_lock);
    __atomic_store_n(&cpu->susp_parked, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&g_susp_cv);
    while (__atomic_load_n(&cpu->suspend_count, __ATOMIC_ACQUIRE) > 0)
        pthread_cond_wait(&g_susp_cv, &g_susp_lock);
    __atomic_store_n(&cpu->susp_parked, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_susp_lock);
}

static int susp_stop_is_safe(OcerzCPU *t)
{
    if (ocerz_jit_lock_owner_cpu() == t)
        return 0;
    if (__atomic_load_n(&t->block_since_ns, __ATOMIC_ACQUIRE))
        return 1;

    arm_thread_state64_t hs;
    mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(t->host_kport, ARM_THREAD_STATE64, (thread_state_t)&hs, &n) != KERN_SUCCESS)
        return 0;
    memcpy(t->susp_gpr, t->gpr, sizeof t->susp_gpr);
    if (ocerz_engine_gprs_at ? !ocerz_engine_gprs_at(t, &hs, t->susp_gpr)
                             : !ocerz_jit_guest_gprs_at(t->vm, (const void *)(uintptr_t)arm_thread_state64_get_pc(hs),
                                                        hs.__x, t, t->susp_gpr))
        return 0;
    t->susp_have_gpr = 1;
    return 1;
}

int ocerz_vm_thread_suspend(OcerzCPU *self, uint32_t port)
{
    int counted = 0;
    if (self)
        ocerz_jit_guest_suspends(self->vm);
    for (;;) {
        pthread_mutex_lock(&g_cpus_lock);
        OcerzCPU *t = cpu_by_kport_locked(port);
        if (!t) {
            pthread_mutex_unlock(&g_cpus_lock);
            return -1;
        }
        if (!counted) {
            counted = 1;
            if (__atomic_add_fetch(&t->suspend_count, 1, __ATOMIC_ACQ_REL) > 1 || t == self) {
                pthread_mutex_unlock(&g_cpus_lock);
                return KERN_SUCCESS;
            }
        }
        int ok = __atomic_load_n(&t->susp_parked, __ATOMIC_ACQUIRE);
        if (!ok && thread_suspend(t->host_kport) == KERN_SUCCESS) {
            t->susp_have_gpr = 0;
            if (__atomic_load_n(&t->susp_parked, __ATOMIC_ACQUIRE)) {
                thread_resume(t->host_kport);
                ok = 1;
            } else if (susp_stop_is_safe(t)) {
                t->susp_host = 1;
                ok = 1;
            } else {
                t->susp_have_gpr = 0;
                thread_resume(t->host_kport);
            }
        }
        pthread_mutex_unlock(&g_cpus_lock);
        if (ok)
            return KERN_SUCCESS;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 200 * 1000;
        if (ts.tv_nsec >= 1000000000) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000;
        }
        pthread_mutex_lock(&g_susp_lock);
        pthread_cond_timedwait(&g_susp_cv, &g_susp_lock, &ts);
        pthread_mutex_unlock(&g_susp_lock);
    }
}

int ocerz_vm_thread_resume(uint32_t port)
{
    pthread_mutex_lock(&g_cpus_lock);
    OcerzCPU *t = cpu_by_kport_locked(port);
    if (!t || __atomic_load_n(&t->suspend_count, __ATOMIC_ACQUIRE) <= 0) {
        pthread_mutex_unlock(&g_cpus_lock);
        return -1;
    }
    if (__atomic_sub_fetch(&t->suspend_count, 1, __ATOMIC_ACQ_REL) == 0) {
        if (t->susp_host) {
            t->susp_host = 0;
            thread_resume(t->host_kport);
        }
        t->susp_have_gpr = 0;
        pthread_mutex_lock(&g_susp_lock);
        pthread_cond_broadcast(&g_susp_cv);
        pthread_mutex_unlock(&g_susp_lock);
    }
    pthread_mutex_unlock(&g_cpus_lock);
    return KERN_SUCCESS;
}

#define SUSP_NATIVE_TRIES 50000
#define SUSP_FRAMES 12

static uint64_t g_malloc_lo, g_malloc_hi;
static pthread_once_t g_malloc_range_once = PTHREAD_ONCE_INIT;

static void susp_malloc_range(void)
{
    Dl_info di;
    if (!dladdr((void *)(uintptr_t)malloc_zone_malloc, &di) || !di.dli_fbase)
        return;
    const struct mach_header_64 *mh = di.dli_fbase;
    const uint8_t *lc = (const uint8_t *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        const struct load_command *l = (const void *)lc;
        if (l->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *sg = (const void *)lc;
            if (strcmp(sg->segname, "__TEXT") == 0) {
                g_malloc_lo = (uint64_t)(uintptr_t)mh;
                g_malloc_hi = g_malloc_lo + sg->vmsize;
                return;
            }
        }
        lc += l->cmdsize;
    }
}

static int susp_in_allocator(uint32_t port)
{
    arm_thread_state64_t hs;
    mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
    if (!g_malloc_hi || thread_get_state(port, ARM_THREAD_STATE64, (thread_state_t)&hs, &n) != KERN_SUCCESS)
        return 0;
    uint64_t pcs[SUSP_FRAMES + 2];
    int np = 0;
    pcs[np++] = arm_thread_state64_get_pc(hs);
    pcs[np++] = arm_thread_state64_get_lr(hs);
    uint64_t fp = arm_thread_state64_get_fp(hs), sp = arm_thread_state64_get_sp(hs);
    for (int k = 0; k < SUSP_FRAMES && fp >= sp && fp - sp < (64u << 20) && !(fp & 7); k++) {
        uint64_t next, ret;
        memcpy(&next, (const void *)(uintptr_t)fp, 8);
        memcpy(&ret, (const void *)(uintptr_t)(fp + 8), 8);
        pcs[np++] = ret;
        if (next <= fp)
            break;
        fp = next;
    }
    for (int k = 0; k < np; k++) {
        uint64_t a = pcs[k] & 0x0000ffffffffffffull;
        if (a >= g_malloc_lo && a < g_malloc_hi)
            return 1;
    }
    return 0;
}

int ocerz_vm_thread_suspend_native(uint32_t port)
{
    pthread_once(&g_malloc_range_once, susp_malloc_range);
    for (int tries = 0;; tries++) {
        int safe = 1;
        pthread_mutex_lock(&g_cpus_lock);
        kern_return_t kr = thread_suspend(port);
        if (kr != KERN_SUCCESS) {
            pthread_mutex_unlock(&g_cpus_lock);
            return kr;
        }
        OcerzCPU *t = cpu_by_kport_locked(port);
        if (t) {
            t->susp_have_gpr = 0;
            if ((t->jit_lock_depth && *t->jit_lock_depth > 0) || susp_in_allocator(port)) {
                safe = 0;
            } else if (!(t->bridge_depth && *t->bridge_depth > 0)) {
                arm_thread_state64_t hs;
                mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
                memcpy(t->susp_gpr, t->gpr, sizeof t->susp_gpr);
                if (thread_get_state(port, ARM_THREAD_STATE64, (thread_state_t)&hs, &n) == KERN_SUCCESS &&
                    (ocerz_leaf_guest_args(arm_thread_state64_get_pc(hs), arm_thread_state64_get_lr(hs),
                                           ocerz_low_base != 0, hs.__x), 1) &&
                    ocerz_jit_guest_gprs_at(t->vm,
                                            (const void *)(uintptr_t)ocerz_leaf_site(
                                                arm_thread_state64_get_pc(hs), arm_thread_state64_get_lr(hs)),
                                            hs.__x, t, t->susp_gpr))
                    t->susp_have_gpr = 1;
            }
        }
        pthread_mutex_unlock(&g_cpus_lock);
        if (safe || tries >= SUSP_NATIVE_TRIES)
            return KERN_SUCCESS;
        thread_resume(port);
        struct timespec ts = { 0, 100000 };
        nanosleep(&ts, NULL);
    }
}

int ocerz_vm_thread_resume_native(uint32_t port)
{
    pthread_mutex_lock(&g_cpus_lock);
    OcerzCPU *t = cpu_by_kport_locked(port);
    if (t)
        t->susp_have_gpr = 0;
    pthread_mutex_unlock(&g_cpus_lock);
    return thread_resume(port);
}

int ocerz_vm_thread_regs(uint32_t port, uint64_t gpr[16], uint64_t *rip, uint64_t *rflags)
{
    pthread_mutex_lock(&g_cpus_lock);
    OcerzCPU *t = cpu_by_kport_locked(port);
    if (t) {
        memcpy(gpr, t->susp_have_gpr ? t->susp_gpr : t->gpr, 16 * sizeof(uint64_t));
        *rip = t->rip;
        *rflags = t->rflags;
    }
    pthread_mutex_unlock(&g_cpus_lock);
    return t ? 0 : -1;
}

static void ras_clear(OcerzCPU *cpu)
{
    for (int i = 0; i < OCERZ_RAS_SIZE; i++) {
        __atomic_store_n(&cpu->ras[i].host_entry, (void *)NULL, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu->ras[i].guest_rip, (uint64_t)0, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&cpu->ras_top, 0, __ATOMIC_RELEASE);
}
static void ras_clear_if(OcerzCPU *cpu, int (*stale)(const void *, void *), void *arg)
{
    for (int i = 0; i < OCERZ_RAS_SIZE; i++) {
        void *e = __atomic_load_n(&cpu->ras[i].host_entry, __ATOMIC_RELAXED);
        if (e && stale(e, arg))
            __atomic_store_n(&cpu->ras[i].host_entry, (void *)NULL, __ATOMIC_RELEASE);
    }
}
void ocerz_vm_purge_jit_ras_if(OcerzVM *vm, int (*stale)(const void *, void *), void *arg)
{
    if (!vm)
        return;
    ras_clear_if(&vm->cpu, stale, arg);
    if (g_cur_cpu && g_cur_cpu->vm == vm)
        ras_clear_if(g_cur_cpu, stale, arg);
    pthread_mutex_lock(&g_cpus_lock);
    for (int i = 0; i < g_cpus_n; i++)
        if (g_cpus[i] && g_cpus[i]->vm == vm)
            ras_clear_if(g_cpus[i], stale, arg);
    pthread_mutex_unlock(&g_cpus_lock);
}
void ocerz_vm_purge_jit_refs(OcerzVM *vm)
{
    if (!vm)
        return;
    ocerz_vm_purge_jit_ras(vm);
    vm->cpu.side_blk = NULL;
    pthread_mutex_lock(&g_cpus_lock);
    for (int i = 0; i < g_cpus_n; i++)
        if (g_cpus[i] && g_cpus[i]->vm == vm)
            g_cpus[i]->side_blk = NULL;
    pthread_mutex_unlock(&g_cpus_lock);
}

void ocerz_vm_purge_jit_ras(OcerzVM *vm)
{
    if (!vm)
        return;
    ras_clear(&vm->cpu);
    if (g_cur_cpu && g_cur_cpu->vm == vm)
        ras_clear(g_cur_cpu);
    pthread_mutex_lock(&g_cpus_lock);
    for (int i = 0; i < g_cpus_n; i++)
        if (g_cpus[i] && g_cpus[i]->vm == vm)
            ras_clear(g_cpus[i]);
    pthread_mutex_unlock(&g_cpus_lock);
}

static __thread volatile uint32_t g_pending_async_mask;

uint32_t ocerz_peek_pending_async_sig(void)
{
    return __atomic_load_n(&g_pending_async_mask, __ATOMIC_SEQ_CST);
}

uint32_t ocerz_take_pending_async_sig(void)
{
    return __atomic_exchange_n(&g_pending_async_mask, 0u, __ATOMIC_SEQ_CST);
}

uint32_t ocerz_take_pending_async_sig_mask(uint32_t accept)
{
    uint32_t old = __atomic_load_n(&g_pending_async_mask, __ATOMIC_SEQ_CST);
    while (old & accept) {
        if (__atomic_compare_exchange_n(&g_pending_async_mask, &old, old & ~accept, 0,
                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            return old & accept;
    }
    return 0;
}

static __thread sigjmp_buf *g_sig_recover;

static __thread int t_jit_escape_r;

/* Guest loops running on this thread: ocerz_vm_run_cpu's and the callback loop's.  The outermost clears the host
 * signal mask; a callback nested inside one is called by a native function that guest code called, which leaves the
 * mask as it found it, so the callback skips the clear and its syscall. */
static __thread int t_guest_loops;

/* XNU's sigreturn with this infostyle only clears the thread's on-signal-stack flag (bsd/dev/arm/unix_signal.c in
 * Apple's open-source XNU); libc's siglongjmp does the same when it leaves a handler. */
#define OCERZ_UC_RESET_ALT_STACK 0x80000000
extern int __sigreturn(void *uctx, int infostyle, uintptr_t token);

/* A callback's recovery point is taken without the signal mask (sigsetjmp(jb, 0)), which spares the sigprocmask and
 * sigaltstack calls a mask-saving sigsetjmp makes on every callback.  A jump back to it comes from crash_handler, which
 * may have run on the signal stack, or from ocerz_vm_jit_escape; this does what siglongjmp of a mask-saving buffer
 * would have: the host mask empty, as the callback's entry left it, and the thread off the signal stack unless the
 * recovery point is on it. */
static void callback_recovered(const void *frame)
{
    sigset_t empty;
    sigemptyset(&empty);
    pthread_sigmask(SIG_SETMASK, &empty, NULL);
    stack_t ss;
    if (sigaltstack(NULL, &ss) == 0 && (ss.ss_flags & SS_ONSTACK) &&
        ((uintptr_t)frame < (uintptr_t)ss.ss_sp || (uintptr_t)frame >= (uintptr_t)ss.ss_sp + ss.ss_size))
        __sigreturn(NULL, (int)OCERZ_UC_RESET_ALT_STACK, 0);
}

void ocerz_vm_jit_escape(int r)
{
    t_jit_escape_r = r;
    siglongjmp(*g_sig_recover, 2);
}


#define OCERZ_SIG_MAX_REPEAT 16

extern __thread int ocerz_jit_exec_state;
static __thread struct { uint32_t n; struct { uint8_t kind; uint64_t rip; uint64_t icount; } e[16]; } g_recov_ring;
static const char *const g_recov_names[] = { "?", "ras-overflow", "align-interp", "worker-term", "commpage-interp", "sig-deliver", "wild-term", "cache-patch" };
void ocerz_recov_note(int kind, uint64_t rip)
{
    unsigned i = g_recov_ring.n++ & 15;
    g_recov_ring.e[i].kind = (uint8_t)kind;
    g_recov_ring.e[i].rip = rip;
    g_recov_ring.e[i].icount = g_vm ? g_vm->insn_count : 0;
}
void ocerz_recov_dump(FILE *f)
{
    fprintf(f, "ocerz: RECOV[%d] total=%u:", (int)getpid(), g_recov_ring.n);
    unsigned n = g_recov_ring.n < 16 ? g_recov_ring.n : 16;
    for (unsigned i = 0; i < n; i++) {
        unsigned j = (g_recov_ring.n - n + i) & 15;
        fprintf(f, " %s@%#llx/ic=%#llx", g_recov_names[g_recov_ring.e[j].kind],
                (unsigned long long)g_recov_ring.e[j].rip, (unsigned long long)g_recov_ring.e[j].icount);
    }
    fprintf(f, "\n");
}
static __thread uint64_t g_riphist[32];
static __thread unsigned g_riphist_n;
static int g_crash_stack;

/*
 * Whether a fork child keeps the parent's translations.  The child used to
 * drop them (ocerz_jit_forget) and translate or load everything it ran again
 * in a new arena: Ruby's every start forks to run `uname -m` from rbconfig.rb,
 * and each child loaded 3-5K records before its exec.  Kept, the child runs
 * the code below code_cur that it inherited (ocerz_jit_prefork copies exactly
 * that) and goes on in the arena's tail, mapped afresh; a program that forks
 * twenty workers into code it ran already took 86 ms instead of 99.  It failed
 * when it was tried in August, 14 runs in 20 of that Ruby start: the forking
 * thread comes out of fork() in the child with its MAP_JIT pages writable and
 * not executable for it (pthread_jit_write_protect_np is per thread), and its
 * first translated instruction took a permission fault; the child now makes
 * them executable first.  On by default from macOS 27, where it was tested;
 * OCERZ_FORK_KEEPJIT=1 turns it on before, =0 off.
 */
static int g_fork_keepjit = -1;

static int fork_keepjit_default(void)
{
    char v[32] = "";
    size_t n = sizeof v - 1;
    return sysctlbyname("kern.osproductversion", v, &n, NULL, 0) == 0 && atoi(v) >= 27;
}

void ocerz_vm_atfork_prepare(void)
{
    pthread_t self = pthread_self();
    if (g_fork_keepjit < 0) {
        const char *e = getenv("OCERZ_FORK_KEEPJIT");
        g_fork_keepjit = e ? atoi(e) > 0 : fork_keepjit_default();
    }

    pthread_mutex_lock(&g_cpus_lock);
    g_fork_surviving_cpu = NULL;
    for (int i = 0; i < g_cpus_n; i++) {
        if (pthread_equal(g_cpu_threads[i], self)) {
            g_fork_surviving_cpu = g_cpus[i];
            break;
        }
    }
}

void ocerz_vm_atfork_parent(void)
{
    g_fork_surviving_cpu = NULL;
    pthread_mutex_unlock(&g_cpus_lock);
}

void ocerz_vm_atfork_child(void)
{
    OcerzCPU *survivor = g_fork_surviving_cpu;

    if (g_tier_started)
        ocerz_tier_forked = 1;

    for (int i = 0; i < g_cpus_n; i++)
        g_cpus[i] = NULL;
    g_cpus_n = 0;
    if (survivor) {
        g_cpus[0] = survivor;
        g_cpu_threads[0] = pthread_self();
        g_cpus_n = 1;
    }
    g_fork_surviving_cpu = NULL;
    g_pending_async_mask = 0;
    if (survivor) {
        survivor->sig_pending = 0;
        survivor->sig_stop_n = 0;
    }
    g_riphist_n = 0;
    __atomic_store_n(&g_unstick_started, 0, __ATOMIC_RELEASE);
    if (g_vm && g_vm->jit_enabled && g_fork_keepjit <= 0) {
        ocerz_jit_forget(g_vm);
        if (survivor) survivor->interp_once = 1;
    } else if (g_vm && g_vm->jit_enabled) {
        pthread_jit_write_protect_np(1);
    }
    pthread_mutex_unlock(&g_cpus_lock);
}

unsigned ocerz_vm_riphist(uint64_t *out, unsigned max)
{
    unsigned n = g_riphist_n < 32 ? g_riphist_n : 32;
    if (n > max) n = max;
    for (unsigned i = 0; i < n; i++)
        out[i] = g_riphist[(g_riphist_n - 1 - i) & 31];
    return n;
}

static int g_sigtrace;
static int g_winefaultlog;

uint64_t ocerz_watch_addr;
uint64_t ocerz_watch_len = 8;
uint64_t ocerz_watch_val;
uint64_t ocerz_watch_shadow;
uint64_t ocerz_exc_trap;

int ocerz_init_tolerant;

static uint64_t ocerz_sel_trap;

static uint64_t ocerz_ctx_trap;

static void ctx_trap_report(const OcerzCPU *c)
{
    static int hits;
    if (hits >= 12)
        return;
    hits++;
    uint64_t f = c->gpr[OCERZ_RCX];
    uint64_t s = c->gpr[OCERZ_RSI];
    fprintf(stderr,
            "ocerz: CTXTRAP pid=%d rip=%#llx rdi=%#llx rsi(ctx_t)=%#llx "
            "ctx.machine=%#x ctx.flags=%#x ctl.rip=%#llx ctl.rsp=%#llx "
            "| f(rcx)=%#llx f.rip=%#llx f.rsp=%#llx gs=%#llx icount=%#llx\n",
            getpid(), (unsigned long long)c->rip,
            (unsigned long long)c->gpr[OCERZ_RDI], (unsigned long long)s,
            (uint32_t)ocerz_ld(s + 0x00, 4), (uint32_t)ocerz_ld(s + 0x04, 4),
            (unsigned long long)ocerz_ld(s + 0x08, 8),
            (unsigned long long)ocerz_ld(s + 0x10, 8),
            (unsigned long long)f,
            (unsigned long long)ocerz_ld(f + 0x70, 8),
            (unsigned long long)ocerz_ld(f + 0x88, 8),
            (unsigned long long)c->gs_base,
            (unsigned long long)(g_vm ? g_vm->insn_count : 0));
}
uint64_t ocerz_bt_lo, ocerz_bt_hi;
static int ocerz_bt_done;

void ocerz_bt_report(const OcerzCPU *c)
{
    if (ocerz_bt_done)
        return;
    ocerz_bt_done = 1;
    fprintf(stderr, "ocerz: BTTRAP rip=%#llx chain:", (unsigned long long)c->rip);
    uint64_t fp = c->gpr[OCERZ_RBP];
    for (int d = 0; d < 18 && fp >= 0x300000000ull; d++) {
        fprintf(stderr, " %#llx", (unsigned long long)ocerz_ld(fp + 8, 8));
        uint64_t nf = ocerz_ld(fp, 8);
        if (nf <= fp) break;
        fp = nf;
    }
    fprintf(stderr, "\n");
}

static void exc_dump_cfstr(const char *tag, uint64_t s)
{
    if (s < 0x100000000ull) {
        fprintf(stderr, " %s=<%#llx>", tag, (unsigned long long)s);
        return;
    }
    uint64_t cstr = ocerz_ld(s + 0x10, 8);
    uint64_t len = ocerz_ld(s + 0x18, 8);
    if (cstr >= 0x100000000ull && len > 0 && len < 4096) {
        fprintf(stderr, " %s=\"", tag);
        for (uint64_t i = 0; i < len; i++) {
            int ch = (int)ocerz_ld(cstr + i, 1);
            fputc(ch >= 32 && ch < 127 ? ch : '?', stderr);
        }
        fputc('"', stderr);
    } else {
        fprintf(stderr, " %s=inline\"", tag);
        for (uint64_t i = 0x10; i < 0x140; i++) {
            int ch = (int)ocerz_ld(s + i, 1);
            if (ch == 0) break;
            fputc(ch >= 32 && ch < 127 ? ch : '?', stderr);
        }
        fputc('"', stderr);
    }
}

void ocerz_exc_report(const OcerzCPU *c)
{
    uint64_t exc = c->gpr[OCERZ_RDI];
    fprintf(stderr, "ocerz: EXCTRAP exc=%#llx isa=%#llx",
            (unsigned long long)exc, (unsigned long long)ocerz_ld(exc, 8));
    exc_dump_cfstr("name", ocerz_ld(exc + 0x08, 8));
    exc_dump_cfstr("reason", ocerz_ld(exc + 0x10, 8));
    fputc('\n', stderr);
}

uint64_t ocerz_arg_trap;

static void arg_trap_report(const OcerzCPU *c)
{
    static const struct { const char *n; int r; } A[] = {
        { "rdi", OCERZ_RDI }, { "rsi", OCERZ_RSI }, { "rdx", OCERZ_RDX },
        { "rcx", OCERZ_RCX }, { "r8",  OCERZ_R8  }, { "r9",  OCERZ_R9  },
    };
    fprintf(stderr, "ocerz: ARGTRAP[%d] rip=%#llx", (int)getpid(), (unsigned long long)c->rip);
    {
        uint64_t rh[32]; unsigned rn = ocerz_vm_riphist(rh, 32);
        fprintf(stderr, " hist:");
        for (unsigned i = 0; i < rn && i < 16; i++)
            fprintf(stderr, " %#llx", (unsigned long long)rh[i]);
    }
    if (ocerz_addr_readable(c->gpr[OCERZ_RSP])) {
        fprintf(stderr, " ra=%#llx", (unsigned long long)ocerz_ld(c->gpr[OCERZ_RSP], 8));
        for (uint64_t o = 8; o < 0x3000; o += 8) {
            if (!ocerz_addr_readable(c->gpr[OCERZ_RSP] + o)) break;
            uint64_t v = ocerz_ld(c->gpr[OCERZ_RSP] + o, 8);
            int codey = (v >= 0x7ff800000000ull && v < 0x7ffb00000000ull) ||
                        (v >= 0x700000000000ull && v < 0x710000000000ull) ||
                        (v >= 0x6fff00000000ull && v < 0x700000000000ull) ||
                        (v >= 0x140000000ull && v < 0x180000000ull) ||
                        (v >= 0x7ff000000000ull && v < 0x7ff100000000ull);
            if (codey)
                fprintf(stderr, " +%#llx:%#llx", (unsigned long long)o, (unsigned long long)v);
        }
    }
    for (unsigned i = 0; i < sizeof A / sizeof A[0]; i++) {
        uint64_t v = c->gpr[A[i].r];
        fprintf(stderr, " %s=%#llx", A[i].n, (unsigned long long)v);
        if (v && ocerz_addr_readable(v) &&
            ocerz_addr_readable(v + 8))
            fprintf(stderr, "->{%#llx,%#llx}", (unsigned long long)ocerz_ld(v, 8),
                    (unsigned long long)ocerz_ld(v + 8, 8));
        else if (v)
            fprintf(stderr, "->UNCOMMITTED");
    }
    fprintf(stderr, "\n");
}

static void sel_trap_report(const OcerzCPU *c)
{
    uint64_t recv = c->gpr[OCERZ_RDI];
    uint64_t sel = c->gpr[OCERZ_RSI];
    uint64_t isa = recv ? (ocerz_ld(recv, 8) & 0x00007ffffffffff8ull) : 0;
    char nm[80];
    int i = 0;
    for (; i < 79 && sel; i++) {
        uint8_t b = (uint8_t)ocerz_ld(sel + (uint64_t)i, 1);
        nm[i] = (char)b;
        if (!b)
            break;
    }
    nm[i] = 0;
    fprintf(stderr,
            "ocerz: SELTRAP rip=%#llx recv=%#llx isa=%#llx sel=%#llx \"%s\" gs=%#llx icount=%llu\n",
            (unsigned long long)c->rip, (unsigned long long)recv, (unsigned long long)isa,
            (unsigned long long)sel, nm, (unsigned long long)c->gs_base,
            g_vm ? (unsigned long long)g_vm->insn_count : 0);
    if (isa && getenv("OCERZ_METHDUMP"))
        ocerz_dyldapi_dump_method(isa, "allocWithZone:");
}

OcerzCPU *ocerz_vm_current_cpu(void)
{
    return g_cur_cpu;
}

OcerzVM *ocerz_vm_process(void)
{
    return g_vm;
}

uint64_t ocerz_current_guest_rip(void)
{
    return g_cur_cpu ? g_cur_cpu->rip : 0;
}

uint64_t ocerz_current_guest_rsp(void)
{
    return g_cur_cpu ? g_cur_cpu->gpr[OCERZ_RSP] : 0;
}

uint64_t ocerz_current_guest_gpr(int i)
{
    return (g_cur_cpu && i >= 0 && i < 16) ? g_cur_cpu->gpr[i] : 0;
}
uint64_t ocerz_current_dbg_ind_src(void)
{
    return g_cur_cpu ? g_cur_cpu->dbg_ind_src : 0;
}

void ocerz_watch_hit(uint64_t gaddr, int size, uint64_t lo, uint64_t hi)
{
    OcerzCPU *c = g_cur_cpu ? g_cur_cpu : (g_vm ? &g_vm->cpu : NULL);
    fprintf(stderr, "ocerz: WATCH[pid=%d] st [%#llx] size=%d val=%#llx:%#llx rip=%#llx icount=%llu"
            " rdi=%#llx rsi=%#llx rax=%#llx rbx=%#llx r14=%#llx\n",
            (int)getpid(),
            (unsigned long long)gaddr, size,
            (unsigned long long)hi, (unsigned long long)lo,
            c ? (unsigned long long)c->rip : 0,
            g_vm ? (unsigned long long)g_vm->insn_count : 0,
            c ? (unsigned long long)c->gpr[OCERZ_RDI] : 0,
            c ? (unsigned long long)c->gpr[OCERZ_RSI] : 0,
            c ? (unsigned long long)c->gpr[OCERZ_RAX] : 0,
            c ? (unsigned long long)c->gpr[OCERZ_RBX] : 0,
            c ? (unsigned long long)c->gpr[OCERZ_R14] : 0);
    if (c && getenv("OCERZ_WATCHBT")) {
        uint64_t fp = c->gpr[OCERZ_RBP];
        fprintf(stderr, "ocerz:   WATCHBT gs+0x18=%#llx bt:",
                (unsigned long long)ocerz_ld(c->gs_base + 0x18, 8));
        for (int d = 0; d < 14 && fp >= 0x300000000ull; d++) {
            fprintf(stderr, " %#llx", (unsigned long long)ocerz_ld(fp + 8, 8));
            uint64_t nf = ocerz_ld(fp, 8);
            if (nf <= fp) break;
            fp = nf;
        }
        fprintf(stderr, "\n");
    }
}

static char *hex_into(char *p, uint64_t v)
{
    static const char digits[] = "0123456789abcdef";
    *p++ = '0';
    *p++ = 'x';
    int started = 0;
    for (int shift = 60; shift >= 0; shift -= 4) {
        int d = (int)((v >> shift) & 0xf);
        if (d || started || shift == 0) {
            *p++ = digits[d];
            started = 1;
        }
    }
    return p;
}

static char *str_into(char *p, const char *s)
{
    while (*s)
        *p++ = *s++;
    return p;
}

static void ocerz_host_sigmask_clear(const char *where)
{
    sigset_t cur, empty;
    if (pthread_sigmask(SIG_BLOCK, NULL, &cur) != 0)
        return;
    unsigned v = 0;
    for (int sg = 1; sg < 32; sg++)
        if (sigismember(&cur, sg)) v |= 1u << sg;
    if (!v)
        return;
    sigemptyset(&empty);
    pthread_sigmask(SIG_SETMASK, &empty, NULL);
    if (ENV_SET("OCERZ_HOSTMASKLOG"))
        fprintf(stderr, "ocerz: HOSTMASK-CLEARED[%d] %s had %#x blocked\n", (int)getpid(), where, v);
}

static int g_async_shared_only;

void ocerz_cpu_restore_saved(OcerzCPU *cpu, const OcerzCPU *saved)
{
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, &old);
    uint64_t pend = __atomic_load_n(&cpu->sig_pending, __ATOMIC_SEQ_CST);
    uint32_t rcvd[32], dlv[32];
    memcpy(rcvd, cpu->sig_host_rcvd, sizeof rcvd);
    memcpy(dlv, cpu->sig_delivered, sizeof dlv);
    uint32_t handback = cpu->nested_sig_handback;
    int terminated = cpu->terminated, interrupt = cpu->interrupt;
    int suspend_count = cpu->suspend_count, susp_parked = cpu->susp_parked;
    uint32_t ring_n = cpu->sysring_n;
    __typeof__(cpu->sysring) ring;
    memcpy(ring, cpu->sysring, sizeof ring);
    uint32_t stop_n = cpu->sig_stop_n;
    uint8_t stop_m32[OCERZ_SIG_STOP_MAX], stop_edges[OCERZ_SIG_STOP_MAX];
    void *stop_blk[OCERZ_SIG_STOP_MAX];
    uint64_t stop_rip[OCERZ_SIG_STOP_MAX];
    memcpy(stop_m32, cpu->sig_stop_m32, sizeof stop_m32);
    memcpy(stop_edges, cpu->sig_stop_edges, sizeof stop_edges);
    memcpy(stop_blk, cpu->sig_stop_blk, sizeof stop_blk);
    memcpy(stop_rip, cpu->sig_stop_rip, sizeof stop_rip);
    *cpu = *saved;
    cpu->sig_stop_n = stop_n;
    memcpy(cpu->sig_stop_m32, stop_m32, sizeof stop_m32);
    memcpy(cpu->sig_stop_edges, stop_edges, sizeof stop_edges);
    memcpy(cpu->sig_stop_blk, stop_blk, sizeof stop_blk);
    memcpy(cpu->sig_stop_rip, stop_rip, sizeof stop_rip);
    cpu->sig_pending = pend;
    memcpy(cpu->sig_host_rcvd, rcvd, sizeof rcvd);
    memcpy(cpu->sig_delivered, dlv, sizeof dlv);
    cpu->nested_sig_handback = handback;
    cpu->terminated = terminated;
    cpu->interrupt = interrupt;
    cpu->suspend_count = suspend_count;
    cpu->susp_parked = susp_parked;
    memcpy(cpu->sysring, ring, sizeof ring);
    cpu->sysring_n = ring_n;
    pthread_sigmask(SIG_SETMASK, &old, NULL);
}

static struct { uint64_t t, tid; OcerzCPU *cpu; int sig, pid_from; } g_hsig_ring[512];
static uint32_t g_hsig_n;

/* OCERZ_NO_SIGNAL_STOP=1: a signal waits for its thread to reach the dispatcher on
 * its own, and the dispatcher does not deliver it, as before 2026-10-14 */
static int g_no_signal_stop;

static void async_sig_handler(int sig, siginfo_t *si, void *ctx)
{
    {
        uint32_t k = __atomic_fetch_add(&g_hsig_n, 1, __ATOMIC_RELAXED) % 512;
        uint64_t tid = 0;
        pthread_threadid_np(NULL, &tid);
        g_hsig_ring[k].t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        g_hsig_ring[k].tid = tid;
        g_hsig_ring[k].cpu = g_cur_cpu;
        g_hsig_ring[k].sig = sig;
        g_hsig_ring[k].pid_from = si ? si->si_pid : -1;
    }
    if (sig > 0 && sig < 32) {
        OcerzCPU *c = g_cur_cpu;
        if (c && !g_async_shared_only)
            __atomic_or_fetch(&c->sig_pending, 1ull << (sig - 1), __ATOMIC_SEQ_CST);
        else
            __atomic_or_fetch(&g_pending_async_mask, 1u << sig, __ATOMIC_SEQ_CST);
        if (c)
            __atomic_fetch_add(&c->sig_host_rcvd[sig], 1u, __ATOMIC_RELAXED);
        /* a thread inside a translated loop would not see it until the loop ended */
        if (c && !g_async_shared_only && !m32_active && ctx && !(c->sig_mask >> (sig - 1) & 1) &&
            !g_no_signal_stop) {
            if (ocerz_engine_async)
                ocerz_engine_async(ctx);
            else
                ocerz_jit_signal_stop(c->vm, c,
                                      (const void *)(uintptr_t)((ucontext_t *)ctx)->uc_mcontext->__ss.__pc);
        }
    }
}

void ocerz_vm_mirror_host_signal(int sig, int kind)
{
    if (sig == SIGUSR1 && getenv("OCERZ_PORTDUMP"))
        fprintf(stderr, "ocerz: SIGACT[%d] guest sigaction(SIGUSR1) kind=%d\n", (int)getpid(), kind);
    switch (sig) {
    case SIGPIPE: case SIGHUP: case SIGINT: case SIGTERM: case SIGALRM:
    case SIGCHLD: case SIGWINCH: case SIGURG: case SIGIO: case SIGVTALRM:
    case SIGPROF: case SIGXCPU: case SIGXFSZ: case SIGTSTP: case SIGTTIN:
    case SIGTTOU: case SIGCONT: case SIGINFO:
        break;
    case SIGUSR1:
        if (getenv("OCERZ_RIPDUMP"))
            return;
        break;
    case SIGUSR2:
        if (getenv("OCERZ_PORTDUMP")) {
            fprintf(stderr, "ocerz: PORTDUMP[%d] guest sigaction(SIGUSR2, kind=%d) ignored, dump handler kept\n",
                    (int)getpid(), kind);
            return;
        }
        break;
    default:
        return;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    g_async_shared_only = getenv("OCERZ_NO_THREAD_SIGNALS") ? 1 : 0;
    if (kind == 1)
        sa.sa_handler = SIG_IGN;
    else if (kind == 2) {
        sa.sa_sigaction = async_sig_handler;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_RESTART;
        if (sig == SIGUSR1 || sig == SIGUSR2)
            sa.sa_flags &= ~SA_RESTART;
    } else
        sa.sa_handler = SIG_DFL;
    sigaction(sig, &sa, NULL);
}

static inline int host_addr_is_guest_page(const void *h)
{
    return ocerz_host_in_guest_space(h) || ocerz_addr_committed(ocerz_h2g(h)) == 1;
}

static void ripdump_handler(int sig, siginfo_t *si, void *ctx)
{
    (void)sig; (void)si; (void)ctx;
    if (g_btrace_on > 0)
        __atomic_store_n(&g_btrace_req, 1, __ATOMIC_RELEASE);
    {
        static _Atomic uint64_t last_fan;
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        uint64_t prev = last_fan;
        if (now - prev > 1000000000ull &&
            __c11_atomic_compare_exchange_strong(&last_fan, &prev, now, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            pthread_t self = pthread_self();
            for (int i = 0; i < g_cpus_n; i++)
                if (!pthread_equal(g_cpu_threads[i], self))
                    pthread_kill(g_cpu_threads[i], SIGUSR1);
        }
    }
    if (!g_cur_cpu)
        return;
    char b[640];
    char *p = b;
    {
        static _Atomic int once;
        int exp = 0;
        if (__c11_atomic_compare_exchange_strong(&once, &exp, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            mach_port_name_array_t names = NULL; mach_port_type_array_t types = NULL;
            mach_msg_type_number_t nn = 0, nt = 0;
            if (mach_port_names(mach_task_self(), &names, &nn, &types, &nt) == KERN_SUCCESS) {
                for (unsigned i = 0; i < nn; i++) {
                    if (!(types[i] & MACH_PORT_TYPE_PORT_SET)) continue;
                    char rb[512]; char *q = rb;
                    q = str_into(q, "ocerz: PORTSET ");
                    q = hex_into(q, names[i]);
                    q = str_into(q, " ->");
                    mach_port_name_t *mem = NULL; mach_msg_type_number_t nm = 0;
                    if (mach_port_get_set_status(mach_task_self(), names[i], &mem, &nm) == KERN_SUCCESS) {
                        for (unsigned j = 0; j < nm && j < 32; j++) {
                            q = str_into(q, " ");
                            q = hex_into(q, mem[j]);
                            mach_port_status_t pst;
                            mach_msg_type_number_t pn = MACH_PORT_RECEIVE_STATUS_COUNT;
                            if (mach_port_get_attributes(mach_task_self(), mem[j],
                                                         MACH_PORT_RECEIVE_STATUS,
                                                         (mach_port_info_t)&pst, &pn) == KERN_SUCCESS &&
                                pst.mps_msgcount) {
                                q = str_into(q, ":n=");
                                q = hex_into(q, pst.mps_msgcount);
                            }
                        }
                        if (mem) mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)(uintptr_t)mem, nm * sizeof(*mem));
                    }
                    q = str_into(q, "\n");
                    write(2, rb, (size_t)(q - rb));
                }
                mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)(uintptr_t)names, nn * sizeof(*names));
                mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)(uintptr_t)types, nt * sizeof(*types));
            }
            for (int fd = 0; fd < 96; fd++) {
                struct stat st;
                int nread = 0;
                if (fstat(fd, &st) != 0 || !S_ISFIFO(st.st_mode))
                    continue;
                if (ioctl(fd, FIONREAD, &nread) != 0)
                    continue;
                if (!nread)
                    continue;
                char fb[96]; char *fq = fb;
                fq = str_into(fq, "ocerz: PIPE fd=");
                fq = hex_into(fq, (uint64_t)fd);
                fq = str_into(fq, " nread=");
                fq = hex_into(fq, (uint64_t)nread);
                fq = str_into(fq, "\n");
                write(2, fb, (size_t)(fq - fb));
            }
            once = 0;
        }
    }
    if (g_cur_cpu->last_rcv_name) {
        char rb[400]; char *q = rb;
        q = str_into(q, "ocerz: RIPDUMP rcv-port=");
        q = hex_into(q, g_cur_cpu->last_rcv_name);
        mach_port_name_t *members = NULL;
        mach_msg_type_number_t nmem = 0;
        if (mach_port_get_set_status(mach_task_self(), g_cur_cpu->last_rcv_name, &members, &nmem) == KERN_SUCCESS) {
            q = str_into(q, " set-members:");
            for (unsigned i = 0; i < nmem && i < 24; i++) { q = str_into(q, " "); q = hex_into(q, members[i]); }
            if (members) mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)(uintptr_t)members, nmem * sizeof(*members));
        } else
            q = str_into(q, " (not-a-set)");
        q = str_into(q, "\n");
        write(2, rb, (size_t)(q - rb));
    }
    p = str_into(p, "ocerz: RIPDUMP cpu#");
    p = hex_into(p, g_cur_cpu->cpu_number);
    p = str_into(p, " slot3=");
    p = hex_into(p, ocerz_addr_readable(g_cur_cpu->gs_base + 0x18)
                     ? ocerz_ld(g_cur_cpu->gs_base + 0x18, 8) : 0);
    p = str_into(p, " ctid=");
    p = hex_into(p, ocerz_addr_readable(g_cur_cpu->gs_base - 8)
                     ? ocerz_ld(g_cur_cpu->gs_base - 8, 8) : 0);
    p = str_into(p, " rip=");
    p = hex_into(p, g_cur_cpu->rip);
    p = str_into(p, " gs=");
    p = hex_into(p, g_cur_cpu->gs_base);
    p = str_into(p, " hist:");
    for (int i = 1; i <= 12; i++) {
        p = str_into(p, " ");
        p = hex_into(p, g_riphist[(g_riphist_n - (unsigned)i) & 31]);
    }
    *p++ = '\n';
    write(2, b, (size_t)(p - b));
    p = b;
    static const char *const rn[] = { "rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi",
                                      "r8","r9","r10","r11","r12","r13","r14","r15" };
    p = str_into(p, "ocerz:   regs");
    for (int i = 0; i < 16; i++) {
        p = str_into(p, " ");
        p = str_into(p, rn[i]);
        p = str_into(p, "=");
        p = hex_into(p, g_cur_cpu->gpr[i]);
    }
    *p++ = '\n';
    write(2, b, (size_t)(p - b));

    {
        static uint64_t mbase; static int minit;
        if (!minit) {
            const char *e = getenv("OCERZ_MACDRVDUMP");
            mbase = e ? strtoull(e, NULL, 0) : 0;
            minit = 1;
        }
        static _Atomic int monce;
        int mexp = 0;
        if (mbase &&
            __c11_atomic_compare_exchange_strong(&monce, &mexp, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            char mb[512]; char *mq = mb;
            mq = str_into(mq, "ocerz: MACDRV token=");
            mq = hex_into(mq, ocerz_addr_readable(mbase + 0x560f8)
                              ? ocerz_ld(mbase + 0x560f8, 8) : 0);
            mq = str_into(mq, " ctrl=");
            uint64_t slot = mbase + 0x560f0;
            uint64_t ctrl = ocerz_addr_readable(slot) ? ocerz_ld(slot, 8) : 0;
            mq = hex_into(mq, ctrl);
            if (ctrl && ocerz_addr_readable(ctrl) && ocerz_addr_readable(ctrl + 0x1f)) {
                uint64_t src = ocerz_ld(ctrl + 0x8, 8);
                uint64_t arr = ocerz_ld(ctrl + 0x10, 8);
                uint64_t mnq = ocerz_ld(ctrl + 0x18, 8);
                mq = str_into(mq, " src="); mq = hex_into(mq, src);
                mq = str_into(mq, " arr="); mq = hex_into(mq, arr);
                mq = str_into(mq, " q=");   mq = hex_into(mq, mnq);
                if (src && ocerz_addr_readable(src) && ocerz_addr_readable(src + 0x5f)) {
                    mq = str_into(mq, " src.info=");
                    mq = hex_into(mq, ocerz_ld(src + 8, 8));
                    mq = str_into(mq, " src.sig58=");
                    mq = hex_into(mq, ocerz_ld(src + 0x58, 8));
                }
                if (arr && ocerz_addr_readable(arr) && ocerz_addr_readable(arr + 0x2f)) {
                    mq = str_into(mq, " arrw:");
                    for (int k = 0; k < 6; k++) { mq = str_into(mq, " "); mq = hex_into(mq, ocerz_ld(arr + 8ull * k, 8)); }
                    uint64_t st = ocerz_ld(arr + 0x10, 8);
                    if (st && ocerz_addr_readable(st) && ocerz_addr_readable(st + 0x2f)) {
                        mq = str_into(mq, " deque:");
                        for (int k = 0; k < 6; k++) { mq = str_into(mq, " "); mq = hex_into(mq, ocerz_ld(st + 8ull * k, 8)); }
                        for (int k = 0; k < 4; k++) {
                            uint64_t obj = ocerz_ld(st + 8ull * k, 8);
                            if (obj && ocerz_addr_readable(obj) && ocerz_addr_readable(obj + 0x17)) {
                                mq = str_into(mq, " inv");
                                mq = hex_into(mq, (uint64_t)k);
                                mq = str_into(mq, "=");
                                mq = hex_into(mq, ocerz_ld(obj + 0x10, 8));
                            }
                        }
                        {
                            uint64_t w3 = ocerz_ld(arr + 0x18, 8);
                            uint64_t w4 = ocerz_ld(arr + 0x20, 8);
                            uint64_t cnt = w4 >> 32;
                            uint64_t head = w3 & 0xffffffffu;
                            uint64_t cap  = w3 >> 32;
                            mq = str_into(mq, " COUNT="); mq = hex_into(mq, cnt);
                            mq = str_into(mq, " head="); mq = hex_into(mq, head);
                            mq = str_into(mq, " cap="); mq = hex_into(mq, cap);
                            if (st && cap && ocerz_addr_readable(st)) {
                                mq = str_into(mq, " elems:");
                                for (uint64_t e = 0; e < cnt && e < 6; e++) {
                                    uint64_t idx = cap ? (head + e) % cap : e;
                                    uint64_t el = ocerz_ld(st + 8 * idx, 8);
                                    mq = str_into(mq, " ");
                                    mq = hex_into(mq, el);
                                    if (el && ocerz_addr_readable(el + 0x17)) {
                                        mq = str_into(mq, "/inv=");
                                        mq = hex_into(mq, ocerz_ld(el + 0x10, 8));
                                    }
                                }
                            }
                        }
                    }
                }
            }
            mq = str_into(mq, "\n");
            write(2, mb, (size_t)(mq - mb));
            if (getenv("OCERZ_UNFREEZE") && ctrl && ocerz_addr_readable(ctrl + 8)) {
                uint64_t fsrc = ocerz_ld(ctrl + 8, 8);
                if (fsrc && ocerz_addr_readable(fsrc + 0x58)) {
                    ocerz_st(fsrc + 0x58, 8, 0x123456789abull);
                    const char *msg = "ocerz: UNFREEZE signal word forced\n";
                    write(2, msg, strlen(msg));
                }
            }
            {
                uint64_t inv1 = mbase + 0x11a50, inv2 = mbase + 0x1e770;
                uint64_t ctrl_isa = 0;
                {
                    uint64_t sl = mbase + 0x560f0;
                    uint64_t c0 = ocerz_addr_readable(sl) ? ocerz_ld(sl, 8) : 0;
                    if (c0 && ocerz_addr_readable(c0))
                        ctrl_isa = ocerz_ld(c0, 8);
                }
                static const uint64_t ranges[][2] = {
                    { 0x100000000ull, 0x140000000ull },
                    { 0x7040000000ull, 0x7070000000ull },
                };
                for (int ri = 0; ri < 2; ri++)
                for (uint64_t page = ranges[ri][0]; page < ranges[ri][1];
                     page += 0x1000) {
                    if (!ocerz_addr_readable(page))
                        continue;
                    for (uint64_t off = 0; off < 0x1000; off += 16) {
                        uint64_t a = page + off;
                        uint64_t w = ocerz_ld(a, 8);
                        if (ctrl_isa && w == ctrl_isa && off == 0 + (a & 0xff0) - (a & 0xff0)) {
                            char cb[80]; char *cq = cb;
                            cq = str_into(cq, "ocerz: CTRLOBJ ");
                            cq = hex_into(cq, a);
                            cq = str_into(cq, "\n");
                            write(2, cb, (size_t)(cq - cb));
                        }
                        if (w != inv1 && w != inv2)
                            continue;
                        uint64_t blk = a - 0x10;
                        uint64_t isa = ocerz_ld(blk, 8);
                        uint64_t fl = ocerz_ld(blk + 8, 8);
                        char hb[300]; char *hq = hb;
                        hq = str_into(hq, "ocerz: WRAPBLK ");
                        hq = hex_into(hq, blk);
                        hq = str_into(hq, w == inv1 ? " kind=wrapper" : " kind=thunk");
                        hq = str_into(hq, " isa=");
                        hq = hex_into(hq, isa);
                        hq = str_into(hq, " fl=");
                        hq = hex_into(hq, fl);
                        hq = str_into(hq, " caps:");
                        for (int k = 0; k < 5; k++) {
                            hq = str_into(hq, " ");
                            hq = hex_into(hq, ocerz_addr_readable(blk + 0x20 + 8ull * k)
                                              ? ocerz_ld(blk + 0x20 + 8ull * k, 8) : 0);
                        }
                        hq = str_into(hq, "\n");
                        write(2, hb, (size_t)(hq - hb));
                        if (w == inv1 && (uint32_t)fl == 0xc3000002u) {
                            for (int rj = 0; rj < 2; rj++)
                            for (uint64_t p2 = ranges[rj][0]; p2 < ranges[rj][1];
                                 p2 += 0x1000) {
                                if (!ocerz_addr_readable(p2))
                                    continue;
                                for (uint64_t o2 = 0; o2 < 0x1000; o2 += 8) {
                                    if (ocerz_ld(p2 + o2, 8) != blk)
                                        continue;
                                    char rb2[100]; char *rq = rb2;
                                    rq = str_into(rq, "ocerz: WRAPREF holder=");
                                    rq = hex_into(rq, p2 + o2);
                                    rq = str_into(rq, "\n");
                                    write(2, rb2, (size_t)(rq - rb2));
                                }
                            }
                        }
                    }
                }
            }
            monce = 0;
        }
    }
    {
        p = b;
        p = str_into(p, "ocerz:   gbt");
        uint64_t fp = g_cur_cpu->gpr[5];
        for (int i = 0; i < 24; i++) {
            if (!fp || (fp & 7) || !ocerz_addr_readable(fp) ||
                !ocerz_addr_readable(fp + 15))
                break;
            uint64_t ra = ocerz_ld(fp + 8, 8);
            uint64_t nfp = ocerz_ld(fp, 8);
            if (!ra)
                break;
            {
                static uint64_t wbase; static int winit;
                if (!winit) {
                    const char *e = getenv("OCERZ_MACDRVDUMP");
                    wbase = e ? strtoull(e, NULL, 0) : 0;
                    winit = 1;
                }
                if (wbase && ra == wbase + 0x1e763 &&
                    ocerz_addr_readable(fp - 0x40) &&
                    ocerz_addr_readable(fp - 0x39)) {
                    uint64_t fwd = ocerz_ld(fp - 0x40, 8);
                    char fb[200]; char *fq = fb;
                    fq = str_into(fq, "\nocerz:   FINISHED cell=");
                    fq = hex_into(fq, fp - 0x48);
                    fq = str_into(fq, " fwd=");
                    fq = hex_into(fq, fwd);
                    if (fwd && ocerz_addr_readable(fwd) &&
                        ocerz_addr_readable(fwd + 0x1f)) {
                        fq = str_into(fq, " flags=");
                        fq = hex_into(fq, ocerz_ld(fwd + 0x10, 8));
                        fq = str_into(fq, " val=");
                        fq = hex_into(fq, ocerz_ld(fwd + 0x18, 1));
                    }
                    fq = str_into(fq, " stackval=");
                    fq = hex_into(fq, ocerz_ld(fp - 0x48 + 0x18, 1));
                    fq = str_into(fq, "\n");
                    write(2, fb, (size_t)(fq - fb));
                }
            }
            p = str_into(p, " ");
            p = hex_into(p, ra);
            if (nfp <= fp)
                break;
            fp = nfp;
            if ((size_t)(p - b) > sizeof b - 40)
                break;
        }
        *p++ = '\n';
        write(2, b, (size_t)(p - b));
    }

    for (int i = 0; i < 24; i++) {
        uint64_t r = g_riphist[(g_riphist_n - 1 - (unsigned)i) & 31];
        if (!r) continue;
        int dup = 0;
        for (int j = 0; j < i; j++)
            if (g_riphist[(g_riphist_n - 1 - (unsigned)j) & 31] == r) { dup = 1; break; }
        if (dup) continue;
        char x[160];
        char *q = x;
        q = str_into(q, "ocerz:   @");
        q = hex_into(q, r);
        if (!ocerz_addr_readable(r) ||
            !ocerz_addr_readable(r + 15)) {
            q = str_into(q, " (uncommitted)\n");
            write(2, x, (size_t)(q - x));
            continue;
        }
        q = str_into(q, " =");
        for (int k = 0; k < 16; k++) {
            uint64_t by = ocerz_ld(r + (uint64_t)k, 1);
            *q++ = ' ';
            *q++ = "0123456789abcdef"[(by >> 4) & 0xf];
            *q++ = "0123456789abcdef"[by & 0xf];
        }
        *q++ = '\n';
        write(2, x, (size_t)(q - x));
    }
}

static void wild_dump(void)
{
    ocerz_cpu_dump(g_cur_cpu, stderr);
    uint64_t rsp = g_cur_cpu->gpr[OCERZ_RSP];
    fprintf(stderr, "ocerz: WILD-STACK rsp=%#llx:", (unsigned long long)rsp);
    for (int i = 0; i < 24; i++)
        fprintf(stderr, " %#llx", ocerz_addr_readable(rsp + 8 * (uint64_t)i) ? (unsigned long long)ocerz_ld(rsp + 8 * (uint64_t)i, 8) : 0ull);
    fprintf(stderr, "\nocerz: WILD-RIPHIST:");
    for (int i = 1; i <= 16; i++)
        fprintf(stderr, " %#llx", (unsigned long long)g_riphist[(g_riphist_n - (unsigned)i) & 31]);
    fprintf(stderr, "\n");
}

/* The standard error ocerz started with.  A guest shares the process's descriptors and, in native mode, its
 * stdio, so a program that turns its standard error into a pipe of its own (HandBrake's activity log) took
 * ocerz's report of a fatal fault with it, and a report written through a stderr that faults faulted again
 * inside the report, until the signal stack ran out.  A fatal report goes to a duplicate of descriptor 2 taken
 * before the guest ran (ocerz_diag_init, from main), and a fault while writing it ends the process at once. */
static int g_diag_fd = -1;

void ocerz_diag_init(void)
{
    if (g_diag_fd < 0)
        g_diag_fd = fcntl(2, F_DUPFD_CLOEXEC, 64);
    if (!ocerz_stderr && (ocerz_stderr = fdopen(2, "w")) != NULL)
        setvbuf(ocerz_stderr, NULL, _IONBF, 0);
}

static FILE *diag_stream(void)
{
    static FILE *f;
    if (!f && g_diag_fd >= 0)
        f = fdopen(g_diag_fd, "w");
    return f ? f : stderr;
}

/* OCERZ_ABORT_REPORT=1: an abort, which host code reaches without a word (an assertion in a framework, an uncaught
 * exception with its log gone), names the host frames it came from and the guest instruction its thread was at, then
 * aborts as before. */
static void abort_report(int sig, siginfo_t *si, void *ctx)
{
    (void)si;
    (void)ctx;
    FILE *out = diag_stream();
    void *frames[48];
    int n = backtrace(frames, 48);
    OcerzCPU *cpu = ocerz_vm_current_cpu();
    fprintf(out, "ocerz: abort on thread %u, guest rip %#llx\n", (unsigned)pthread_mach_thread_np(pthread_self()),
            cpu ? (unsigned long long)cpu->rip : 0ull);
    for (int i = 1; i < n; i++) {
        Dl_info di;
        if (dladdr(frames[i], &di) && di.dli_fname)
            fprintf(out, "ocerz:   %s %s+%#lx\n", strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname,
                    di.dli_sname ? di.dli_sname : "?", (unsigned long)((char *)frames[i] - (char *)(di.dli_saddr ? di.dli_saddr : di.dli_fbase)));
        else
            fprintf(out, "ocerz:   %p\n", frames[i]);
    }
    fflush(out);
    signal(sig, SIG_DFL);
    raise(sig);
}

int (*ocerz_engine_fault)(int sig, siginfo_t *si, void *uc);
int (*ocerz_engine_async)(void *uc);
void (*ocerz_engine_invalidate)(uint64_t addr, uint64_t len);
void (*ocerz_engine_ldt)(uint32_t index, uint64_t desc);
int (*ocerz_engine_gprs_at)(OcerzCPU *cpu, const void *host_state, uint64_t out[16]);
void (*ocerz_engine_cpuid)(uint32_t leaf, uint32_t subleaf, uint32_t out[4]);
int (*ocerz_engine_pc_in_code)(const void *pc);

static void crash_handler(int sig, siginfo_t *si, void *ctx)
{
    static __thread volatile int depth;

    if (ocerz_engine_fault && ocerz_engine_fault(sig, si, ctx))
        return;

    int align_fault = 0;
    if (sig == SIGSEGV || sig == SIGBUS) {
        const ucontext_t *luc = (const ucontext_t *)ctx;
        uint64_t lesr = luc ? luc->uc_mcontext->__es.__esr : 0;
        align_fault = sig == SIGBUS && (lesr & 0x3f) == 0x21;
        if (!align_fault && ocerz_cache_lazy_fault((uintptr_t)si->si_addr))
            return;
    }
    if (ocerz_jit_decode_recover) {
        if (ocerz_jit_wx_open)
            pthread_jit_write_protect_np(0);
        siglongjmp(*ocerz_jit_decode_recover, 1);
    }
    if (ocerz_internal_thread && (sig == SIGSEGV || sig == SIGBUS)) {
        /* ocerz's own thread: no guest to hand it to, and ended quietly it would keep the JIT lock it may hold,
           and every guest thread would wait for it forever */
        char b[320], *p = b;
        p = str_into(p, "ocerz: internal error: fault on ocerz's ");
        p = str_into(p, ocerz_internal_thread);
        p = str_into(p, " thread at host pc ");
        p = hex_into(p, ctx ? (uint64_t)((const ucontext_t *)ctx)->uc_mcontext->__ss.__pc : 0);
        p = str_into(p, " addr ");
        p = hex_into(p, (uint64_t)(uintptr_t)si->si_addr);
        p = str_into(p, "\n");
        write(2, b, (size_t)(p - b));
        signal(sig, SIG_DFL);   /* the instruction faults again, and the process ends with the system's report */
        return;
    }
    if ((sig == SIGSEGV || sig == SIGBUS) && ctx && ocerz_mode == OCERZ_MODE_NATIVE) {
        ucontext_t *suc = (ucontext_t *)ctx;
        uint64_t spc = suc->uc_mcontext->__ss.__pc;
        if ((uint64_t)(uintptr_t)si->si_addr == spc &&
            ocerz_objcbridge_swift_destroy_fault(spc, suc->uc_mcontext->__ss.__x[20])) {
            suc->uc_mcontext->__ss.__x[0] = suc->uc_mcontext->__ss.__x[20];
            suc->uc_mcontext->__ss.__x[1] = spc;
            suc->uc_mcontext->__ss.__pc = (uint64_t)(uintptr_t)ocerz_objcbridge_swift_destroy;
            return;
        }
    }
    if ((sig == SIGSEGV || sig == SIGBUS) && !align_fault && g_vm &&
        ocerz_host_in_guest_space(si->si_addr)) {
        static __thread uint64_t last_alias_page;
        uint64_t ga = ocerz_h2g(si->si_addr);
        uint64_t page = ga & ~0x3fffull;
        if (ga < OCERZ_LOW_LIMIT && page != last_alias_page && !ocerz_addr_readable(ga)) {
            extern int ocerz_host_region_is_device(uint64_t, int *);
            extern int ocerz_alias_raw_region(OcerzVM *, uint64_t);
            int hprot = 0;
            if (ocerz_host_region_is_device(ga, &hprot)) {
                last_alias_page = page;
                if (ocerz_alias_raw_region(g_vm, ga) == 0 && ocerz_addr_readable(ga)) {
                    if (g_sigtrace) {
                        char ab[120]; char *w = ab;
                        w = str_into(w, "ocerz: RAWALIAS-ON-FAULT gaddr=");
                        w = hex_into(w, ga);
                        w = str_into(w, "\n");
                        write(2, ab, (size_t)(w - ab));
                    }
                    return;
                }
            }
        }
    }

    if ((sig == SIGSEGV || sig == SIGBUS) && depth == 0 && g_cur_cpu && g_sig_recover && ctx) {
        const ucontext_t *uc = (const ucontext_t *)ctx;
        const uint32_t *hpc = (const uint32_t *)(uintptr_t)uc->uc_mcontext->__ss.__pc;
        struct OcerzVM *fvm = g_cur_cpu->vm;
        if (fvm && ocerz_jit_pc_in_arena(fvm, hpc) && (*hpc & 0xffff83e0u) == 0xa9bf03e0u &&
            (uint64_t)(uintptr_t)si->si_addr - (uc->uc_mcontext->__ss.__sp - 16) < 32) {
            depth = 1;
            ocerz_jit_fault_recover_regs(fvm, hpc, uc->uc_mcontext->__ss.__x, g_cur_cpu);
            ocerz_jit_fault_recover_xmm(fvm, hpc, uc->uc_mcontext->__ns.__v, g_cur_cpu);
            ocerz_jit_fault_recover_flags(fvm, hpc, g_cur_cpu);
            ocerz_flags_materialize(g_cur_cpu);
            uint64_t jrip;
            if (ocerz_jit_fault_rip(fvm, hpc, &jrip)) {
                g_cur_cpu->rip = jrip;
                g_cur_cpu->sig_repeat = 0;
                g_cur_cpu->interp_once = 1;
                if (ENV_SET("OCERZ_RASLOG"))
                    fprintf(stderr, "ocerz: host RAS overflow[%d] at rip=%#llx sp=%#llx: CALL via interpreter\n",
                            (int)getpid(), (unsigned long long)jrip, (unsigned long long)uc->uc_mcontext->__ss.__sp);
                ocerz_recov_note(1, jrip);
                depth = 0;
                siglongjmp(*g_sig_recover, 1);
            }
            depth = 0;
        }
    }

    if (align_fault && depth == 0 && ctx) {
        const ucontext_t *uc = (const ucontext_t *)ctx;
        const void *hpc = (const void *)(uintptr_t)uc->uc_mcontext->__ss.__pc;
        struct OcerzVM *pvm = g_cur_cpu ? g_cur_cpu->vm : g_vm;
        if (pvm && ocerz_jit_pc_in_arena(pvm, hpc)) {
            int hp = ocerz_jit_hotpatch_align(pvm, hpc);
            if (hp) {
                if (ENV_SET("OCERZ_ALFAULTLOG"))
                    fprintf(stderr, "ocerz: ALFAULT hotpatch=%d hpc=%p addr=%p\n", hp, hpc, si->si_addr);
                return;
            }
        }
    }
    if (align_fault && depth == 0 && g_cur_cpu && g_sig_recover && ctx) {
        const ucontext_t *uc = (const ucontext_t *)ctx;
        const void *hpc = (const void *)(uintptr_t)uc->uc_mcontext->__ss.__pc;
        struct OcerzVM *fvm = g_cur_cpu->vm;
        if (fvm && ocerz_jit_pc_in_arena(fvm, hpc)) {
            depth = 1;
            ocerz_jit_fault_recover_regs(fvm, hpc, uc->uc_mcontext->__ss.__x, g_cur_cpu);
            ocerz_jit_fault_recover_xmm(fvm, hpc, uc->uc_mcontext->__ns.__v, g_cur_cpu);
            ocerz_jit_fault_recover_flags(fvm, hpc, g_cur_cpu);
            ocerz_flags_materialize(g_cur_cpu);
            uint64_t jrip;
            if (ocerz_jit_fault_rip(fvm, hpc, &jrip) &&
                ocerz_jit_note_align_fault(fvm, hpc, jrip)) {
                g_cur_cpu->rip = jrip;
                g_cur_cpu->sig_repeat = 0;
                g_cur_cpu->interp_once = 1;
                if (ENV_SET("OCERZ_ALFAULTLOG"))
                    fprintf(stderr, "ocerz: ALFAULT[%d] rip=%#llx addr=%p\n", (int)getpid(), (unsigned long long)jrip, si->si_addr);
                ocerz_recov_note(2, jrip);
                depth = 0;
                siglongjmp(*g_sig_recover, 1);
            }
            depth = 0;
        }
    }

    if ((sig == SIGSEGV || sig == SIGBUS) && !align_fault && depth == 0 &&
        g_cur_cpu && g_sig_recover && ctx) {
        const ucontext_t *uc = (const ucontext_t *)ctx;
        uint64_t esr = uc->uc_mcontext->__es.__esr;
        uint32_t ec = (uint32_t)((esr >> 26) & 0x3f);
        int armed_hit = 0;
        static __thread uint64_t retry_addr;
        static __thread int retry_n;
        if (ec != 0x20 && ec != 0x21 && (esr & (1u << 6)) &&
            (ocerz_cache_write_fault((uintptr_t)si->si_addr) ||
             (host_addr_is_guest_page(si->si_addr) &&
              (armed_hit = ocerz_mem_exec_write_fault(ocerz_h2g(si->si_addr))) != 0 &&
              (armed_hit != 2 ||
               (retry_addr == (uint64_t)(uintptr_t)si->si_addr ? ++retry_n : (retry_n = 1, retry_addr = (uint64_t)(uintptr_t)si->si_addr, 1)) <= 4)))) {
            if (armed_hit != 2) retry_n = 0;
            struct OcerzVM *fvm = g_cur_cpu->vm;
            const void *hpc = (const void *)(uintptr_t)uc->uc_mcontext->__ss.__pc;
            uint64_t page = ocerz_h2g(si->si_addr) & ~(OCERZ_HOST_PAGE_SIZE - 1);
            uint64_t jrip = 0;
            int in_jit = fvm && ocerz_jit_pc_in_arena(fvm, hpc) &&
                         ocerz_jit_fault_rip(fvm, hpc, &jrip);
            if (in_jit) {
                depth = 1;
                ocerz_jit_fault_recover_regs(fvm, hpc, uc->uc_mcontext->__ss.__x, g_cur_cpu);
                ocerz_jit_fault_recover_xmm(fvm, hpc, uc->uc_mcontext->__ns.__v, g_cur_cpu);
                ocerz_jit_fault_recover_flags(fvm, hpc, g_cur_cpu);
                ocerz_flags_materialize(g_cur_cpu);
            }
            if (armed_hit != 2)
                ocerz_jit_invalidate_range(fvm, page, OCERZ_HOST_PAGE_SIZE);
            if (ENV_SET("OCERZ_CACHEPATCHLOG"))
                fprintf(stderr, "ocerz: CACHEPATCH[%d] rip=%#llx addr=%p injit=%d\n",
                        (int)getpid(), (unsigned long long)jrip, si->si_addr, in_jit);
            if (in_jit) {
                g_cur_cpu->rip = jrip;
                g_cur_cpu->sig_repeat = 0;
                ocerz_recov_note(7, jrip);
                depth = 0;
                siglongjmp(*g_sig_recover, 1);
            }
            return;
        }
    }

    if ((sig == SIGSEGV || sig == SIGBUS) && !align_fault && depth == 0 && ctx &&
        !(g_cur_cpu && g_sig_recover) && g_vm && host_addr_is_guest_page(si->si_addr)) {
        const ucontext_t *uc = (const ucontext_t *)ctx;
        uint64_t esr = uc->uc_mcontext->__es.__esr;
        uint32_t ec = (uint32_t)((esr >> 26) & 0x3f);
        if (ec != 0x20 && ec != 0x21 && (esr & (1u << 6))) {
            uint64_t ga = ocerz_h2g(si->si_addr);
            int h = ocerz_mem_exec_write_fault(ga);
            if (h == 1)
                ocerz_jit_invalidate_range(g_vm, ga & ~(OCERZ_HOST_PAGE_SIZE - 1), OCERZ_HOST_PAGE_SIZE);
            if (h)
                return;
        }
    }

    if ((sig == SIGSEGV || sig == SIGBUS) && ctx && ocerz_mode != OCERZ_MODE_NATIVE) {
        ucontext_t *luc = (ucontext_t *)ctx;
        uint64_t lpc = luc->uc_mcontext->__ss.__pc, llr = luc->uc_mcontext->__ss.__lr;
        if (ocerz_leaf_site(lpc, llr) != lpc) {
            luc->uc_mcontext->__ss.__x[9] = 1;
            luc->uc_mcontext->__ss.__pc = llr & 0x0000ffffffffffffull;
            return;
        }
    }

    if (sig == SIGSEGV || sig == SIGBUS) {
        const struct OcerzBridgeFrame *bf = ocerz_bridge_in_flight();
        if (bf) {
            /* native code that jumped straight into guest code runs it as a callback instead (src/abi.c) */
            const ucontext_t *juc = (const ucontext_t *)ctx;
            uint64_t to = 0;
            if (ocerz_mode == OCERZ_MODE_NATIVE && juc && si->si_addr &&
                juc->uc_mcontext->__ss.__pc == (uint64_t)(uintptr_t)si->si_addr &&
                ocerz_host_in_guest_space(si->si_addr) &&
                ocerz_abi_bounce_from_fault(ocerz_h2g(si->si_addr), &to)) {
                ((ucontext_t *)ctx)->uc_mcontext->__ss.__pc = to;
                return;
            }
            static volatile int reporting;
            if (reporting++)
                _exit(139);
            FILE *out = diag_stream();
            const ucontext_t *buc = (const ucontext_t *)ctx;
            uint64_t bpc = buc ? buc->uc_mcontext->__ss.__pc : 0;
            const char *blib = bf->lib ? bf->lib : "?";
            const char *bsym = bf->sym ? bf->sym : "?";
            const char *bsig = bf->sig ? bf->sig : "?";
            fprintf(out,
                    "ocerz: BRIDGE-FAULT[%d] %s inside a bridged call, not in guest code\n",
                    (int)getpid(), sig == SIGBUS ? "SIGBUS" : "SIGSEGV");
            fprintf(out,
                    "ocerz:   call=%s:%s sig='%s' host_fn=%p depth=%d\n",
                    blib, bsym, bsig, (void *)(uintptr_t)bf->host_fn, bf->depth);
            fprintf(out,
                    "ocerz:   fault_addr=%p host_pc=%#llx guest_rip=%#llx\n",
                    si->si_addr, (unsigned long long)bpc,
                    (unsigned long long)(g_cur_cpu ? g_cur_cpu->cur_rip : 0));
            {
                uint64_t rip = g_cur_cpu ? g_cur_cpu->cur_rip : 0;
                uint64_t rbase = 0, fbase = 0;
                const char *rname = rip ? ocerz_dyld_name_for_addr(rip, &rbase) : NULL;
                uint64_t fga = ocerz_host_in_guest_space(si->si_addr) ? ocerz_h2g(si->si_addr) : 0;
                const char *fname = fga ? ocerz_dyld_name_for_addr(fga, &fbase) : NULL;
                if (rname)
                    fprintf(out, "ocerz:   guest_rip is %s+%#llx\n", rname,
                            (unsigned long long)(rip - rbase));
                if (fname)
                    fprintf(out, "ocerz:   fault_addr is %s+%#llx\n", fname,
                            (unsigned long long)(fga - fbase));
                if (buc) {
                    Dl_info di;
                    uint64_t lr = buc->uc_mcontext->__ss.__lr;
                    if (dladdr((void *)(uintptr_t)lr, &di) && di.dli_sname)
                        fprintf(out, "ocerz:   host_lr=%#llx %s in %s\n", (unsigned long long)lr,
                                di.dli_sname, di.dli_fname ? di.dli_fname : "?");
                    else
                        fprintf(out, "ocerz:   host_lr=%#llx\n", (unsigned long long)lr);
                }
            }
            if (bpc && (void *)(uintptr_t)bpc == si->si_addr && ocerz_host_in_guest_space(si->si_addr))
                fprintf(out,
                        "ocerz:   cause: native code jumped to %#llx, which is guest memory: it was handed"
                        " an x86 function pointer no crossing converted\n",
                        (unsigned long long)ocerz_h2g(si->si_addr));
            else if (ocerz_host_in_guest_space(si->si_addr))
                fprintf(out,
                        "ocerz:   cause: the fault address is in guest space, so the guest passed a bad"
                        " pointer to %s (guest addr %#llx)\n"
                        "ocerz:   note: in the identity map native mode uses that test is one upper bound,"
                        " so it is strong evidence and not proof\n",
                        bsym, (unsigned long long)ocerz_h2g(si->si_addr));
            else
                fprintf(out,
                        "ocerz:   cause: the fault address is outside guest space, so ocerz marshalled"
                        " this crossing wrong; the guest's arguments are not implicated\n");
            fprintf(out,
                    "ocerz:   a native frame cannot be resumed or unwound, so the process stops here\n");
            fflush(out);
            _exit(139);
        }
    }

    if (depth == 0 && g_cur_cpu && g_sig_recover &&
        ocerz_host_in_guest_space(si->si_addr)) {
        depth = 1;
        const ucontext_t *uc = (const ucontext_t *)ctx;
        const void *hpc = uc ? (const void *)(uintptr_t)ocerz_leaf_site(uc->uc_mcontext->__ss.__pc,
                                                                       uc->uc_mcontext->__ss.__lr)
                             : NULL;
        struct OcerzVM *fvm = g_cur_cpu->vm;
        if (hpc && fvm)
            hpc = ocerz_jit_arm_site(fvm, hpc);
        int in_jit = hpc && fvm && ocerz_jit_pc_in_arena(fvm, hpc);
        if (in_jit) {
            uint64_t hx[29];
            memcpy(hx, uc->uc_mcontext->__ss.__x, sizeof hx);
            ocerz_leaf_guest_args(uc->uc_mcontext->__ss.__pc, uc->uc_mcontext->__ss.__lr, ocerz_low_base != 0, hx);
            ocerz_jit_fault_recover_regs(fvm, hpc, hx, g_cur_cpu);
            ocerz_jit_fault_recover_xmm(fvm, hpc,
                uc->uc_mcontext->__ns.__v, g_cur_cpu);
            ocerz_jit_fault_recover_flags(fvm, hpc, g_cur_cpu);
        }

        ocerz_flags_materialize(g_cur_cpu);

        uint64_t fault_rip = g_cur_cpu->cur_rip;
        int rip_exact = 1;
        {
            if (in_jit) {

                uint64_t jrip;
                if (ocerz_jit_fault_rip(fvm, hpc, &jrip))
                    fault_rip = jrip;
                else
                    rip_exact = 0;
            }

        }
        /* An access translated with the orr alone (src/jit.c, "an orr for a guard") met an address above the low
           window that lacks its bit: what faulted is that address plus the window's base.  The instruction is
           marked, its block retired, and it runs once in the interpreter, which forms the address in full; if
           the address is bad in its own right, that is where the guest's fault is then taken. */
        if (in_jit && rip_exact && ocerz_low_spec_ok && ocerz_guest_base == 0) {
            uint64_t ha = (uint64_t)(uintptr_t)si->si_addr;
            /* in what is kept unmapped for this (ocerz_mem_init_low_shadow) nothing else can fault; anywhere else
               above the window it counts only in a block that has such an access */
            int kept = ha - (ocerz_low_base + OCERZ_LOW_LIMIT) < ocerz_low_base - OCERZ_LOW_LIMIT ||
                       ha - (0x600000000000ull + ocerz_low_base) < (64ull << 30);
            if ((ha & ocerz_low_base) && ha - ocerz_low_base >= OCERZ_LOW_LIMIT && ha < OCERZ_TOP_LO &&
                ocerz_jit_note_lowspec_fault(fvm, hpc, fault_rip, ha, kept)) {
                g_cur_cpu->rip = fault_rip;
                g_cur_cpu->sig_repeat = 0;
                g_cur_cpu->interp_once = 1;
                ocerz_recov_note(4, fault_rip);
                depth = 0;
                siglongjmp(*g_sig_recover, 1);
            }
        }
        uint64_t gs = g_cur_cpu->gs_base;
        uint64_t gaddr = ocerz_h2g(si->si_addr);
        int code = ocerz_addr_committed(gaddr) == 1 ? 2 : 1;

        uint64_t esr = ctx ? ((const ucontext_t *)ctx)->uc_mcontext->__es.__esr : 0;
        uint32_t ec = (uint32_t)((esr >> 26) & 0x3f);
        int is_fetch = (ec == 0x20 || ec == 0x21);
        int is_write = !is_fetch && (esr & (1u << 6)) != 0;
        uint32_t err = 0x4u;
        if (code == 2) err |= 0x1u;
        if (is_write) err |= 0x2u;
        if (is_fetch) err |= 0x10u;

        if (gaddr != g_cur_cpu->sig_last_fault) {
            g_cur_cpu->sig_last_fault = gaddr;
            g_cur_cpu->sig_repeat = 0;
        }
        /* A fault at one address again and again is a loop only under Wine, whose foreign workers fault on a
         * dispatcher state they cannot repair.  Any other program with a handler is entitled to fault there as
         * often as it likes: a garbage collector's write barrier or a safepoint poll protects a page, takes the
         * fault, unprotects it and goes on, and a Mac delivers every one of them. */
        int looping = ++g_cur_cpu->sig_repeat > OCERZ_SIG_MAX_REPEAT && ocerz_wine_process;

        int no_wine_teb = g_cur_cpu->sig_altstack_sp == 0;
        if (!no_wine_teb) {
            uint64_t sb = g_cur_cpu->gpr[OCERZ_RSP] & ~0xffffull;
            if (ocerz_addr_readable(sb) &&
                ocerz_addr_committed(ocerz_ld(sb, 8)) != 1)
                no_wine_teb = 1;
        }
        if (looping && no_wine_teb) {
            {
                char wb[200];
                char *w = wb;
                w = str_into(w, "ocerz: gs0x320 WORKER-TERMINATE pid=");
                w = hex_into(w, (uint64_t)getpid());
                w = str_into(w, " gaddr=");
                w = hex_into(w, gaddr);
                w = str_into(w, " gs=");
                w = hex_into(w, gs);
                w = str_into(w, " icount=");
                w = hex_into(w, g_vm ? g_vm->insn_count : 0);
                w = str_into(w, "\n");
                write(2, wb, (size_t)(w - wb));
            }
            g_cur_cpu->terminated = 1;
            ocerz_recov_note(3, g_cur_cpu->rip);
            depth = 0;
            siglongjmp(*g_sig_recover, 1);
        }

        {
            static int rewind_off = -1;
            if (rewind_off < 0)
                rewind_off = getenv("OCERZ_NO_RIP_REWIND") ? 1 : 0;
            if (rip_exact && !rewind_off)
                g_cur_cpu->rip = fault_rip;
        }
        {
            static int faultlog = -1;
            if (faultlog < 0)
                faultlog = getenv("OCERZ_FAULTLOG") ? 1 : 0;
            if (faultlog) {
                uint64_t rb = 0, rs = 0;
                unsigned hp = ocerz_host_region_prot(gaddr, &rb, &rs);
                char fb[384];
                char *f = fb;
                f = str_into(f, "ocerz: FAULT-MAP addr=");
                f = hex_into(f, gaddr);
                f = str_into(f, " owned=");
                f = hex_into(f, (uint64_t)(int64_t)ocerz_addr_committed(gaddr));
                f = str_into(f, " slot_prot=");
                f = hex_into(f, (uint64_t)(int64_t)ocerz_addr_prot(gaddr));
                f = str_into(f, " host_prot=");
                f = hex_into(f, hp);
                f = str_into(f, " region=");
                f = hex_into(f, rb);
                f = str_into(f, "+");
                f = hex_into(f, rs);
                f = str_into(f, " rip=");
                f = hex_into(f, g_cur_cpu->rip);
                f = str_into(f, " hpc=");
                f = hex_into(f, (uint64_t)(uintptr_t)hpc);
                f = str_into(f, " hinsn=");
                f = hex_into(f, hpc ? *(const uint32_t *)hpc : 0);
                f = str_into(f, " esr=");
                f = hex_into(f, esr);
                f = str_into(f, " host_addr=");
                f = hex_into(f, (uint64_t)(uintptr_t)si->si_addr);
                f = str_into(f, " pinned=");
                f = hex_into(f, (uint64_t)ocerz_pinned_page(gaddr));
                f = str_into(f, " pid=");
                f = hex_into(f, (uint64_t)getpid());
                f = str_into(f, "\n");
                write(2, fb, (size_t)(f - fb));
                if (in_jit && uc) {
                    OcerzJitFaultInfo ji;
                    if (ocerz_jit_fault_info(fvm, hpc, &ji)) {
                        char jb[640];
                        char *j = jb;
                        j = str_into(j, "ocerz: JITFAULT block=");
                        j = hex_into(j, ji.block_rip);
                        j = str_into(j, " insn=");
                        j = hex_into(j, ji.insn_rip);
                        j = str_into(j, " idx=");
                        j = hex_into(j, (uint64_t)(uint32_t)ji.insn_index);
                        j = str_into(j, " hoff=");
                        j = hex_into(j, ji.host_word);
                        j = str_into(j, " class=");
                        j = hex_into(j, ji.pin_class);
                        j = str_into(j, " pins=");
                        j = hex_into(j, ji.n_pinned);
                        for (int i = 0; i < ji.n_pinned; i++) {
                            j = str_into(j, " x");
                            j = hex_into(j, (uint64_t)(21 + i));
                            j = str_into(j, "/g");
                            j = hex_into(j, ji.host_holds[i]);
                            j = str_into(j, "=");
                            j = hex_into(j,
                                uc->uc_mcontext->__ss.__x[21 + i]);
                        }
                        j = str_into(j, "\n");
                        write(2, jb, (size_t)(j - jb));
                    }
                }
            }
        }
        if (in_jit && rip_exact && ocerz_guest_base == 0 &&
            ((ocerz_commpage && gaddr >= OCERZ_COMMPAGE_LO && gaddr < OCERZ_COMMPAGE_HI) ||
             (ocerz_low_base && gaddr >= OCERZ_TOP_LO && gaddr < OCERZ_COMMPAGE_HI &&
              (uint64_t)(uintptr_t)si->si_addr == gaddr)) &&
            ocerz_jit_note_commpage_fault(fvm, hpc, fault_rip)) {
            g_cur_cpu->rip = fault_rip;
            g_cur_cpu->sig_repeat = 0;
            g_cur_cpu->interp_once = 1;
            if (ENV_SET("OCERZ_CPFAULTLOG")) {
                fprintf(stderr, "ocerz: CPFAULT rip=%#llx gaddr=%#llx\n", (unsigned long long)fault_rip, (unsigned long long)gaddr);
                ocerz_cpu_dump(g_cur_cpu, stderr);
            }
            ocerz_recov_note(4, fault_rip);
            depth = 0;
            siglongjmp(*g_sig_recover, 1);
        }
        if (in_jit && rip_exact && ocerz_jit_fault_pair(hpc)) {
            g_cur_cpu->rip = fault_rip;
            g_cur_cpu->sig_repeat = 0;
            g_cur_cpu->interp_once = 1;
            ocerz_recov_note(8, fault_rip);
            depth = 0;
            siglongjmp(*g_sig_recover, 1);
        }
        uint64_t fault_rsp = g_cur_cpu->gpr[OCERZ_RSP];
        static int fault_dreg = -2;
        if (fault_dreg == -2) { const char *e = getenv("OCERZ_FAULTDUMP"); fault_dreg = e ? atoi(e) : -1; }
        uint64_t fault_dumpval = (fault_dreg >= 0 && fault_dreg < 16) ? g_cur_cpu->gpr[fault_dreg] : 0;
        int delivered = looping ? 0
                       : ocerz_signal_deliver(g_cur_cpu, SIGSEGV, gaddr, code, err);
        if (g_winefaultlog && delivered && g_cur_cpu->sig_altstack_sp != 0) {
            int teb_committed = gs <= UINT64_MAX - 16 &&
                                ocerz_addr_readable(gs + 8) &&
                                ocerz_addr_readable(gs + 16);
            uint64_t stack_base = teb_committed ? ocerz_ld(gs + 8, 8) : 0;
            uint64_t stack_limit = teb_committed ? ocerz_ld(gs + 16, 8) : 0;
            char wb[512];
            char *w = wb;
            w = str_into(w, "ocerz: WINEFAULT[");
            w = hex_into(w, (uint64_t)getpid());
            w = str_into(w, "] host_sig=");
            w = hex_into(w, (uint64_t)sig);
            w = str_into(w, " addr=");
            w = hex_into(w, gaddr);
            w = str_into(w, " rip=");
            w = hex_into(w, fault_rip);
            w = str_into(w, " gs=");
            w = hex_into(w, gs);
            w = str_into(w, " rsp=");
            w = hex_into(w, fault_rsp);
            w = str_into(w, " TEB+8.StackBase=");
            w = hex_into(w, stack_base);
            w = str_into(w, " TEB+16.StackLimit=");
            w = hex_into(w, stack_limit);
            w = str_into(w, " teb_committed=");
            w = hex_into(w, (uint64_t)teb_committed);
            w = str_into(w, " low_base=");
            w = hex_into(w, ocerz_low_base);
            w = str_into(w, " h2g(rsp)=");
            w = hex_into(w, ocerz_h2g((const void *)(uintptr_t)fault_rsp));
            w = str_into(w, "\n");
            write(2, wb, (size_t)(w - wb));
            {
                char tb[1024];
                char *t = tb;
                t = str_into(t, "ocerz: WINEFAULT-TSD cpu#");
                t = hex_into(t, (uint64_t)g_cur_cpu->cpu_number);
                t = str_into(t, " host_tid=");
                {
                    uint64_t htid = 0;
                    pthread_threadid_np(NULL, &htid);
                    t = hex_into(t, htid);
                }
                for (int k = 0; k < 24; k++) {
                    uint64_t v = 0;
                    mach_vm_size_t got = 0;
                    if (mach_vm_read_overwrite(mach_task_self(), (mach_vm_address_t)(uintptr_t)ocerz_g2h(gs + 8u * (unsigned)k), 8,
                                               (mach_vm_address_t)(uintptr_t)&v, &got) != KERN_SUCCESS)
                        break;
                    t = str_into(t, " ");
                    t = hex_into(t, v);
                }
                t = str_into(t, "\n");
                write(2, tb, (size_t)(t - tb));
            }
            {
                int dreg = fault_dreg;
                if (dreg >= 0 && dreg < 16) {
                    uint64_t base = (fault_dumpval & ~0xfull) - 0x40;
                    static char db[4096];
                    char *q = db;
                    q = str_into(q, "ocerz: FAULTDUMP reg=");
                    q = hex_into(q, (uint64_t)dreg);
                    q = str_into(q, " val=");
                    q = hex_into(q, fault_dumpval);
                    q = str_into(q, "\n");
                    for (uint64_t o = 0; o < 0x140; o += 0x10) {
                        q = str_into(q, "  ");
                        q = hex_into(q, base + o);
                        q = str_into(q, ":");
                        for (int k = 0; k < 16; k += 8) {
                            q = str_into(q, " ");
                            if (ocerz_addr_readable(base + o + (uint64_t)k) && ocerz_addr_readable(base + o + (uint64_t)k + 7))
                                q = hex_into(q, ocerz_ld(base + o + (uint64_t)k, 8));
                            else q = str_into(q, "????????");
                        }
                        q = str_into(q, "\n");
                    }
                    write(2, db, (size_t)(q - db));
                }
            }
            {
                static char sb[2048];
                char *q = sb;
                q = str_into(q, "ocerz: WINEFAULT-SCAN rsp=");
                q = hex_into(q, fault_rsp);
                q = str_into(q, ":");
                int printed = 0;
                for (uint64_t o = 0; o < 0x3000 && printed < 40 && q < sb + sizeof sb - 48; o += 8) {
                    if (!ocerz_addr_readable(fault_rsp + o)) break;
                    uint64_t v = ocerz_ld(fault_rsp + o, 8);
                    int codey = (v >= 0x6fff00000000ull && v < 0x7ffc00000000ull) ||
                                (v >= 0x100000000ull && v < 0x200000000ull);
                    if (codey) { q = str_into(q, " +"); q = hex_into(q, o); q = str_into(q, ":"); q = hex_into(q, v); printed++; }
                }
                q = str_into(q, "\n");
                write(2, sb, (size_t)(q - sb));
            }
        }
        if (g_sigtrace) {
            char tb[256];
            char *t = tb;
            t = str_into(t, delivered ? "ocerz: SIG[" : "ocerz: SIGNH[");
            t = hex_into(t, (uint64_t)getpid());
            t = str_into(t, "] deliver addr=");
            t = hex_into(t, gaddr);
            t = str_into(t, " rip=");
            t = hex_into(t, fault_rip);
            t = str_into(t, " gs=");
            t = hex_into(t, gs);
            t = str_into(t, gaddr == gs - 8 ? " [==gs-8]" : "");
            t = str_into(t, " comm(addr)=");
            t = hex_into(t, (uint64_t)(int64_t)ocerz_addr_committed(gaddr));
            t = str_into(t, " comm(gs)=");
            t = hex_into(t, (uint64_t)(int64_t)ocerz_addr_committed(gs));
            t = str_into(t, " ->tramp=");
            t = hex_into(t, delivered ? g_cur_cpu->rip : 0);
            t = str_into(t, " icount=");
            t = hex_into(t, g_vm ? g_vm->insn_count : 0);
            t = str_into(t, "\n");
            write(2, tb, (size_t)(t - tb));
            {
                char bb[640]; char *w = bb;
                uint64_t ib = 0; const char *in = ocerz_dyld_name_for_addr(gaddr, &ib);
                w = str_into(w, "ocerz:   addr-image=");
                w = str_into(w, in ? in : "<none>");
                w = str_into(w, " bt:");
                uint64_t fp = g_cur_cpu->gpr[OCERZ_RBP];
                for (int d = 0; d < 12 && fp > 0x1000 && ocerz_addr_readable(fp + 8) && w < bb + 560; d++) {
                    w = str_into(w, " ");
                    w = hex_into(w, ocerz_ld(fp + 8, 8));
                    uint64_t nf = ocerz_addr_readable(fp) ? ocerz_ld(fp, 8) : 0;
                    if (nf <= fp) break;
                    fp = nf;
                }
                w = str_into(w, "\n");
                write(2, bb, (size_t)(w - bb));
            }
            if (fault_rip != 0) {
                char xb[200];
                char *x = xb;
                x = str_into(x, "ocerz:   insn@");
                x = hex_into(x, fault_rip);
                x = str_into(x, " =");
                for (int i = -3; i < 12; i++) {
                    uint64_t b = ocerz_ld(fault_rip + (uint64_t)(int64_t)i, 1);
                    *x++ = ' ';
                    *x++ = "0123456789abcdef"[(b >> 4) & 0xf];
                    *x++ = "0123456789abcdef"[b & 0xf];
                }
                x = str_into(x, "\n");
                write(2, xb, (size_t)(x - xb));
            } else {
                char xb[512];
                char *x = xb;
                x = str_into(x, "ocerz:   rip0 hist:");
                for (int i = 2; i <= 24; i++) {
                    x = str_into(x, " ");
                    x = hex_into(x, g_riphist[(g_riphist_n - (unsigned)i) & 31]);
                }
                x = str_into(x, "\n");
                write(2, xb, (size_t)(x - xb));
            }
            {

                char gb[256];
                char *g = gb;
                static const char *nm[] = {"rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi",
                                           "r8","r9","r10","r11","r12","r13","r14","r15"};
                g = str_into(g, "ocerz:   gpr");
                for (int i = 0; i < 16; i++) {
                    g = str_into(g, " ");
                    g = str_into(g, nm[i]);
                    g = str_into(g, "=");
                    g = hex_into(g, g_cur_cpu->gpr[i]);
                }
                g = str_into(g, "\n");
                write(2, gb, (size_t)(g - gb));
            }
            {

                static const int regs[] = {OCERZ_RSI, OCERZ_R12, OCERZ_R11};
                static const char *rn[] = {"rsi","r12","r11"};
                for (int k = 0; k < 3; k++) {
                    uint64_t b = g_cur_cpu->gpr[regs[k]];
                    char mb[256]; char *m = mb;
                    m = str_into(m, "ocerz:   mem["); m = str_into(m, rn[k]);
                    m = str_into(m, "="); m = hex_into(m, b); m = str_into(m, "]:");
                    for (int q = 0; q < 8; q++) {
                        uint64_t a = b + (uint64_t)q * 8;
                        m = str_into(m, " ");
                        if (ocerz_addr_readable(a))
                            m = hex_into(m, ocerz_ld(a, 8));
                        else
                            m = str_into(m, "<unc>");
                    }
                    m = str_into(m, "\n");
                    write(2, mb, (size_t)(m - mb));
                }
            }
            if (code == 1) {
                char cb[400];
                char *c = cb;
                c = str_into(c, "ocerz:   commitmap ");
                uint64_t pg = gaddr & ~0xfffull;
                uint64_t scanlo = pg - 0x10000;
                c = hex_into(c, scanlo);
                c = str_into(c, "..: ");
                for (int i = 0; i < 36; i++) {
                    uint64_t a = scanlo + (uint64_t)i * 0x1000;
                    int cm = ocerz_addr_committed(a);
                    *c++ = (a == pg) ? '[' : ' ';
                    *c++ = cm == 1 ? 'C' : (cm == 0 ? '.' : '?');
                    *c++ = (a == pg) ? ']' : ' ';
                }
                c = str_into(c, "\n");
                write(2, cb, (size_t)(c - cb));
            }
        }
        depth = 0;
        if (delivered) {
            ocerz_recov_note(5, fault_rip);
            siglongjmp(*g_sig_recover, 1);
        }
    }

    if (g_cur_cpu && g_sig_recover && depth == 0 &&
        !ocerz_host_in_guest_space(si->si_addr)) {
        uint64_t wine_teb = 0;
        {
            uint64_t gs = g_cur_cpu->gs_base;
            if (gs && ocerz_addr_readable(gs + 0x30)) {
                uint64_t t = ocerz_ld(gs + 0x30, 8);
                if (t && ocerz_addr_readable(t + 0x30) && ocerz_ld(t + 0x30, 8) == t)
                    wine_teb = t;
            }
        }
        int no_teb = wine_teb == 0;
        if (!no_teb) {
            const ucontext_t *uc = (const ucontext_t *)ctx;
            const void *hpc = uc ? (const void *)(uintptr_t)uc->uc_mcontext->__ss.__pc : NULL;
            struct OcerzVM *fvm = g_cur_cpu->vm;
            uint64_t jrip = 0;
            int in_jit = hpc && fvm && ocerz_jit_pc_in_arena(fvm, hpc) &&
                         ocerz_jit_fault_rip(fvm, hpc, &jrip);
            depth = 1;
            if (in_jit) {
                ocerz_jit_fault_recover_regs(fvm, hpc, uc->uc_mcontext->__ss.__x, g_cur_cpu);
                ocerz_jit_fault_recover_xmm(fvm, hpc, uc->uc_mcontext->__ns.__v, g_cur_cpu);
                ocerz_jit_fault_recover_flags(fvm, hpc, g_cur_cpu);
                g_cur_cpu->rip = jrip;
            } else {
                g_cur_cpu->rip = g_cur_cpu->cur_rip;
            }
            ocerz_flags_materialize(g_cur_cpu);
            uint64_t wesr = uc ? uc->uc_mcontext->__es.__esr : 0;
            uint32_t wec = (uint32_t)((wesr >> 26) & 0x3f);
            int wfetch = (wec == 0x20 || wec == 0x21);
            int wwrite = !wfetch && (wesr & (1u << 6)) != 0;
            uint32_t werr = 0x4u | (wwrite ? 0x2u : 0u) | (wfetch ? 0x10u : 0u);
            uint64_t wgaddr = ocerz_h2g(si->si_addr);
            {
                char ab[400];
                char *a = ab;
                a = str_into(a, "ocerz: WILD-FAULT-AV pid=");
                a = hex_into(a, (uint64_t)getpid());
                a = str_into(a, " wtid=");
                a = hex_into(a, ocerz_addr_readable(wine_teb + 0x48) ? ocerz_ld(wine_teb + 0x48, 8) : 0);
                a = str_into(a, " addr=");
                a = hex_into(a, (uint64_t)(uintptr_t)si->si_addr);
                a = str_into(a, " rip=");
                a = hex_into(a, g_cur_cpu->rip);
                a = str_into(a, " injit=");
                a = hex_into(a, (uint64_t)in_jit);
                a = str_into(a, " hpc=");
                a = hex_into(a, (uint64_t)(uintptr_t)hpc);
                a = str_into(a, " arena=");
                a = hex_into(a, (uint64_t)(hpc && fvm && ocerz_jit_pc_in_arena(fvm, hpc)));
                {
                    OcerzJitFaultInfo fi;
                    if (hpc && fvm && ocerz_jit_pc_in_arena(fvm, hpc) && ocerz_jit_fault_info(fvm, hpc, &fi)) {
                        a = str_into(a, " blk=");
                        a = hex_into(a, fi.block_rip);
                        a = str_into(a, " insn=");
                        a = hex_into(a, fi.insn_rip);
                        a = str_into(a, " hinsn=");
                        a = hex_into(a, *(const uint32_t *)hpc);
                    }
                }
                a = str_into(a, "\n");
                write(2, ab, (size_t)(a - ab));
            }
            if (getenv("OCERZ_WILDDUMP"))
                wild_dump();
            if (ocerz_signal_deliver(g_cur_cpu, SIGSEGV, wgaddr, 1, werr)) {
                ocerz_recov_note(5, g_cur_cpu->rip);
                depth = 0;
                siglongjmp(*g_sig_recover, 1);
            }
            depth = 0;
            no_teb = 1;
        }
        if (no_teb) {
            {
                static volatile unsigned wild_logs;
                unsigned n = __atomic_fetch_add(&wild_logs, 1, __ATOMIC_RELAXED);
                if (n < 32) {
                    const ucontext_t *uc = (const ucontext_t *)ctx;
                    char tb[512];
                    char *t = tb;
                    t = str_into(t, "ocerz: WILD-WORKER-TERMINATE pid=");
                    t = hex_into(t, (uint64_t)getpid());
                    t = str_into(t, " cpu=");
                    t = hex_into(t, g_cur_cpu->cpu_number);
                    {
                        uint64_t gs = g_cur_cpu->gs_base, teb = 0, wtid = 0;
                        if (gs && ocerz_addr_readable(gs + 0x30)) teb = ocerz_ld(gs + 0x30, 8);
                        if (teb && ocerz_addr_readable(teb + 0x48) && ocerz_ld(teb + 0x30, 8) == teb)
                            wtid = ocerz_ld(teb + 0x48, 8);
                        t = str_into(t, " teb=");
                        t = hex_into(t, teb);
                        t = str_into(t, " wtid=");
                        t = hex_into(t, wtid);
                    }
                    t = str_into(t, " addr=");
                    t = hex_into(t, (uint64_t)(uintptr_t)si->si_addr);
                    t = str_into(t, " host_pc=");
                    t = hex_into(t, uc ? uc->uc_mcontext->__ss.__pc : 0);
                    t = str_into(t, " rip=");
                    t = hex_into(t, g_cur_cpu->rip);
                    t = str_into(t, " cur_rip=");
                    t = hex_into(t, g_cur_cpu->cur_rip);
                    t = str_into(t, " rsp=");
                    t = hex_into(t, g_cur_cpu->gpr[OCERZ_RSP]);
                    t = str_into(t, " gs=");
                    t = hex_into(t, g_cur_cpu->gs_base);
                    OcerzJitFaultInfo wji;
                    if (uc && g_cur_cpu->vm && ocerz_jit_pc_in_arena(g_cur_cpu->vm, (const void *)(uintptr_t)uc->uc_mcontext->__ss.__pc) &&
                        ocerz_jit_fault_info(g_cur_cpu->vm, (const void *)(uintptr_t)uc->uc_mcontext->__ss.__pc, &wji)) {
                        t = str_into(t, " jit-block=");
                        t = hex_into(t, wji.block_rip);
                        t = str_into(t, " insn=");
                        t = hex_into(t, wji.insn_rip);
                        t = str_into(t, " hoff=");
                        t = hex_into(t, wji.host_word);
                        t = str_into(t, " hinsn=");
                        t = hex_into(t, *(const uint32_t *)(uintptr_t)uc->uc_mcontext->__ss.__pc);
                        t = str_into(t, " esr=");
                        t = hex_into(t, uc->uc_mcontext->__es.__esr);
                    }
                    t = str_into(t, "\n");
                    write(2, tb, (size_t)(t - tb));
                    /* OCERZ_WILDDUMP=1: the host frames too, walked by frame pointer, each read through the kernel so
                     * a bad one ends the walk instead of faulting again (the fault is in host code, which the guest
                     * report's walk cannot follow) */
                    if (uc && getenv("OCERZ_WILDDUMP")) {
                        t = tb;
                        t = str_into(t, "ocerz: WILD-HOST-BT ");
                        t = hex_into(t, uc->uc_mcontext->__ss.__pc);
                        t = str_into(t, " ");
                        t = hex_into(t, uc->uc_mcontext->__ss.__lr);
                        uint64_t fp = uc->uc_mcontext->__ss.__fp;
                        for (int i = 0; i < 24 && fp && !(fp & 7); i++) {
                            uint64_t fr[2];
                            mach_vm_size_t got = 0;
                            if (mach_vm_read_overwrite(mach_task_self(), fp, sizeof fr, (mach_vm_address_t)(uintptr_t)fr,
                                                       &got) != KERN_SUCCESS || got != sizeof fr || !fr[1])
                                break;
                            t = str_into(t, " ");
                            t = hex_into(t, fr[1]);
                            fp = fr[0];
                        }
                        t = str_into(t, "\n");
                        write(2, tb, (size_t)(t - tb));
                    }
                }
            }
            if (getenv("OCERZ_WILDDUMP"))
                wild_dump();
            g_cur_cpu->terminated = 1;
            ocerz_recov_note(6, g_cur_cpu->rip);
            siglongjmp(*g_sig_recover, 1);
        }
    }
    char buf[640];
    char *p = buf;

    if (depth > 0 && ocerz_host_in_guest_space(si->si_addr)) {
        uint64_t fg = ocerz_h2g(si->si_addr);
        if (ocerz_addr_committed(fg) == 0 && ocerz_commit_fault_page(fg))
            return;
    }
    if (depth++) {
        p = str_into(p, "ocerz: nested fault inside crash handler host_addr=");
        p = hex_into(p, (uint64_t)(uintptr_t)si->si_addr);
        if (ctx) {
            const ucontext_t *uc = (const ucontext_t *)ctx;
            p = str_into(p, " host_pc=");
            p = hex_into(p, uc->uc_mcontext->__ss.__pc);
        }
        p = str_into(p, " gaddr=");
        p = hex_into(p, ocerz_host_in_guest_space(si->si_addr) ? ocerz_h2g(si->si_addr) : 0);
        p = str_into(p, " comm=");
        p = hex_into(p, (uint64_t)(int64_t)(ocerz_host_in_guest_space(si->si_addr)
                                            ? ocerz_addr_committed(ocerz_h2g(si->si_addr)) : -2));
        p = str_into(p, " prot=");
        p = hex_into(p, (uint64_t)(int64_t)(ocerz_host_in_guest_space(si->si_addr)
                                            ? ocerz_addr_prot(ocerz_h2g(si->si_addr)) : -2));
        p = str_into(p, " slide=");
        p = hex_into(p, g_image_slide);
        p = str_into(p, "\n");
        write(2, buf, (size_t)(p - buf));
        _exit(139);
    }
    p = str_into(p, "ocerz: guest crash[");
    p = hex_into(p, (uint64_t)(uint32_t)getpid());
    p = str_into(p, "] cpu#");
    p = hex_into(p, g_cur_cpu ? (uint64_t)g_cur_cpu->cpu_number : 0xffff);
    p = str_into(p, " ");
    p = str_into(p, sig == SIGBUS ? "SIGBUS" : sig == SIGILL ? "SIGILL" :
                    sig == SIGTRAP ? "SIGTRAP" : sig == SIGSYS ? "SIGSYS" : "SIGSEGV");
    p = str_into(p, " host_addr=");
    p = hex_into(p, (uint64_t)(uintptr_t)si->si_addr);
    if (ctx) {
        const ucontext_t *uc = (const ucontext_t *)ctx;
        uint64_t hpc = uc->uc_mcontext->__ss.__pc;
        p = str_into(p, " host_pc=");
        p = hex_into(p, hpc);
        p = str_into(p, " host_insn=");
        p = hex_into(p, *(const uint32_t *)(uintptr_t)hpc);
        p = str_into(p, " host_lr=");
        p = hex_into(p, uc->uc_mcontext->__ss.__lr);
        p = str_into(p, " slide=");
        p = hex_into(p, g_image_slide);
        p = str_into(p, " ocerz_base=");
        p = hex_into(p, (uint64_t)(uintptr_t)_dyld_get_image_header(0));
        write(2, buf, (size_t)(p - buf)); p = buf;
        {
            uint64_t ibase = 0;
            const char *iname = ocerz_dyld_name_for_addr(hpc, &ibase);
            if (iname) {
                p = str_into(p, "\n  host_pc is guest code: ");
                p = str_into(p, iname);
                p = str_into(p, "+");
                p = hex_into(p, hpc - ibase);
            }
            Dl_info di;
            uint64_t lr = uc->uc_mcontext->__ss.__lr;
            if (dladdr((void *)(uintptr_t)lr, &di) && di.dli_fname) {
                p = str_into(p, "\n  host_lr is in ");
                p = str_into(p, di.dli_fname);
                p = str_into(p, " ");
                p = str_into(p, di.dli_sname ? di.dli_sname : "?");
            }
            write(2, buf, (size_t)(p - buf)); p = buf;
        }
        p = str_into(p, "\n  host-x:");
        for (int i = 0; i < 29; i++) {
            p = str_into(p, i % 8 == 0 ? "\n    " : " ");
            p = hex_into(p, uc->uc_mcontext->__ss.__x[i]);
        }
        p = str_into(p, " fp=");
        p = hex_into(p, uc->uc_mcontext->__ss.__fp);
        p = str_into(p, " lr=");
        p = hex_into(p, uc->uc_mcontext->__ss.__lr);
        p = str_into(p, " sp=");
        p = hex_into(p, uc->uc_mcontext->__ss.__sp);
        write(2, buf, (size_t)(p - buf)); p = buf;
        if (sig == SIGILL) {
            uint64_t pc0 = uc->uc_mcontext->__ss.__pc;
            const uint32_t *cb, *ce;
            if (g_vm && ocerz_jit_code_range(g_vm, &cb, &ce)) {
                p = str_into(p, "  jit-owner=");
                p = hex_into(p, (uint64_t)(uint32_t)ocerz_jit_owner_pid(g_vm));
                p = str_into(p, " self=");
                p = hex_into(p, (uint64_t)(uint32_t)getpid());
                p = str_into(p, " arena=[");
                p = hex_into(p, (uint64_t)(uintptr_t)cb);
                p = str_into(p, ",");
                p = hex_into(p, (uint64_t)(uintptr_t)ce);
                p = str_into(p, ") base-word=");
                p = hex_into(p, *cb);
                p = str_into(p, "\n  branch-sites->pc:");
                int found = 0;
                for (const uint32_t *w = cb; w < ce && found < 8; w++) {
                    uint32_t v = *w;
                    int64_t off = 0; int is = 0;
                    if ((v & 0x7c000000u) == 0x14000000u) { off = (int64_t)((int32_t)(v << 6) >> 6) * 4; is = 1; }
                    else if ((v & 0xff000010u) == 0x54000000u || (v & 0x7e000000u) == 0x34000000u) { off = (int64_t)((int32_t)((v >> 5) << 13) >> 13) * 4; is = 1; }
                    if (is && (uint64_t)(uintptr_t)w + (uint64_t)off == pc0) {
                        p = str_into(p, " ");
                        p = hex_into(p, (uint64_t)(uintptr_t)w);
                        p = str_into(p, "/w=");
                        p = hex_into(p, v);
                        found++;
                    }
                }
                if (!found) p = str_into(p, " none");
                p = str_into(p, "\n");
                write(2, buf, (size_t)(p - buf)); p = buf;
                {
                    OcerzJitFaultInfo fi;
                    if (ocerz_jit_fault_info(g_vm, (const void *)(uintptr_t)pc0, &fi)) {
                        p = str_into(p, "  owner-block: rip=");
                        p = hex_into(p, fi.block_rip);
                        p = str_into(p, " word=");
                        p = hex_into(p, fi.host_word);
                        p = str_into(p, " insn=");
                        p = hex_into(p, (uint64_t)(int64_t)fi.insn_index);
                        p = str_into(p, " pin=");
                        p = hex_into(p, fi.pin_class);
                        p = str_into(p, "\n");
                    } else
                        p = str_into(p, "  owner-block: none\n");
                    write(2, buf, (size_t)(p - buf)); p = buf;
                }
                {
                    uint32_t w[64];
                    vm_size_t got = 0;
                    if (mach_vm_read_overwrite(mach_task_self(), pc0 - 0x80, sizeof w,
                                               (mach_vm_address_t)(uintptr_t)w, (mach_vm_size_t *)&got) == KERN_SUCCESS && got == sizeof w) {
                        p = str_into(p, "  mem@pc-80:");
                        for (int i = 0; i < 64; i++) {
                            p = str_into(p, i == 32 ? " |" : " ");
                            p = hex_into(p, w[i]);
                            if (i == 47) { p = str_into(p, "\n   "); write(2, buf, (size_t)(p - buf)); p = buf; }
                        }
                        p = str_into(p, "\n");
                        write(2, buf, (size_t)(p - buf)); p = buf;
                    }
                }
            }
        }
        p = str_into(p, "  host-stack:");
        {
            uint64_t a0 = uc->uc_mcontext->__ss.__sp;
            vm_size_t got = 0;
            uint64_t w[12];
            if (mach_vm_read_overwrite(mach_task_self(), a0, sizeof w,
                                       (mach_vm_address_t)(uintptr_t)w, (mach_vm_size_t *)&got) == KERN_SUCCESS)
                for (unsigned i = 0; i * 8 < (uint64_t)got && i < 12; i++) {
                    p = str_into(p, " ");
                    p = hex_into(p, w[i]);
                }
        }
        p = str_into(p, "\n");
        write(2, buf, (size_t)(p - buf)); p = buf;
        p = str_into(p, " host_bt=");
        uint64_t fp = uc->uc_mcontext->__ss.__fp;
        for (int i = 0; i < 8 && fp && (fp & 7) == 0 && ocerz_addr_readable(fp) && ocerz_addr_readable(fp + 8); i++) {
            uint64_t ret = *(const uint64_t *)(uintptr_t)(fp + 8);
            if (!ret) break;
            p = hex_into(p, ret);
            p = str_into(p, ",");
            fp = *(const uint64_t *)(uintptr_t)fp;
        }
    }
    OcerzCPU *c = g_cur_cpu ? g_cur_cpu : (g_vm ? &g_vm->cpu : NULL);
    if (c) {
        p = str_into(p, " guest_rip=");
        p = hex_into(p, c->rip);
        p = str_into(p, " guest_addr=");
        p = hex_into(p, ocerz_h2g(si->si_addr));
        p = str_into(p, " icount=");
        p = hex_into(p, g_vm ? g_vm->insn_count : 0);
        p = str_into(p, " cur_rip=");
        p = hex_into(p, c->cur_rip);
        p = str_into(p, " interp_once=");
        p = hex_into(p, (uint64_t)c->interp_once);
        p = str_into(p, " exec_state=");
        p = hex_into(p, (uint64_t)ocerz_jit_exec_state);
    }
    p = str_into(p, "\n");
    write(2, buf, (size_t)(p - buf));
    if (c) {
        static const char *const rn[] = { "rax", "rcx", "rdx", "rbx",
                                          "rsi", "rdi", "rbp", "r8" };
        static const int ri[] = { OCERZ_RAX, OCERZ_RCX, OCERZ_RDX, OCERZ_RBX,
                                  OCERZ_RSI, OCERZ_RDI, OCERZ_RBP, OCERZ_R8 };
        p = buf;
        p = str_into(p, "  regs:");
        for (int i = 0; i < 8; i++) {
            p = str_into(p, " ");
            p = str_into(p, rn[i]);
            p = str_into(p, "=");
            p = hex_into(p, c->gpr[ri[i]]);
        }
        p = str_into(p, "\n");
        write(2, buf, (size_t)(p - buf));
        {
            p = buf;
            p = str_into(p, "  gs_base=");
            p = hex_into(p, c->gs_base);
            p = str_into(p, " fs_base=");
            p = hex_into(p, c->fs_base);
            p = str_into(p, " insn@rip-24=");
            for (int i = -24; i < 16; i++) {
                uint64_t b = ocerz_ld(c->rip + (uint64_t)(int64_t)i, 1);
                *p++ = ' ';
                if (i == 0) *p++ = '[';
                *p++ = "0123456789abcdef"[(b >> 4) & 0xf];
                *p++ = "0123456789abcdef"[b & 0xf];
            }
            *p++ = '\n';
            write(2, buf, (size_t)(p - buf));
            p = buf;
            p = str_into(p, "  r12=");
            p = hex_into(p, c->gpr[OCERZ_R12]);
            p = str_into(p, " r13=");
            p = hex_into(p, c->gpr[OCERZ_R13]);
            p = str_into(p, " r14=");
            p = hex_into(p, c->gpr[OCERZ_R14]);
            p = str_into(p, " r15=");
            p = hex_into(p, c->gpr[OCERZ_R15]);
            p = str_into(p, " [r15+0x18]=");
            p = hex_into(p, ocerz_addr_readable(c->gpr[OCERZ_R15] + 0x18)
                              ? ocerz_ld(c->gpr[OCERZ_R15] + 0x18, 8) : 0);
            *p++ = '\n';
            write(2, buf, (size_t)(p - buf));
            p = buf;
            p = str_into(p, "  blockhist:");
            for (int i = 1; i <= 16; i++) {
                p = str_into(p, " ");
                p = hex_into(p, g_riphist[(g_riphist_n - (unsigned)i) & 31]);
            }
            *p++ = '\n';
            write(2, buf, (size_t)(p - buf));
        }
        {
            int comm = ocerz_addr_committed(ocerz_h2g(si->si_addr));
            const char *cs = comm == 1 ? "  fault-page: COMMITTED"
                           : comm == 0 ? "  fault-page: UNCOMMITTED"
                                       : "  fault-page: outside-arena";
            p = buf;
            p = str_into(p, cs);
            p = str_into(p, sig == SIGBUS
                ? (si->si_code == 1 ? " si_code=ADRALN"
                 : si->si_code == 2 ? " si_code=ADRERR"
                 : si->si_code == 3 ? " si_code=OBJERR" : " si_code=?")
                : "");
            uint64_t rbase = 0, rsize = 0;
            unsigned hp = ocerz_host_region_prot(ocerz_h2g(si->si_addr), &rbase, &rsize);
            p = str_into(p, " host_prot=");
            p = hex_into(p, hp);
            p = str_into(p, " region=[");
            p = hex_into(p, rbase);
            p = str_into(p, ",");
            p = hex_into(p, rbase + rsize);
            p = str_into(p, ")\n");
            write(2, buf, (size_t)(p - buf));
            uint64_t ripbase = 0, ripsize = 0;
            unsigned riphp = ocerz_host_region_prot(c->rip, &ripbase, &ripsize);
            p = buf;
            p = str_into(p, "  rip-region=[");
            p = hex_into(p, ripbase);
            p = str_into(p, ",");
            p = hex_into(p, ripbase + ripsize);
            p = str_into(p, ") prot=");
            p = hex_into(p, riphp);
            p = str_into(p, "\n");
            write(2, buf, (size_t)(p - buf));
        }
        uint64_t fp = c->gpr[OCERZ_RBP];
        p = buf;
        p = str_into(p, "  rbp-chain:");
        for (int d = 0; d < 9 && fp >= 0x300000000ull; d++) {
            if (!ocerz_addr_readable(fp) ||
                !ocerz_addr_readable(fp + 8))
                break;
            p = str_into(p, " ");
            p = hex_into(p, ocerz_ld(fp + 8, 8));
            uint64_t nf = ocerz_ld(fp, 8);
            if (nf <= fp)
                break;
            fp = nf;
        }
        p = str_into(p, "\n");
        write(2, buf, (size_t)(p - buf));
        const char *pk = getenv("OCERZ_PEEK");
        if (pk) {
            p = buf;
            p = str_into(p, "  peek:");
            while (*pk) {
                uint64_t a = strtoull(pk, (char **)&pk, 0);
                if (*pk == ',')
                    pk++;
                p = str_into(p, " [");
                p = hex_into(p, a);
                p = str_into(p, "]=");
                if (ocerz_addr_readable(a))
                    p = hex_into(p, ocerz_ld(a, 8));
                else
                    p = str_into(p, "uncommitted");
            }
            p = str_into(p, "\n");
            write(2, buf, (size_t)(p - buf));
        }
        const char *sd = getenv("OCERZ_STRDUMP");
        if (sd) {
            uint64_t a = strtoull(sd, NULL, 0);
            p = buf;
            p = str_into(p, "  strdump@");
            p = hex_into(p, a);
            p = str_into(p, "=");
            for (int i = 0; i < 200 && p < buf + 250; i++) {
                uint64_t b = ocerz_ld(a + (uint64_t)i, 1);
                *p++ = (b >= 32 && b < 127) ? (char)b : '.';
            }
            *p++ = '\n';
            write(2, buf, (size_t)(p - buf));
        }
        uint64_t sp = c->gpr[OCERZ_RSP];
        int shown = 0;
        uint64_t frames[14];
        p = buf;
        p = str_into(p, "  bt:");
        for (uint64_t a = sp; a < sp + 0x400 && shown < 14; a += 8) {
            if (!ocerz_addr_readable(a)) break;
            uint64_t v = ocerz_ld(a, 8);
            if (v >= 0x7ff802000000ull && v < 0x7ff818000000ull) {
                p = str_into(p, " ");
                p = hex_into(p, v);
                frames[shown] = v;
                shown++;
            }
        }
        p = str_into(p, "\n");
        write(2, buf, (size_t)(p - buf));
        for (int k = 0; k < shown; k++) {
            uint64_t fb = 0;
            const char *fn = ocerz_dyld_name_for_addr(frames[k], &fb);
            if (!fn) continue;
            p = buf;
            p = str_into(p, "    frame ");
            p = hex_into(p, frames[k]);
            p = str_into(p, " ");
            p = str_into(p, fn);
            p = str_into(p, "+");
            p = hex_into(p, frames[k] - fb);
            p = str_into(p, "\n");
            write(2, buf, (size_t)(p - buf));
        }
        if (g_crash_stack) {
            static const char *const an[] = { "r9", "r10", "r11", "r12",
                                              "r13", "r14", "r15", "rsp" };
            static const int ai[] = { OCERZ_R9, OCERZ_R10, OCERZ_R11, OCERZ_R12,
                                      OCERZ_R13, OCERZ_R14, OCERZ_R15, OCERZ_RSP };
            p = buf;
            p = str_into(p, "  regs2:");
            for (int i = 0; i < 8; i++) {
                p = str_into(p, " ");
                p = str_into(p, an[i]);
                p = str_into(p, "=");
                p = hex_into(p, c->gpr[ai[i]]);
            }
            p = str_into(p, "\n");
            write(2, buf, (size_t)(p - buf));
            uint64_t rbp = c->gpr[OCERZ_RBP];
            for (int row = 0; row < 14; row++) {
                uint64_t base = rbp - 0x80 + (uint64_t)row * 0x10;
                p = buf;
                p = str_into(p, "  [rbp");
                p = str_into(p, base >= rbp ? "+" : "-");
                p = hex_into(p, base >= rbp ? base - rbp : rbp - base);
                p = str_into(p, "]:");
                for (int col = 0; col < 2; col++) {
                    p = str_into(p, " ");
                    p = hex_into(p, ocerz_ld(base + (uint64_t)col * 8, 8));
                }
                p = str_into(p, "\n");
                write(2, buf, (size_t)(p - buf));
            }
            {
                uint64_t a = c->gpr[OCERZ_R14];
                if (a >= 0x100000000ull) {
                    for (int row = 0; row < 8; row++) {
                        p = buf;
                        p = str_into(p, "  *r14+");
                        p = hex_into(p, (uint64_t)row * 0x20);
                        p = str_into(p, ":");
                        for (int col = 0; col < 4; col++) {
                            p = str_into(p, " ");
                            p = hex_into(p, ocerz_ld(a + (uint64_t)(row * 4 + col) * 8, 8));
                        }
                        p = str_into(p, "\n");
                        write(2, buf, (size_t)(p - buf));
                    }
                }
            }
        }
    }
    _exit(139);
}

int ocerz_vm_init(OcerzVM *vm)
{
    g_image_slide = (uint64_t)_dyld_get_image_vmaddr_slide(0);
    memset(vm, 0, sizeof *vm);
    vm->cpu.vm = vm;
    ocerz_cpu_reset(&vm->cpu);
    vm->jit_enabled = 1;
    return OCERZ_OK;
}

void ocerz_pe_stack_dump(OcerzCPU *cpu, const char *tag);

static volatile int g_hostsig_probe_state;
static uint32_t g_hostsig_probe_mask, g_hostsig_probe_pend;

static void hostsig_probe_handler(int sig, siginfo_t *si, void *uc_)
{
    (void)sig; (void)si;
    ucontext_t *uc = uc_;
    sigset_t pend;
    uint32_t m = 0, p = 0;
    sigpending(&pend);
    for (int sg = 1; sg < 32; sg++) {
        if (sigismember(&uc->uc_sigmask, sg)) m |= 1u << sg;
        if (sigismember(&pend, sg)) p |= 1u << sg;
    }
    g_hostsig_probe_mask = m;
    g_hostsig_probe_pend = p;
    __atomic_store_n(&g_hostsig_probe_state, 2, __ATOMIC_RELEASE);
}

static void hostsig_probe(OcerzCPU *c, pthread_t th)
{
    if (!getenv("OCERZ_HOSTSIG_PROBE") || pthread_equal(th, pthread_self()))
        return;
    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = hostsig_probe_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGPROF, &sa, &old) != 0)
        return;
    __atomic_store_n(&g_hostsig_probe_state, 1, __ATOMIC_RELEASE);
    int ok = pthread_kill(th, SIGPROF) == 0;
    for (int w = 0; ok && w < 200 && __atomic_load_n(&g_hostsig_probe_state, __ATOMIC_ACQUIRE) != 2; w++)
        usleep(250);
    if (__atomic_load_n(&g_hostsig_probe_state, __ATOMIC_ACQUIRE) == 2)
        fprintf(stderr, "ocerz: THREADDUMP-HOSTSIG[%d] cpu#%u host_tid=%#llx mask=%#x pending=%#x\n", (int)getpid(),
                c->cpu_number, (unsigned long long)c->host_tid, g_hostsig_probe_mask, g_hostsig_probe_pend);
    else
        fprintf(stderr, "ocerz: THREADDUMP-HOSTSIG[%d] cpu#%u host_tid=%#llx no reply (SIGPROF blocked or thread gone)\n",
                (int)getpid(), c->cpu_number, (unsigned long long)c->host_tid);
    __atomic_store_n(&g_hostsig_probe_state, 0, __ATOMIC_RELEASE);
    sigaction(SIGPROF, &old, NULL);
}

static void threaddump_handler(int sig, siginfo_t *si, void *ctx)
{
    (void)sig; (void)si; (void)ctx;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    fprintf(stderr, "ocerz: THREADDUMP[%d] begin cpus=%d\n", (int)getpid(), g_cpus_n);
    for (int i = 0; i < g_cpus_n; i++) {
        OcerzCPU *c = g_cpus[i];
        if (!c) continue;
        mach_port_t tport = 0;
        for (int k = 0; k < g_cpus_n; k++)
            if (g_cpus[k] == c) { tport = pthread_mach_thread_np(g_cpu_threads[k]); break; }
        fprintf(stderr, "ocerz: THREADDUMP[%d] cpu#%u host_tid=%#llx port=%#x rip=%#llx rsp=%#llx rax=%#llx sys=%d/%d in_sig=%u blocked=%.1fs sigpend=%#llx sigmask=%#llx hostmask=%#x quit=%u/%u usr1=%u/%u handback=%u\n",
                (int)getpid(), c->cpu_number, (unsigned long long)c->host_tid, (unsigned)tport,
                (unsigned long long)c->rip, (unsigned long long)c->gpr[OCERZ_RSP],
                (unsigned long long)c->gpr[OCERZ_RAX], c->cur_sys_class, c->cur_sys_num,
                c->in_sighandler, c->block_since_ns ? (double)(now - c->block_since_ns) / 1e9 : 0.0,
                (unsigned long long)c->sig_pending, (unsigned long long)c->sig_mask, c->host_mask_last,
                c->sig_host_rcvd[SIGQUIT], c->sig_delivered[SIGQUIT], c->sig_host_rcvd[SIGUSR1], c->sig_delivered[SIGUSR1],
                c->nested_sig_handback);
        for (int k = 0; k < g_cpus_n; k++)
            if (g_cpus[k] == c) { hostsig_probe(c, g_cpu_threads[k]); break; }
        uint64_t fp = c->gpr[OCERZ_RBP], sp = c->gpr[OCERZ_RSP];
        fprintf(stderr, "ocerz: THREADDUMP[%d] cpu#%u bt: ret=%#llx", (int)getpid(), c->cpu_number,
                (unsigned long long)(ocerz_addr_readable(sp) ? ocerz_ld(sp, 8) : 0));
        for (int d = 0; d < 24 && fp > 0x1000 && !(fp & 7) && ocerz_addr_readable(fp + 8); d++) {
            fprintf(stderr, " %#llx", (unsigned long long)ocerz_ld(fp + 8, 8));
            uint64_t nf = ocerz_ld(fp, 8);
            if (nf <= fp)
                break;
            fp = nf;
        }
        fprintf(stderr, "\n");
        ocerz_pe_stack_dump(c, "THREADDUMP-PE");
        uint32_t rn = c->sysring_n;
        for (uint32_t k = rn > 24 ? rn - 24 : 0; k < rn; k++) {
            const __typeof__(c->sysring[0]) *e = &c->sysring[k % 24];
            fprintf(stderr, "ocerz: THREADDUMP-RING[%d] cpu#%u %8.1fms %s%d/%d a0=%#llx a1=%#llx a2=%#llx ret=%#llx peek=%#llx/%#llx/%#llx/%#llx\n",
                    (int)getpid(), c->cpu_number, (double)((int64_t)(e->t - now)) / 1e6,
                    e->num < 0 ? "sig " : "", e->num < 0 ? 0 : (e->num >> 24), e->num < 0 ? -e->num : (e->num & 0xffffff),
                    (unsigned long long)e->a0, (unsigned long long)e->a1, (unsigned long long)e->a2,
                    (unsigned long long)e->ret, (unsigned long long)e->peek,
                    (unsigned long long)e->peek2, (unsigned long long)e->peek3, (unsigned long long)e->peek4);
        }
    }
    if (getenv("OCERZ_HOSTSIG_PROBE")) {
        uint32_t n = g_hsig_n;
        for (uint32_t k = n > 512 ? n - 512 : 0; k < n; k++)
            fprintf(stderr, "ocerz: HOSTSIGRX[%d] %10.1fms sig=%d tid=%#llx cpu=%p cpu#%d from=%d\n", (int)getpid(),
                    (double)((int64_t)(g_hsig_ring[k % 512].t - now)) / 1e6, g_hsig_ring[k % 512].sig,
                    (unsigned long long)g_hsig_ring[k % 512].tid, (void *)g_hsig_ring[k % 512].cpu,
                    g_hsig_ring[k % 512].cpu ? (int)g_hsig_ring[k % 512].cpu->cpu_number : -1, g_hsig_ring[k % 512].pid_from);
    }
    ocerz_bigring_dump();
    fprintf(stderr, "ocerz: THREADDUMP[%d] end\n", (int)getpid());
}

static void portdump_handler(int sig, siginfo_t *si, void *ctx)
{
    (void)sig; (void)si; (void)ctx;
    mach_port_name_array_t names = NULL;
    mach_port_type_array_t types = NULL;
    mach_msg_type_number_t ncnt = 0, tcnt = 0;
    fprintf(stderr, "ocerz: PORTDUMP[%d] begin cpus=%d\n", (int)getpid(), g_cpus_n);
    kern_return_t pkr = mach_port_names(mach_task_self(), &names, &ncnt, &types, &tcnt);
    if (pkr != KERN_SUCCESS) {
        fprintf(stderr, "ocerz: PORTDUMP[%d] mach_port_names failed kr=%d\n", (int)getpid(), (int)pkr);
        ncnt = 0; names = NULL; types = NULL;
    }
    fprintf(stderr, "ocerz: PORTDUMP[%d] rights=%u\n", (int)getpid(), ncnt);
    {
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (int i = 0; i < g_cpus_n; i++) {
            OcerzCPU *c = g_cpus[i];
            if (!c) continue;
            fprintf(stderr, "ocerz: PORTDUMP[%d] cpu#%u rip=%#llx rax=%#llx rdi=%#llx blocked=%.1fs rcv_name=%#x usr1=%u/%u sigpend=%#llx sigmask=%#llx hostmask=%#x(%u) sends:",
                    (int)getpid(), c->cpu_number, (unsigned long long)c->rip,
                    (unsigned long long)c->gpr[OCERZ_RAX], (unsigned long long)c->gpr[OCERZ_RDI],
                    c->block_since_ns ? (double)(now - c->block_since_ns) / 1e9 : 0.0,
                    c->last_rcv_name, c->sig_host_rcvd[30], c->sig_delivered[30],
                    (unsigned long long)c->sig_pending, (unsigned long long)c->sig_mask,
                    c->host_mask_last, c->host_mask_changes);
            for (int k = 0; k < 8 && k < c->sendring_n; k++) {
                int j = (c->sendring_n - 1 - k) % 8;
                fprintf(stderr, " [id=%u port=%#x sz=%u]", c->sendring_id[j], c->sendring_port[j], c->sendring_sz[j]);
            }
            fprintf(stderr, "\n");
            uint64_t sp = c->gpr[OCERZ_RSP], fp = c->gpr[OCERZ_RBP];
            fprintf(stderr, "ocerz: PORTDUMP[%d] cpu#%u rsp=%#llx rbp=%#llx ret-chain:",
                    (int)getpid(), c->cpu_number, (unsigned long long)sp, (unsigned long long)fp);
            for (int d = 0; d < 12 && ocerz_addr_readable(fp) && ocerz_addr_readable(fp + 8); d++) {
                fprintf(stderr, " %#llx", (unsigned long long)ocerz_ld(fp + 8, 8));
                uint64_t nfp = ocerz_ld(fp, 8);
                if (nfp <= fp) break;
                fp = nfp;
            }
            fprintf(stderr, "\nocerz: PORTDUMP[%d] cpu#%u stackscan:", (int)getpid(), c->cpu_number);
            int printed = 0;
            for (uint64_t o = 0; o < 0x4000 && printed < 40; o += 8) {
                if (!ocerz_addr_readable(sp + o)) break;
                uint64_t v = ocerz_ld(sp + o, 8);
                int codey = (v >= 0x6fff00000000ull && v < 0x7ffc00000000ull) ||
                            (v >= 0x100000000ull && v < 0x200000000ull);
                if (codey) { fprintf(stderr, " +%llx:%#llx", (unsigned long long)o, (unsigned long long)v); printed++; }
            }
            fprintf(stderr, "\n");
            uint64_t teb = c->gs_base && ocerz_addr_readable(c->gs_base + 0x30)
                         ? ocerz_ld(c->gs_base + 0x30, 8) : 0;
            uint64_t frame = teb && ocerz_addr_readable(teb + 0x378) ? ocerz_ld(teb + 0x378, 8) : 0;
            if (frame && ocerz_addr_readable(frame) && ocerz_addr_readable(frame + 0xa0)) {
                uint64_t urip = ocerz_ld(frame + 0x70, 8), ursp = ocerz_ld(frame + 0x88, 8);
                uint64_t ucs = ocerz_ld(frame + 0x78, 8);
                uint64_t wtid = ocerz_addr_readable(teb + 0x48) ? ocerz_ld(teb + 0x48, 8) : 0;
                fprintf(stderr, "ocerz: PORTDUMP[%d] cpu#%u teb=%#llx tid=%04llx cs=%#llx pe-rip=%#llx pe-rsp=%#llx pe-scan:",
                        (int)getpid(), c->cpu_number, (unsigned long long)teb, (unsigned long long)wtid,
                        (unsigned long long)ucs, (unsigned long long)urip, (unsigned long long)ursp);
                printed = 0;
                for (uint64_t o = 0; o < 0x8000 && printed < 48; o += 8) {
                    if (!ocerz_addr_readable(ursp + o)) break;
                    uint64_t v = ocerz_ld(ursp + o, 8);
                    int codey = (v >= 0x6fff00000000ull && v < 0x7ffc00000000ull) ||
                                (v >= 0x100000000ull && v < 0x200000000ull);
                    if (codey) { fprintf(stderr, " +%llx:%#llx", (unsigned long long)o, (unsigned long long)v); printed++; }
                }
                fprintf(stderr, "\n");
            } else {
                fprintf(stderr, "ocerz: PORTDUMP[%d] cpu#%u teb=%#llx frame=%#llx (no pe frame)\n",
                        (int)getpid(), c->cpu_number, (unsigned long long)teb, (unsigned long long)frame);
            }
        }
    }
    {
        struct sigaction cur;
        sigset_t hm; sigemptyset(&hm);
        if (sigaction(SIGUSR1, NULL, &cur) == 0)
            fprintf(stderr, "ocerz: PORTDUMP[%d] host SIGUSR1 disposition=%p (async_sig_handler=%p) flags=%#x\n",
                    (int)getpid(), (void *)cur.sa_sigaction, (void *)async_sig_handler, cur.sa_flags);
        if (pthread_sigmask(SIG_BLOCK, NULL, &hm) == 0)
            fprintf(stderr, "ocerz: PORTDUMP[%d] this host thread sigmask has SIGUSR1 blocked=%d\n",
                    (int)getpid(), sigismember(&hm, SIGUSR1));
    }
    if (getenv("OCERZ_PORTDUMP_KICK")) {
        uint32_t before[64] = {0}; int nb = g_cpus_n < 64 ? g_cpus_n : 64;
        for (int i = 0; i < nb; i++) if (g_cpus[i]) before[i] = g_cpus[i]->sig_host_rcvd[30];
        for (int i = 0; i < nb; i++) {
            OcerzCPU *c = g_cpus[i];
            if (!c || !c->host_pthread || pthread_equal((pthread_t)c->host_pthread, pthread_self())) continue;
            int rc = pthread_kill((pthread_t)c->host_pthread, SIGUSR1);
            if (rc) fprintf(stderr, "ocerz: PORTDUMP[%d] KICK cpu#%u pthread_kill failed rc=%d\n", (int)getpid(), c->cpu_number, rc);
        }
        usleep(400000);
        for (int i = 0; i < nb; i++) {
            OcerzCPU *c = g_cpus[i];
            if (!c) continue;
            fprintf(stderr, "ocerz: PORTDUMP[%d] KICK cpu#%u kport=%#x rcvd %u -> %u delivered=%u%s\n",
                    (int)getpid(), c->cpu_number, c->host_kport, before[i], c->sig_host_rcvd[30], c->sig_delivered[30],
                    (c->sig_host_rcvd[30] == before[i] && c->host_pthread && !pthread_equal((pthread_t)c->host_pthread, pthread_self())) ? "   <== NOT RECEIVED" : "");
        }
    }
    for (mach_msg_type_number_t i = 0; i < ncnt; i++) {
        if (!(types[i] & MACH_PORT_TYPE_RECEIVE))
            continue;
        mach_port_status_t st;
        mach_msg_type_number_t cnt = MACH_PORT_RECEIVE_STATUS_COUNT;
        if (mach_port_get_attributes(mach_task_self(), names[i],
                                     MACH_PORT_RECEIVE_STATUS,
                                     (mach_port_info_t)&st,
                                     &cnt) != KERN_SUCCESS)
            continue;
        if (!st.mps_msgcount)
            continue;
        mach_port_seqno_t seq = 0;
        mach_msg_size_t msize = 0;
        mach_msg_id_t mid = 0;
        char tinfo[68];
        mach_msg_type_number_t tsz = sizeof(tinfo);
        kern_return_t pk = mach_port_peek(mach_task_self(), names[i],
                                          MACH_RCV_TRAILER_TYPE(MACH_RCV_TRAILER_NULL),
                                          &seq, &msize, &mid,
                                          (mach_msg_trailer_info_t)tinfo, &tsz);
        fprintf(stderr,
                "ocerz: PORTDUMP[%d] port=%#x msgs=%u psets=%u srights=%u "
                "sorights=%u peek_kr=%d id=%#x size=%u\n",
                (int)getpid(), names[i], st.mps_msgcount,
                (unsigned)st.mps_pset, (unsigned)st.mps_srights,
                (unsigned)st.mps_sorights, pk, mid, msize);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)(uintptr_t)names,
                  ncnt * sizeof(*names));
    vm_deallocate(mach_task_self(), (vm_address_t)(uintptr_t)types,
                  tcnt * sizeof(*types));
}

static void ocerz_install_kick_handler(void);
void ocerz_vm_install_handlers(OcerzVM *vm)
{
    ocerz_install_kick_handler();
    g_no_signal_stop = getenv("OCERZ_NO_SIGNAL_STOP") != NULL;
    extern int ocerz_cftrap_on;
    ocerz_cftrap_on = getenv("OCERZ_CFTRAP") != NULL;
    g_crash_stack = getenv("OCERZ_CRASH_STACK") != NULL;
    g_sigtrace = getenv("OCERZ_SIGTRACE") != NULL;
    g_winefaultlog = getenv("OCERZ_WINEFAULTLOG") != NULL;
    const char *w = getenv("OCERZ_WATCH");
    { const char *wl = getenv("OCERZ_WATCHLEN"); if (wl) ocerz_watch_len = strtoull(wl, NULL, 0); }
    if (w)
        ocerz_watch_addr = strtoull(w, NULL, 0);
    const char *wv = getenv("OCERZ_STVAL");
    if (wv)
        ocerz_watch_val = strtoull(wv, NULL, 0);
    ocerz_watch_shadow = getenv("OCERZ_SHADOWST") != NULL;
    const char *et = getenv("OCERZ_EXCTRAP");
    if (et)
        ocerz_exc_trap = strtoull(et, NULL, 0);
    const char *st = getenv("OCERZ_SELTRAP");
    if (st)
        ocerz_sel_trap = strtoull(st, NULL, 0);
    const char *gt = getenv("OCERZ_ARGTRAP");
    if (gt)
        ocerz_arg_trap = strtoull(gt, NULL, 0);
    const char *ct = getenv("OCERZ_CTXTRAP");
    if (ct)
        ocerz_ctx_trap = strtoull(ct, NULL, 0);
    const char *bl = getenv("OCERZ_BT_LO");
    const char *bh = getenv("OCERZ_BT_HI");
    if (bl && bh) {
        ocerz_bt_lo = strtoull(bl, NULL, 0);
        ocerz_bt_hi = strtoull(bh, NULL, 0);
    }
    static stack_t altss;
    if (!altss.ss_sp) {
        altss.ss_size = SIGSTKSZ < 0x10000 ? 0x10000 : (size_t)SIGSTKSZ;
        altss.ss_sp = mmap(NULL, altss.ss_size, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANON, -1, 0);
        if (altss.ss_sp != MAP_FAILED)
            sigaltstack(&altss, NULL);
        else
            altss.ss_sp = NULL;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER | (altss.ss_sp ? SA_ONSTACK : 0);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGTRAP, &sa, NULL);
    sigaction(SIGSYS, &sa, NULL);
    if (getenv("OCERZ_ABORT_REPORT")) {
        struct sigaction ab;
        memset(&ab, 0, sizeof ab);
        ab.sa_sigaction = abort_report;
        ab.sa_flags = SA_SIGINFO | SA_RESETHAND;
        sigaction(SIGABRT, &ab, NULL);
    }

    struct sigaction as;
    memset(&as, 0, sizeof as);
    as.sa_sigaction = async_sig_handler;
    as.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGQUIT, &as, NULL);
    if (getenv("OCERZ_RIPDUMP")) {
        struct sigaction su;
        memset(&su, 0, sizeof su);
        su.sa_sigaction = ripdump_handler;
        su.sa_flags = SA_SIGINFO | SA_NODEFER;
        sigaction(SIGUSR1, &su, NULL);
    } else {
        sigaction(SIGUSR1, &as, NULL);
    }
    if (getenv("OCERZ_PORTDUMP")) {
        struct sigaction sp;
        memset(&sp, 0, sizeof sp);
        sp.sa_sigaction = portdump_handler;
        sp.sa_flags = SA_SIGINFO | SA_NODEFER;
        sigaction(SIGUSR2, &sp, NULL);
        fprintf(stderr, "ocerz: PORTDUMP[%d] armed\n", (int)getpid());
    }
    {
        struct sigaction st;
        memset(&st, 0, sizeof st);
        st.sa_sigaction = threaddump_handler;
        st.sa_flags = SA_SIGINFO | SA_NODEFER;
        sigaction(SIGINFO, &st, NULL);
    }
    g_vm = vm;
    if (vm->jit_enabled && !vm->jit)
        vm->jit = ocerz_jit_create(vm);
}

void ocerz_peek_dump(const char *tag)
{
    const char *pk = getenv("OCERZ_PEEK");
    if (!pk)
        return;
    fprintf(stderr, "ocerz: peek(%s):", tag ? tag : "");
    while (*pk) {
        uint64_t a = strtoull(pk, (char **)&pk, 0);
        if (*pk == ',')
            pk++;
        fprintf(stderr, " [%#llx]=", (unsigned long long)a);
        if (ocerz_addr_readable(a) || ocerz_cache_region((uintptr_t)a))
            fprintf(stderr, "%#llx", (unsigned long long)ocerz_ld(a, 8));
        else
            fprintf(stderr, "uncommitted");
        mach_vm_address_t ra = a;
        mach_vm_size_t rs = 0;
        vm_region_basic_info_data_64_t bi;
        mach_msg_type_number_t bc = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t ob = MACH_PORT_NULL;
        if (mach_vm_region(mach_task_self(), &ra, &rs, VM_REGION_BASIC_INFO_64,
                           (vm_region_info_t)&bi, &bc, &ob) == KERN_SUCCESS) {
            if (ob != MACH_PORT_NULL)
                mach_port_deallocate(mach_task_self(), ob);
            fprintf(stderr, "{region %#llx+%#llx %c%c%c}",
                    (unsigned long long)ra, (unsigned long long)rs,
                    bi.protection & VM_PROT_READ ? 'r' : '-',
                    bi.protection & VM_PROT_WRITE ? 'w' : '-',
                    bi.protection & VM_PROT_EXECUTE ? 'x' : '-');
        }
    }
    fprintf(stderr, "\n");
    fflush(stderr);

}

static uint64_t g_call_sentinel;
static pthread_once_t g_call_sentinel_once = PTHREAD_ONCE_INIT;

static void call_sentinel_init(void)
{
    void *want = (void *)(uintptr_t)0x500000000ull;
    void *p = mmap(want, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == want) {
        memset(p, 0xcc, 0x1000);
        g_call_sentinel = 0x500000000ull;
    } else {
        if (p != MAP_FAILED)
            munmap(p, 0x1000);
        g_call_sentinel = OCERZ_CALL_SENTINEL;
    }
    OCERZ_LOG("vm: call sentinel page at %#llx\n", (unsigned long long)g_call_sentinel);
}

uint64_t ocerz_vm_call_sentinel(void)
{
    pthread_once(&g_call_sentinel_once, call_sentinel_init);
    return g_call_sentinel;
}

/* A callback's cpu starts as a copy of its caller's, less two rings it has no use for, which are 6 of the struct's 8 KB
 * and made copying it most of what a callback cost.  Its return-address stack starts empty: a translated ret pops
 * only what the callback's own calls pushed, finds ras_top 0 below that and looks its target up, as it would after a
 * mismatch (where the ring wraps without that check, it starts zeroed instead).  Its syscall ring starts over. */
static void cpu_copy_for_call(OcerzCPU *dst, const OcerzCPU *src)
{
    const size_t ras0 = offsetof(OcerzCPU, ras), ras1 = offsetof(OcerzCPU, fp_ckpt);
    const size_t ring0 = offsetof(OcerzCPU, sysring), ring1 = offsetof(OcerzCPU, sysring_n);
    _Static_assert(offsetof(OcerzCPU, ras) < offsetof(OcerzCPU, fp_ckpt) &&
                   offsetof(OcerzCPU, fp_ckpt) < offsetof(OcerzCPU, sysring) &&
                   offsetof(OcerzCPU, sysring) < offsetof(OcerzCPU, sysring_n), "OcerzCPU's rings moved");
    memcpy(dst, src, ras0);
    memcpy((char *)dst + ras1, (const char *)src + ras1, ring0 - ras1);
    memcpy((char *)dst + ring1, (const char *)src + ring1, sizeof *dst - ring1);
    dst->ras_top = 0;
    dst->sysring_n = 0;
    if (ocerz_jit_ras_wraps())
        memset(dst->ras, 0, sizeof dst->ras);
}

static int vm_call_core(OcerzVM *vm, uint64_t func, OcerzGuestCall *call, int ngpr, int nxmm,
                        uint64_t stack_top, const uint64_t *context, uint32_t m32_sentinel)
{
    static const int ar[6] = { OCERZ_RDI, OCERZ_RSI, OCERZ_RDX, OCERZ_RCX, OCERZ_R8, OCERZ_R9 };
    pthread_once(&g_call_sentinel_once, call_sentinel_init);
    const uint64_t sentinel = m32_sentinel ? m32_sentinel : g_call_sentinel;
    OcerzCPU *prev_cpu = g_cur_cpu;
    OcerzCPU local;
    cpu_copy_for_call(&local, prev_cpu ? prev_cpu : &vm->cpu);
    local.sig_pending = prev_cpu ? __atomic_exchange_n(&prev_cpu->sig_pending, 0, __ATOMIC_SEQ_CST) : 0;
    memset(local.sig_host_rcvd, 0, sizeof local.sig_host_rcvd);
    memset(local.sig_delivered, 0, sizeof local.sig_delivered);
    local.terminated = 0;
    local.suspend_count = 0;
    local.susp_parked = 0;
    local.susp_host = 0;
    local.susp_have_gpr = 0;
    local.host_pthread = (void *)pthread_self();
    local.host_tsd = host_tsd_self();
    local.host_kport = pthread_mach_thread_np(pthread_self());
    local.bridge_depth = ocerz_bridge_depth_ptr();
    local.jit_lock_depth = ocerz_jit_lock_depth_ptr();
    pthread_threadid_np(NULL, &local.host_tid);
    uint32_t prev_kport = prev_cpu ? prev_cpu->host_kport : 0;
    for (int i = 0; i < ngpr && i < 6; i++)
        local.gpr[ar[i]] = call->gpr[i];
    for (int i = 0; i < nxmm && i < 8; i++) {
        local.xmm[i].lo = call->xmm[i];
        local.xmm[i].hi = 0;
    }
    if (context)
        local.gpr[OCERZ_R13] = *context;
    int nstack = call->nstack < 0 ? 0 : call->nstack > 16 ? 16 : call->nstack;
    uint64_t argbase, sp;
    if (m32_sentinel) {
        argbase = ((stack_top & ~0xfull) - 4 * (uint64_t)nstack) & ~0xfull;
        sp = argbase - 4;
        ocerz_st(sp, 4, sentinel);
        for (int i = 0; i < nstack; i++)
            ocerz_st(argbase + 4 * (uint64_t)i, 4, (uint32_t)call->stack[i]);
    } else {
        argbase = ((stack_top & ~0xfull) - 8 * (uint64_t)nstack) & ~0xfull;
        sp = argbase - 8;
        ocerz_st(sp, 8, sentinel);
        for (int i = 0; i < nstack; i++)
            ocerz_st(argbase + 8 * (uint64_t)i, 8, call->stack[i]);
    }
    local.gpr[OCERZ_RSP] = sp;
    local.rip = func;
    g_cur_cpu = &local;
    static unsigned long long icap, prof;
    static int icap_prof_init;
    if (!icap_prof_init) {
        const char *icap_s = getenv("OCERZ_ICAP");
        icap = icap_s ? strtoull(icap_s, NULL, 0) : 0;
        const char *prof_s = getenv("OCERZ_PROFILE");
        prof = prof_s ? strtoull(prof_s, NULL, 0) : 0;
        icap_prof_init = 1;
    }
    static uint64_t riptrap[16];
    static int riptrap_n = -1;
    static unsigned char riptrap_hit[16];
    if (riptrap_n < 0) {
        riptrap_n = 0;
        const char *rs = getenv("OCERZ_RIPLOG");
        while (rs && *rs && riptrap_n < 16) {
            riptrap[riptrap_n++] = strtoull(rs, (char **)&rs, 0);
            while (*rs == ',' || *rs == ' ') rs++;
        }
    }
    unsigned long long prof_next = prof ? vm->insn_count + prof : 0;

    static uint64_t mtrace_lo, mtrace_hi;
    static int mtrace_init;
    if (!mtrace_init) {
        mtrace_init = 1;
        const char *ml = getenv("OCERZ_TRACE_MAIN_LO");
        const char *mh = getenv("OCERZ_TRACE_MAIN_HI");
        if (ml && mh) {
            mtrace_lo = strtoull(ml, NULL, 0);
            mtrace_hi = strtoull(mh, NULL, 0);
        }
    }

    const int any_diag = (ocerz_exc_trap || ocerz_sel_trap || ocerz_arg_trap || ocerz_ctx_trap ||
                          ocerz_bt_lo || prof || riptrap_n > 0 || icap || mtrace_lo);
    sigjmp_buf jb;
    sigjmp_buf *prev_recover = g_sig_recover;
    g_sig_recover = &jb;
    const int outer_loops = t_guest_loops;
    const int cheap = !ENV_SET("OCERZ_NO_CHEAP_CALLBACK");
    if (!outer_loops || !cheap)
        ocerz_host_sigmask_clear("callback");
    t_guest_loops = outer_loops + 1;
    uint64_t jmark = ocerz_jit_thread_mark();
    int esc_r;
    int jumped = cheap ? sigsetjmp(jb, 0) : sigsetjmp(jb, 1);
    if (jumped && cheap)
        callback_recovered(&jb);
    if (jumped == 2)
        esc_r = t_jit_escape_r;
    else
        esc_r = 0;
    t_jit_escape_r = 0;
    ocerz_jit_thread_restore(jmark);
    g_cur_cpu = &local;
    ocerz_apply_mxcsr_round(local.mxcsr);
    if (prev_cpu) {
        pthread_mutex_lock(&g_cpus_lock);
        prev_cpu->host_kport = 0;
        pthread_mutex_unlock(&g_cpus_lock);
    }
    ocerz_cpu_register(&local);
    while (local.rip != sentinel && !vm->exited && !local.terminated) {
        ocerz_vm_suspend_point(&local);
        if (local.sig_stop_n)
            ocerz_jit_signal_unstop(vm, &local);
        if (!esc_r && !local.interp_once && !m32_active && !g_no_signal_stop &&
            ((__atomic_load_n(&local.sig_pending, __ATOMIC_RELAXED) & ~local.sig_mask) ||
             ocerz_peek_pending_async_sig()))
            ocerz_guest_deliver_pending(vm, &local);
        g_riphist[g_riphist_n++ & 31] = local.rip;
        int r;
        int mtrace_hit = 0;
        if (__builtin_expect(any_diag, 0)) {
        if (ocerz_exc_trap && local.rip == ocerz_exc_trap)
            ocerz_exc_report(&local);
        if (ocerz_arg_trap && local.rip == ocerz_arg_trap)
            arg_trap_report(&local);
        if (ocerz_sel_trap && local.rip == ocerz_sel_trap)
            sel_trap_report(&local);
        if (ocerz_ctx_trap && local.rip == ocerz_ctx_trap)
            ctx_trap_report(&local);
        if (ocerz_bt_lo && local.rip >= ocerz_bt_lo && local.rip < ocerz_bt_hi)
            ocerz_bt_report(&local);
        if (prof && vm->insn_count >= prof_next) {
            prof_next = vm->insn_count + prof;
            fprintf(stderr, "ocerz: PROFILE icount=%llu rip=%#llx\n",
                    (unsigned long long)vm->insn_count, (unsigned long long)local.rip);
        }
        for (int t = 0; t < riptrap_n; t++) {
            if (local.rip == riptrap[t] && riptrap_hit[t] < 40) {
                riptrap_hit[t]++;
                fprintf(stderr, "ocerz: RIPLOG hit %#llx (#%d) icount=%llu rdi=%#llx rsi=%#llx rdx=%#llx rbx=%#llx r14=%#llx\n",
                        (unsigned long long)riptrap[t], riptrap_hit[t],
                        (unsigned long long)vm->insn_count,
                        (unsigned long long)local.gpr[OCERZ_RDI],
                        (unsigned long long)local.gpr[OCERZ_RSI],
                        (unsigned long long)local.gpr[OCERZ_RDX],
                        (unsigned long long)local.gpr[OCERZ_RBX],
                        (unsigned long long)local.gpr[OCERZ_R14]);
            }
        }
        if (icap && vm->insn_count > icap) {
            ocerz_cpu_dump(&local, stderr);
            uint64_t fp = local.gpr[OCERZ_RBP];
            fprintf(stderr, "ocerz: rbp-chain:");
            for (int d = 0; d < 200 && fp >= 0x300000000ull; d++) {
                uint64_t ret = ocerz_ld(fp + 8, 8);
                fprintf(stderr, " %#llx", (unsigned long long)ret);
                uint64_t nf = ocerz_ld(fp, 8);
                if (nf <= fp) break;
                fp = nf;
            }
            fprintf(stderr, "\n");
            fprintf(stderr, "ocerz: ICAP hit at %llu instructions, func=%#llx\n",
                    (unsigned long long)vm->insn_count, (unsigned long long)func);
            _exit(126);
        }
        if (mtrace_lo && local.rip >= mtrace_lo && local.rip < mtrace_hi) {
            fprintf(stderr, "MT %#llx rax=%#llx rdi=%#llx rsi=%#llx rsp=%#llx [rsp]=%#llx"
                            " rbx=%#llx rbp=%#llx r12=%#llx r13=%#llx r14=%#llx r15=%#llx\n",
                    (unsigned long long)local.rip,
                    (unsigned long long)local.gpr[OCERZ_RAX],
                    (unsigned long long)local.gpr[OCERZ_RDI],
                    (unsigned long long)local.gpr[OCERZ_RSI],
                    (unsigned long long)local.gpr[OCERZ_RSP],
                    (unsigned long long)ocerz_ld(local.gpr[OCERZ_RSP], 8),
                    (unsigned long long)local.gpr[OCERZ_RBX],
                    (unsigned long long)local.gpr[OCERZ_RBP],
                    (unsigned long long)local.gpr[OCERZ_R12],
                    (unsigned long long)local.gpr[OCERZ_R13],
                    (unsigned long long)local.gpr[OCERZ_R14],
                    (unsigned long long)local.gpr[OCERZ_R15]);
            mtrace_hit = 1;
        }
        }

        if (ocerz_engine_run) {
            r = ocerz_engine_run(vm, &local);
        } else if (esc_r) {
            r = esc_r;
            esc_r = 0;
            if (r == OCERZ_EUNSUP)
                r = ocerz_interp_step(vm, &local);
        } else if (mtrace_hit || local.interp_once) {
            int was_once = local.interp_once;
            local.interp_once = 0;
            r = ocerz_interp_step(vm, &local);
            if (was_once && getenv("OCERZ_CPFAULTLOG"))
                fprintf(stderr, "ocerz: INTERP-ONCE done -> rip=%#llx rax=%#llx rcx=%#llx rdx=%#llx r=%d\n",
                        (unsigned long long)local.rip, (unsigned long long)local.gpr[OCERZ_RAX],
                        (unsigned long long)local.gpr[OCERZ_RCX], (unsigned long long)local.gpr[OCERZ_RDX], r);
        } else if (vm->jit_enabled && (vm->jit || (vm->jit = ocerz_jit_create(vm)))) {
            r = ocerz_jit_step(vm, &local);
            if (r == OCERZ_EUNSUP)
                r = ocerz_interp_step(vm, &local);
        } else {
            r = ocerz_interp_step(vm, &local);
        }
        if (r == OCERZ_STEP_EXIT)
            break;
        if (r == OCERZ_STEP_FATAL) {
            static int forcetol = -1;
            if (forcetol < 0) forcetol = getenv("OCERZ_INITTOL") ? 1 : 0;
            if (ocerz_init_tolerant || forcetol) {
                fprintf(stderr,
                        "ocerz: init-skip: initializer %#llx faulted at rip=%#llx (skipped, process continues)\n",
                        (unsigned long long)func, (unsigned long long)local.rip);
                break;
            }

            {
                uint64_t frames[24];
                int nframes = 0;
                fprintf(stderr, "ocerz: initabort-bt rip=%#llx", (unsigned long long)local.rip);
                uint64_t fp = local.gpr[OCERZ_RBP];
                for (int d = 0; d < 24 && fp >= 0x10000; d++) {
                    uint64_t ra = ocerz_addr_readable(fp + 8)
                                ? ocerz_ld(fp + 8, 8) : 0;
                    fprintf(stderr, " %#llx", (unsigned long long)ra);
                    frames[nframes++] = ra;
                    uint64_t nf = ocerz_addr_readable(fp)
                                ? ocerz_ld(fp, 8) : 0;
                    if (nf <= fp) break;
                    fp = nf;
                }
                fprintf(stderr, "\n");
                uint64_t rb = 0;
                const char *rn = ocerz_dyld_name_for_addr(local.rip, &rb);
                if (rn)
                    fprintf(stderr, "    frame %#llx %s+%#llx\n",
                            (unsigned long long)local.rip, rn, (unsigned long long)(local.rip - rb));
                for (int d = 0; d < nframes; d++) {
                    uint64_t b = 0;
                    const char *n = ocerz_dyld_name_for_addr(frames[d], &b);
                    if (n)
                        fprintf(stderr, "    frame %#llx %s+%#llx\n",
                                (unsigned long long)frames[d], n, (unsigned long long)(frames[d] - b));
                }
            }
            ocerz_cpu_dump(&local, stderr);
            ocerz_peek_dump("fatal");
            OCERZ_FATAL("initializer call to %#llx aborted after %llu instructions\n",
                        (unsigned long long)func, (unsigned long long)vm->insn_count);
            _exit(125);
        }
    }
    if (local.sig_stop_n)
        ocerz_jit_signal_unstop(vm, &local);
    ocerz_cpu_unregister(&local);
    if (prev_cpu) {
        pthread_mutex_lock(&g_cpus_lock);
        prev_cpu->host_kport = prev_kport;
        pthread_mutex_unlock(&g_cpus_lock);
    }
    t_guest_loops = outer_loops;
    g_sig_recover = prev_recover;
    if (prev_cpu && vm->jit_ordered_required)
        __atomic_store_n(&prev_cpu->ras_top, 0, __ATOMIC_RELEASE);
    g_cur_cpu = prev_cpu;
    {
        uint64_t left = __atomic_exchange_n(&local.sig_pending, 0, __ATOMIC_SEQ_CST);
        if (prev_cpu) {
            if (left) {
                __atomic_or_fetch(&prev_cpu->sig_pending, left, __ATOMIC_SEQ_CST);
                prev_cpu->nested_sig_handback++;
            }
            for (int s = 1; s < 32; s++) {
                if (local.sig_host_rcvd[s])
                    __atomic_fetch_add(&prev_cpu->sig_host_rcvd[s], local.sig_host_rcvd[s], __ATOMIC_RELAXED);
                if (local.sig_delivered[s])
                    __atomic_fetch_add(&prev_cpu->sig_delivered[s], local.sig_delivered[s], __ATOMIC_RELAXED);
            }
        } else if (left) {
            __atomic_or_fetch(&g_pending_async_mask, (uint32_t)(left << 1), __ATOMIC_SEQ_CST);
        }
    }
    call->rax = local.gpr[OCERZ_RAX];
    call->xmm0 = local.xmm[0].lo;
    call->rdx = local.gpr[OCERZ_RDX];
    call->xmm1 = local.xmm[1].lo;
    if (m32_sentinel) {
        call->rax &= 0xffffffffull;
        call->rdx &= 0xffffffffull;
        memcpy(&call->xmm0, &local.fpr[local.ftop & 7], 8);
    }
    return (local.rip != sentinel || vm->exited) ? 1 : 0;
}

int ocerz_vm_call32(OcerzVM *vm, uint32_t func, OcerzGuestCall *call, uint32_t stack_top, uint32_t sentinel)
{
    return vm_call_core(vm, func, call, 0, 0, stack_top, NULL, sentinel);
}

uint64_t ocerz_vm_call(OcerzVM *vm, uint64_t func, const uint64_t *args, int nargs, uint64_t stack_top)
{
    OcerzGuestCall call;
    for (int i = 0; i < nargs && i < 6; i++)
        call.gpr[i] = args[i];
    call.nstack = 0;
    vm_call_core(vm, func, &call, nargs, 0, stack_top, NULL, 0);
    return call.rax;
}

int ocerz_vm_call_abi(OcerzVM *vm, uint64_t func, OcerzGuestCall *call, uint64_t stack_top)
{
    return vm_call_core(vm, func, call, 6, 8, stack_top, NULL, 0);
}

int ocerz_vm_call_swift_context(OcerzVM *vm, uint64_t func, uint64_t context, uint64_t stack_top)
{
    OcerzGuestCall call;
    memset(&call, 0, sizeof call);
    return vm_call_core(vm, func, &call, 0, 0, stack_top, &context, 0);
}

#define OCERZ_ATTACH_REGION 0x200000ull
#define OCERZ_ATTACH_BLOCK 0x1f0000ull
#define OCERZ_ATTACH_GS 0xe0ull

typedef struct AttachedThread {
    OcerzCPU cpu;
    uint64_t region;
} AttachedThread;

#define OCERZ_ATTACH_MAX 1024

static __thread AttachedThread *g_attached;
static struct {
    pthread_t thread;
    uint64_t region;
} g_attach_stacks[OCERZ_ATTACH_MAX];
static int g_attach_stacks_n;
static pthread_key_t g_attach_key;
static _Atomic int g_attach_key_ok;
static pthread_once_t g_attach_once = PTHREAD_ONCE_INIT;

static void attach_release(AttachedThread *at)
{
    pthread_t self = pthread_self();
    pthread_mutex_lock(&g_cpus_lock);
    for (int i = 0; i < g_cpus_n; i++) {
        if (g_cpus[i] == &at->cpu || pthread_equal(g_cpu_threads[i], self)) {
            int last = --g_cpus_n;
            g_cpus[i] = g_cpus[last];
            g_cpu_threads[i] = g_cpu_threads[last];
            g_cpus[last] = NULL;
            i--;
        }
    }
    for (int i = 0; i < g_attach_stacks_n; i++) {
        if (g_attach_stacks[i].region == at->region) {
            g_attach_stacks[i] = g_attach_stacks[--g_attach_stacks_n];
            break;
        }
    }
    pthread_mutex_unlock(&g_cpus_lock);
    g_attached = NULL;
    g_cur_cpu = NULL;
    ocerz_tlv_release_thread(at->cpu.gs_base);
    ocerz_unmap(at->region, OCERZ_ATTACH_REGION);
    free(at->cpu.btrace);
    free(at);
}

static void attach_thread_exit(void *arg)
{
    if (arg)
        attach_release((AttachedThread *)arg);
}

static void attach_key_init(void)
{
    if (pthread_key_create(&g_attach_key, attach_thread_exit) == 0)
        g_attach_key_ok = 1;
}

static AttachedThread *attach_record(void)
{
    if (g_attached)
        return g_attached;
    if (!g_attach_key_ok)
        return NULL;
    return (AttachedThread *)pthread_getspecific(g_attach_key);
}

static int attach_cpu_number(void)
{
    static _Atomic int seq;
    static _Atomic int ncpu;
    int n = ncpu;
    if (!n) {
        size_t sz = sizeof n;
        if (sysctlbyname("hw.activecpu", &n, &sz, NULL, 0) != 0 || n < 1)
            n = 1;
        ncpu = n;
    }
    int idx = seq++;
    return 1 + idx % (n > 1 ? n - 1 : 1);
}

OcerzCPU *ocerz_thread_attach(OcerzVM *vm)
{
    if (g_cur_cpu)
        return g_cur_cpu;
    if (!vm)
        return NULL;
    AttachedThread *at = attach_record();
    if (at) {
        g_attached = at;
        g_cur_cpu = &at->cpu;
        return &at->cpu;
    }

    uint64_t tid = 0;
    pthread_threadid_np(NULL, &tid);
    pthread_once(&g_attach_once, attach_key_init);
    if (!g_attach_key_ok) {
        fprintf(stderr,
                "ocerz: vm: cannot attach host thread %#llx: no pthread key could be created to"
                " tear its guest personality down when it exits\n",
                (unsigned long long)tid);
        return NULL;
    }
    uint64_t region = ocerz_map_anywhere(OCERZ_ATTACH_REGION, PROT_READ | PROT_WRITE);
    if (!region) {
        fprintf(stderr,
                "ocerz: vm: cannot attach host thread %#llx: no room in guest memory for its"
                " %#llx-byte guest stack and thread block\n",
                (unsigned long long)tid, (unsigned long long)OCERZ_ATTACH_REGION);
        return NULL;
    }
    at = (AttachedThread *)calloc(1, sizeof *at);
    if (!at) {
        ocerz_unmap(region, OCERZ_ATTACH_REGION);
        fprintf(stderr, "ocerz: vm: cannot attach host thread %#llx: no memory for its guest cpu\n",
                (unsigned long long)tid);
        return NULL;
    }

    at->region = region;
    OcerzCPU *cpu = &at->cpu;
    cpu->vm = vm;
    ocerz_cpu_reset(cpu);
    cpu->cpu_number = attach_cpu_number();
    cpu->cur_sys_class = -1;
    uint64_t block = region + OCERZ_ATTACH_BLOCK;
    uint64_t gs = block + OCERZ_ATTACH_GS;
    ocerz_st(gs, 8, block);
    ocerz_st(gs - 8, 8, tid);
    cpu->gs_base = gs;
    cpu->gpr[OCERZ_RSP] = block & ~0xfull;
    cpu->host_pthread = (void *)pthread_self();
    cpu->host_tsd = host_tsd_self();
    cpu->host_kport = pthread_mach_thread_np(pthread_self());
    cpu->bridge_depth = ocerz_bridge_depth_ptr();
    cpu->jit_lock_depth = ocerz_jit_lock_depth_ptr();
    cpu->host_tid = tid;

    if (pthread_setspecific(g_attach_key, at) != 0) {
        ocerz_unmap(region, OCERZ_ATTACH_REGION);
        free(at);
        fprintf(stderr,
                "ocerz: vm: cannot attach host thread %#llx: its guest personality could not be"
                " recorded for teardown\n",
                (unsigned long long)tid);
        return NULL;
    }
    /* A thread that runs guest code is cancelled only inside a bridged call that waits (sysbridge.c,
       ocerz_sys_cancel_open), never inside ocerz, where it could hold a lock. */
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
    ocerz_jit_thread_appears(vm);
    ocerz_jit_hwtso_thread(vm);
    ocerz_cpu_register(cpu);
    pthread_mutex_lock(&g_cpus_lock);
    if (g_attach_stacks_n < OCERZ_ATTACH_MAX) {
        g_attach_stacks[g_attach_stacks_n].thread = pthread_self();
        g_attach_stacks[g_attach_stacks_n].region = region;
        g_attach_stacks_n++;
    }
    pthread_mutex_unlock(&g_cpus_lock);
    g_attached = at;
    g_cur_cpu = cpu;
    return cpu;
}

static uint64_t g_main_stack_lo, g_main_stack_hi;

void ocerz_vm_set_main_stack(uint64_t lo, uint64_t hi)
{
    g_main_stack_lo = lo;
    g_main_stack_hi = hi;
}

int ocerz_vm_guest_stack(OcerzVM *vm, void *host_pthread, uint64_t *lo, uint64_t *hi)
{
    pthread_t thread = (pthread_t)host_pthread;
    int found = 0;
    pthread_mutex_lock(&g_cpus_lock);
    for (int i = 0; i < g_attach_stacks_n && !found; i++) {
        if (pthread_equal(g_attach_stacks[i].thread, thread)) {
            *lo = g_attach_stacks[i].region;
            *hi = g_attach_stacks[i].region + OCERZ_ATTACH_BLOCK;
            found = 1;
        }
    }
    for (int i = 0; i < g_cpus_n && !found; i++) {
        uint64_t main_hi = g_main_stack_hi ? g_main_stack_hi : vm ? vm->stack_hi : 0;
        if (g_cpus[i] && main_hi && pthread_equal(g_cpu_threads[i], thread)) {
            *lo = g_main_stack_hi ? g_main_stack_lo : vm->stack_lo;
            *hi = main_hi;
            found = 1;
        }
    }
    pthread_mutex_unlock(&g_cpus_lock);
    return found;
}

void ocerz_thread_detach(void)
{
    AttachedThread *at = attach_record();
    if (!at)
        return;
    if (g_cur_cpu && g_cur_cpu != &at->cpu) {
        uint64_t tid = 0;
        pthread_threadid_np(NULL, &tid);
        fprintf(stderr,
                "ocerz: vm: ocerz_thread_detach was called on host thread %#llx while guest code is"
                " running on it; its guest personality, cpu#%d, stays attached\n",
                (unsigned long long)tid, at->cpu.cpu_number);
        return;
    }
    pthread_setspecific(g_attach_key, NULL);
    attach_release(at);
}

static void ocerz_kick_handler(int sig, siginfo_t *si, void *uc)
{
    (void)sig; (void)si;
    if (ocerz_engine_async && uc)
        ocerz_engine_async(uc);
}
static void ocerz_install_kick_handler(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = ocerz_kick_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGEMT, &sa, NULL);
}

static void *ocerz_unstick_thread(void *arg)
{
    (void)arg;
    static int lg = -1;
    if (lg < 0) lg = getenv("OCERZ_UNSTICKLOG") ? 1 : 0;
    static int kick_all = -1;
    if (kick_all < 0) kick_all = getenv("OCERZ_UNSTICK_ALL") ? 1 : 0;
    static int wauto = -1;
    static uint64_t wbase;
    if (wauto < 0) {
        const char *w = getenv("OCERZ_WATCH");
        const char *b = getenv("OCERZ_MACDRVDUMP");
        wauto = (w && strcmp(w, "auto") == 0 && b) ? 1 : 0;
        wbase = b ? strtoull(b, NULL, 0) : 0;
    }
    for (;;) {
        struct timespec ts = { 0, 250 * 1000 * 1000 };
        nanosleep(&ts, NULL);
        if (wauto == 1) {
            uint64_t slot = wbase + 0x560f0;
            if (ocerz_addr_readable(slot)) {
                uint64_t ctrl = ocerz_ld(slot, 8);
                if (ctrl && ocerz_addr_readable(ctrl + 0x10)) {
                    uint64_t src = ocerz_ld(ctrl + 0x10, 8);
                    if (src && ocerz_addr_readable(src + 0x30)) {
                        ocerz_watch_addr = src + 0x10;
                        ocerz_watch_len = 0x20;
                        fprintf(stderr, "ocerz: WATCH-AUTO[%d] resolved %#llx\n",
                                (int)getpid(), (unsigned long long)ocerz_watch_addr);
                        wauto = 2;
                    }
                }
            }
        }
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        pthread_mutex_lock(&g_cpus_lock);
        for (int i = 0; i < g_cpus_n; i++) {
            uint64_t t0 = g_cpus[i]->block_since_ns;
            int sigonly = g_cpus[i]->block_sigonly;
            int signalled = (g_cpus[i]->sig_pending & ~g_cpus[i]->sig_mask) && now - t0 > 50ull * 1000 * 1000;
            int due = signalled || (!sigonly && now - t0 > 800ull * 1000 * 1000 && (kick_all || !g_cpus[i]->block_nokick));
            if (t0 && due) {
                g_cpus[i]->block_since_ns = now;
                if (lg)
                    fprintf(stderr, "ocerz: UNSTICK[%d] kicking cpu#%u (blocked %llums) what=%d rip=%#llx\n",
                            (int)getpid(), g_cpus[i]->cpu_number,
                            (unsigned long long)((now - t0) / 1000000),
                            g_cpus[i]->block_what,
                            (unsigned long long)g_cpus[i]->rip);
                pthread_kill(g_cpu_threads[i], SIGEMT);
            }
            uint64_t bs = g_cpus[i]->block_started_ns;
            static uint64_t warned[OCERZ_MAX_CPUS];
            if (bs && now > bs && now - bs > 5000000000ull && warned[i] != bs) {
                warned[i] = bs;
                fprintf(stderr, "ocerz: BLOCKED[%d] cpu#%u trap=%d for %llus rip=%#llx a0=%#llx a1=%#llx a2=%#llx",
                        (int)getpid(), g_cpus[i]->cpu_number, g_cpus[i]->block_what,
                        (unsigned long long)((now - bs) / 1000000000ull),
                        (unsigned long long)g_cpus[i]->rip,
                        (unsigned long long)g_cpus[i]->gpr[OCERZ_RDI],
                        (unsigned long long)g_cpus[i]->gpr[OCERZ_RSI],
                        (unsigned long long)g_cpus[i]->gpr[OCERZ_RDX]);
                if (getenv("OCERZ_BLOCKBT")) {
                    uint64_t sp = g_cpus[i]->gpr[OCERZ_RSP], fp = g_cpus[i]->gpr[5];
                    if (sp && !(sp & 7) && ocerz_addr_readable(sp))
                        fprintf(stderr, " bt=%#llx", (unsigned long long)ocerz_ld(sp, 8));
                    for (int fj = 0; fj < 8 && fp && !(fp & 7) &&
                                     ocerz_addr_readable(fp) && ocerz_addr_readable(fp + 8); fj++) {
                        fprintf(stderr, ",%#llx", (unsigned long long)ocerz_ld(fp + 8, 8));
                        fp = ocerz_ld(fp, 8);
                    }
                }
                fputc('\n', stderr);
            }
        }
        {
            static unsigned bt_quiet[OCERZ_MAX_CPUS];
            static int bt_latched;
            if (!bt_latched && g_cpus_n > 0 && g_cpus[0]->btrace) {
                if (__atomic_load_n(&g_btrace_req, __ATOMIC_ACQUIRE)) {
                    bt_latched = 1;
                    for (int i = 0; i < g_cpus_n; i++)
                        __atomic_store_n(&g_cpus[i]->btrace_mask, 0u, __ATOMIC_RELEASE);
                    const char *e = getenv("OCERZ_BTRACE_DEPTH");
                    uint32_t depth = e ? (uint32_t)strtoul(e, NULL, 0) : 400;
                    for (int i = 0; i < g_cpus_n; i++) {
                        OcerzCPU *c = g_cpus[i];
                        if (!c->btrace) continue;
                        uint32_t bn = c->btrace_n, m = (1u << 16) - 1;
                        fprintf(stderr, "ocerz: BTRACE[%d] cpu#%u tid=%#llx quiet=%u n=%u\n",
                                (int)getpid(), c->cpu_number,
                                (unsigned long long)(ocerz_addr_readable(c->gs_base + 0x18)
                                                     ? ocerz_ld(c->gs_base + 0x18, 8) : 0),
                                bt_quiet[i], bn);
                        for (uint32_t k = 1; k <= depth && k <= bn; k++)
                            fprintf(stderr, "  %u %#llx\n", k,
                                    (unsigned long long)c->btrace[(bn - k) & m]);
                    }
                    fflush(stderr);
                }
            }
        }
        pthread_mutex_unlock(&g_cpus_lock);
    }
    return NULL;
}
void ocerz_unstick_start(void)
{
    if (getenv("OCERZ_NO_UNSTICK"))
        return;
    int expected = 0;
    if (!__atomic_compare_exchange_n(&g_unstick_started, &expected, 1, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    pthread_t t;
    if (pthread_create(&t, NULL, ocerz_unstick_thread, NULL) == 0) {
        pthread_detach(t);
    } else {
        __atomic_store_n(&g_unstick_started, 0, __ATOMIC_RELEASE);
    }
}

/*
 * Exit stops every other guest thread: their loops leave at the stop sites
 * ocerz_jit_request_stop rewrites, and the signal below interrupts their
 * waits.  A process whose only guest thread is the one exiting has nobody to
 * stop, and rewriting every stop site and invalidating the whole arena cost a
 * warm tclsh start 3 ms of its 87, so then only the flag is set.
 */
void ocerz_vm_request_exit(OcerzVM *vm, int code)
{
    vm->exit_code = code;
    __atomic_store_n(&vm->exited, 1, __ATOMIC_SEQ_CST);

    pthread_t self = pthread_self();
    static int all = -1;
    if (all < 0)
        all = getenv("OCERZ_EXIT_STOP_ALL") ? 1 : 0;
    pthread_mutex_lock(&g_cpus_lock);
    int others = 0;
    for (int i = 0; i < g_cpus_n; i++)
        others += !pthread_equal(g_cpu_threads[i], self);
    pthread_mutex_unlock(&g_cpus_lock);
    ocerz_jit_request_stop_ex(vm, others || all);

    pthread_mutex_lock(&g_cpus_lock);
    for (int i = 0; i < g_cpus_n; i++)
        __atomic_store_n(&g_cpus[i]->interrupt, 1, __ATOMIC_SEQ_CST);
    for (int i = 0; i < g_cpus_n; i++)
        if (!pthread_equal(g_cpu_threads[i], self))
            pthread_kill(g_cpu_threads[i], SIGEMT);
    pthread_mutex_unlock(&g_cpus_lock);
}

static void vm_fatal_where(const OcerzCPU *cpu)
{
    uint64_t at[13];
    int n = 0;
    at[n++] = cpu->rip;
    uint64_t fp = cpu->gpr[OCERZ_RBP];
    while (n < 13 && fp >= 0x300000000ull) {
        at[n++] = ocerz_ld(fp + 8, 8);
        uint64_t nf = ocerz_ld(fp, 8);
        if (nf <= fp)
            break;
        fp = nf;
    }
    fprintf(stderr, "ocerz: where:");
    for (int k = 0; k < n; k++) {
        uint64_t base = 0;
        const char *name = ocerz_dyld_name_for_addr(at[k], &base);
        const char *leaf = name ? strrchr(name, '/') : NULL;
        if (name)
            fprintf(stderr, " %s+%#llx", leaf ? leaf + 1 : name, (unsigned long long)(at[k] - base));
        else
            fprintf(stderr, " ?");
    }
    fprintf(stderr, "\n");
}

static int vm_run_cpu(OcerzVM *vm, OcerzCPU *cpu);
int (*ocerz_engine_run)(OcerzVM *vm, OcerzCPU *cpu);

int ocerz_vm_run_cpu(OcerzVM *vm, OcerzCPU *cpu)
{
    ocerz_jit_hwtso_thread(vm);   /* before any guest code, interpreted too (src/cpu.c) */
    int counted = cpu != &vm->cpu && ocerz_jit_sr_thread_start();   /* main runs from ocerz_jit_create */
    int rc = vm_run_cpu(vm, cpu);
    if (counted)
        ocerz_jit_sr_thread_end();
    return rc;
}
static int vm_run_cpu(OcerzVM *vm, OcerzCPU *cpu)
{
    static int trace_init;
    static uint64_t trace_lo, trace_hi;
    if (!__atomic_load_n(&trace_init, __ATOMIC_ACQUIRE)) {
        const char *tlo = getenv("OCERZ_TRACE_LO");
        const char *thi = getenv("OCERZ_TRACE_HI");
        trace_lo = tlo ? strtoull(tlo, NULL, 0) : 0;
        trace_hi = thi ? strtoull(thi, NULL, 0) : 0;
        __atomic_store_n(&trace_init, 1, __ATOMIC_RELEASE);
    }
    sigjmp_buf jb;
    OcerzCPU *prev_cpu = g_cur_cpu;
    sigjmp_buf *prev_recover = g_sig_recover;
    g_sig_recover = &jb;

    ocerz_cpu_register(cpu);
    pthread_threadid_np(NULL, &cpu->host_tid);
    cpu->cur_sys_class = -1;
    ocerz_host_sigmask_clear("run_cpu");
    const int outer_loops = t_guest_loops;
    t_guest_loops = outer_loops + 1;
    uint64_t jmark = ocerz_jit_thread_mark();
    int esc_r;
    switch (sigsetjmp(jb, 1)) {
    case 0:
        esc_r = 0;
        break;
    case 2:
        esc_r = t_jit_escape_r;
        break;
    default:
        esc_r = 0;
        if (ENV_SET("OCERZ_CPUREG_LOG")) {
            static _Atomic unsigned recov;
            fprintf(stderr, "ocerz: CPUREG recovery #%u (old code would leak a dangling entry here)\n",
                    ++recov);
        }
        break;
    }
    t_jit_escape_r = 0;
    ocerz_jit_thread_restore(jmark);
    g_cur_cpu = cpu;
    cpu->host_pthread = (void *)pthread_self();
    cpu->host_tsd = host_tsd_self();
    cpu->host_kport = pthread_mach_thread_np(pthread_self());
    cpu->bridge_depth = ocerz_bridge_depth_ptr();
    cpu->jit_lock_depth = ocerz_jit_lock_depth_ptr();
    ocerz_apply_mxcsr_round(cpu->mxcsr);

    while (!vm->exited && !cpu->terminated && !cpu->interrupt) {
        ocerz_vm_suspend_point(cpu);
        if (cpu->sig_stop_n)
            ocerz_jit_signal_unstop(vm, cpu);
        /* between two steps the guest state is all in cpu, so a pending signal is
         * delivered here, not only after a system call */
        if (!esc_r && !cpu->interp_once && !m32_active && !g_no_signal_stop &&
            ((__atomic_load_n(&cpu->sig_pending, __ATOMIC_RELAXED) & ~cpu->sig_mask) ||
             ocerz_peek_pending_async_sig()))
            ocerz_guest_deliver_pending(vm, cpu);
        g_riphist[g_riphist_n++ & 31] = cpu->rip;
        int r;
        if (ocerz_exc_trap && cpu->rip == ocerz_exc_trap)
            ocerz_exc_report(cpu);
        if (ocerz_arg_trap && cpu->rip == ocerz_arg_trap)
            arg_trap_report(cpu);
        if (ocerz_sel_trap && cpu->rip == ocerz_sel_trap)
            sel_trap_report(cpu);
        if (ocerz_ctx_trap && cpu->rip == ocerz_ctx_trap)
            ctx_trap_report(cpu);
        if (ocerz_bt_lo && cpu->rip >= ocerz_bt_lo && cpu->rip < ocerz_bt_hi)
            ocerz_bt_report(cpu);
        if (trace_lo && cpu->rip >= trace_lo && cpu->rip < trace_hi) {
            {
                static long peek = -2;
                if (peek == -2) { const char *e = getenv("OCERZ_TRACE_PEEK"); peek = e ? strtol(e, NULL, 0) : -1; }
                if (peek >= 0) {
                    uint64_t r13 = cpu->gpr[OCERZ_R13], rbp = cpu->gpr[OCERZ_RBP];
                    uint64_t rsp = cpu->gpr[OCERZ_RSP];
                    fprintf(stderr, "WP [rsp]=%#llx [rsp+8]=%#llx [rsp+16]=%#llx r13[%#lx]=%#llx r13[%#lx]=%#llx [rbp+8]=%#llx rbx=%#llx\n",
                            ocerz_addr_readable(rsp) ? (unsigned long long)ocerz_ld(rsp, 8) : 0ull,
                            ocerz_addr_readable(rsp + 8) ? (unsigned long long)ocerz_ld(rsp + 8, 8) : 0ull,
                            ocerz_addr_readable(rsp + 16) ? (unsigned long long)ocerz_ld(rsp + 16, 8) : 0ull, peek,
                            ocerz_addr_readable(r13 + (uint64_t)peek) ? (unsigned long long)ocerz_ld(r13 + (uint64_t)peek, 8) : 0ull, peek + 8,
                            ocerz_addr_readable(r13 + (uint64_t)peek + 8) ? (unsigned long long)ocerz_ld(r13 + (uint64_t)peek + 8, 8) : 0ull,
                            ocerz_addr_readable(rbp + 8) ? (unsigned long long)ocerz_ld(rbp + 8, 8) : 0ull,
                            (unsigned long long)cpu->gpr[OCERZ_RBX]);
                }
            }
            fprintf(stderr, "WT %#llx rax=%#llx rcx=%#llx rdi=%#llx rsi=%#llx r8=%#llx r12=%#llx rsp=%#llx rbp=%#llx r13=%#llx r15=%#llx\n",
                    (unsigned long long)cpu->rip, (unsigned long long)cpu->gpr[OCERZ_RAX],
                    (unsigned long long)cpu->gpr[OCERZ_RCX],
                    (unsigned long long)cpu->gpr[OCERZ_RDI], (unsigned long long)cpu->gpr[OCERZ_RSI],
                    (unsigned long long)cpu->gpr[OCERZ_R8], (unsigned long long)cpu->gpr[OCERZ_R12],
                    (unsigned long long)cpu->gpr[OCERZ_RSP], (unsigned long long)cpu->gpr[OCERZ_RBP],
                    (unsigned long long)cpu->gpr[OCERZ_R13], (unsigned long long)cpu->gpr[OCERZ_R15]);
            r = ocerz_interp_step(vm, cpu);
            if (r == OCERZ_STEP_EXIT)
                break;
            if (r == OCERZ_STEP_FATAL)
                goto fatal;
            continue;
        }
        if (ocerz_engine_run) {
            r = ocerz_engine_run(vm, cpu);
        } else if (esc_r) {
            r = esc_r;
            esc_r = 0;
            if (r == OCERZ_EUNSUP)
                r = ocerz_interp_step(vm, cpu);
        } else if (cpu->interp_once) {
            cpu->interp_once = 0;
            r = ocerz_interp_step(vm, cpu);
        } else if (vm->jit_enabled && (vm->jit || (vm->jit = ocerz_jit_create(vm)))) {
            r = ocerz_jit_step(vm, cpu);
            if (r == OCERZ_EUNSUP)
                r = ocerz_interp_step(vm, cpu);
        } else {
            r = ocerz_interp_step(vm, cpu);
        }
        if (r == OCERZ_STEP_EXIT)
            break;
        if (r == OCERZ_STEP_FATAL) {
        fatal:
            ocerz_cpu_dump(cpu, stderr);
            uint64_t fp = cpu->gpr[OCERZ_RBP];
            fprintf(stderr, "ocerz: rbp-chain:");
            for (int d = 0; d < 40 && fp >= 0x300000000ull; d++) {
                fprintf(stderr, " %#llx", (unsigned long long)ocerz_ld(fp + 8, 8));
                uint64_t nf = ocerz_ld(fp, 8);
                if (nf <= fp) break;
                fp = nf;
            }
            fprintf(stderr, "\n");
            vm_fatal_where(cpu);
            fprintf(stderr, "ocerz: %llu instructions executed\n",
                    (unsigned long long)vm->insn_count);
            if (cpu->mode32)
                exit(125);
            t_guest_loops = outer_loops;
            g_sig_recover = prev_recover;
            g_cur_cpu = prev_cpu;
            ocerz_cpu_unregister(cpu);
            return 125;
        }
    }
    if (cpu->sig_stop_n)
        ocerz_jit_signal_unstop(vm, cpu);
    t_guest_loops = outer_loops;
    g_sig_recover = prev_recover;
    g_cur_cpu = prev_cpu;
    ocerz_cpu_unregister(cpu);
    return vm->exit_code;
}

static void *ocerz_test_async_stop(void *p)
{
    OcerzVM *vm = (OcerzVM *)p;
    const char *icn = getenv("OCERZ_TEST_ASYNC_STOP_ICOUNT");
    uint64_t thresh = icn ? strtoull(icn, NULL, 0) : 500000;
    while (!__atomic_load_n(&vm->exited, __ATOMIC_RELAXED) &&
           __atomic_load_n(&vm->insn_count, __ATOMIC_RELAXED) < thresh)
        sched_yield();
    ocerz_vm_request_exit(vm, 0);
    return NULL;
}

static void *ocerz_test_async_stop_ms(void *p)
{
    OcerzVM *vm = (OcerzVM *)p;
    const char *msn = getenv("OCERZ_TEST_ASYNC_STOP_MS");
    long ms = msn ? strtol(msn, NULL, 0) : 200;
    if (ms < 0)
        ms = 0;
    struct timespec req;
    req.tv_sec = ms / 1000;
    req.tv_nsec = (ms % 1000) * 1000000L;
    struct timespec rem;
    while (nanosleep(&req, &rem) != 0 && errno == EINTR)
        req = rem;
    ocerz_vm_request_exit(vm, 0);
    return NULL;
}

int ocerz_vm_run(OcerzVM *vm)
{
    ocerz_vm_install_handlers(vm);

    if (getenv("OCERZ_TEST_ASYNC_STOP_ICOUNT")) {
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pthread_create(&th, &at, ocerz_test_async_stop, vm);
        pthread_attr_destroy(&at);
    } else if (getenv("OCERZ_TEST_ASYNC_STOP_MS")) {
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pthread_create(&th, &at, ocerz_test_async_stop_ms, vm);
        pthread_attr_destroy(&at);
    }
    int rc = ocerz_vm_run_cpu(vm, &vm->cpu);
    OCERZ_LOG("guest exited with code %d after %llu instructions\n",
              vm->exit_code, (unsigned long long)vm->insn_count);
    if (vm->jit)
        OCERZ_LOG("jit translated %llu blocks\n",
                  (unsigned long long)ocerz_jit_blocks(vm->jit));
    return rc;
}
