/*
 * The guest-to-host syscall boundary: emulated x86_64 syscalls onto the arm64
 * kernel.
 *
 * ---- the return ABI is Rosetta's, not the kernel's ----
 * XNU returns every unix syscall through rax AND rdx (the second result slot,
 * zero unless the call fills it), on success and on error alike, and Rosetta
 * reproduces that - so a caller whose wrapper forgot to declare rdx clobbered
 * sees rdx = 0 there, and leaving rdx alone was silently kinder.  Rosetta also
 * returns from a trap with a fixed arithmetic-flag pattern whatever the caller
 * had (probed 2026-09-03): unix success PF|AF, unix error CF|ZF|PF, mach traps
 * AF.  Only CF is architecturally meaningful - the libSystem stubs branch on it
 * - but the rest is matched so a program that reads them sees what it sees on
 * Rosetta.  Machdep (class 3) calls are the exception: they return through rax
 * alone, leaving rdx and the flags untouched, because Wine's syscall dispatcher
 * keeps its frame pointer in rdx across thread_set_tsd_base and applying the
 * unix rule there cost every Wine process a NULL dereference at its first
 * return to PE code (2026-09-04).
 *
 * ---- 4 KB guest pages on a 16 KB host ----
 * A MAP_PRIVATE file mapping used to be read into anonymous memory in full,
 * because the host cannot map a file at every 4 KB guest offset.  When the file
 * offset and the guest address agree modulo 16 KB - which they do for nearly
 * everything Wine maps: PE images at 64 KB-aligned bases, fonts, resources -
 * the aligned interior becomes a real private mapping of the file and its pages
 * sit in the shared page cache instead of being copied per process.  A GUI Wine
 * process carried 280 MB of such copies, and one winemine run read 5 GB of
 * Songti.ttc while enumerating fonts.  Partial head and tail pages, and
 * anything past EOF, are still read in.
 *
 * A read-only shared mapping that is not 16 KB-aligned used to become a private
 * snapshot up front.  Steam's UI stream is exactly that - steam.exe opens the
 * SteamChrome ring buffer read-only and the browser writes it - so a snapshot
 * never showed the writes, Steam re-created the stream forever, and no window
 * came up (2026-09-06).  The real shared overlay is tried first and the private
 * copy is only the fallback.  Writable shared mappings are communication
 * channels, so guest memory backing them is kept TSO-ordered.
 *
 * mach_vm_map(FIXED|OVERWRITE) is 4 KB-granular for the guest and 16 KB-granular
 * for the kernel, which replaces whole host pages and takes the guest bytes on
 * either side with it - memory the request never named.  mmap() goes through
 * mem.c, which owns the slot machinery, but this path hands the message straight
 * to the kernel and so copies the fragments out and back itself.  Safari asked
 * for 0x4000 at a ...e000 address inside the shared cache and lost the 8 KB
 * below it, which held a constant Engram checks with a Swift precondition: it
 * trapped one framework away from the cause.  A mach_vm_map(ANYWHERE) under the
 * low-base shadow is likewise placed by hand at a guest-visible identity
 * address, because relocating the kernel's answer afterwards leaves dangling
 * host pointers wherever the kernel recorded the original (IOSurface's
 * bulk-attachment page, read back by CoreAnimation).  A mach reply must never
 * land in the shared cache either: moving it would deallocate a range every
 * image is linked against, and Safari died one mach_msg later when the next
 * _platform_* access faulted.
 *
 * A mach_vm_map that is FIXED without OVERWRITE is how Wine asks whether a range
 * is free before it maps there, and under the low-base shadow the kernel is
 * asked about the host's numbers, which say nothing about the guest's: a range
 * the guest already uses looked free, the reply was moved into place over it,
 * and Wine then mapped over its own loader at 0x200000000.  So a FIXED request
 * that comes back for guest pages already in use is answered KERN_NO_SPACE, as
 * the kernel would have answered it, and the host pages it got are given back
 * (OCERZ_NO_VMMAP_TAKEN=1 turns this off).  Requests aimed at another task -
 * mach_vm_read, read_overwrite, write, protect and msync, which is how the
 * wineserver reads and writes its clients - name that task's guest addresses,
 * so a low address is moved by the shadow base the whole Wine tree inherits in
 * OCERZ_LOWBASE before the kernel sees it; untranslated, Chromium's sandbox read
 * a child's TEB from the wrong memory and every launch of its GPU process failed
 * with sandbox error 43 (OCERZ_NO_PEER_VM=1 turns this off).
 *
 * A raw host pointer that a service or the kernel hands the guest is made
 * readable by aliasing the host region behind it into the shadow window at the
 * same number.  The alias stops at the first page that holds guest data, and a
 * pointer whose own page holds guest data is not aliased at all: a whole host
 * region used to be mapped over the guest, and a pointer into the host's arm64
 * shared cache brought two gigabytes of it down on top of Wine's loader, whose
 * header SkyLight then walked as four billion load commands until Chromium's GPU
 * watchdog killed the process (OCERZ_NO_ALIAS_CLIP=1 restores the old reach).
 *
 * The host does not keep its memory where it was: Metal frees a buffer and maps
 * the next one at the same address, so an alias kept showing the freed buffer
 * to the guest, and Metal's own completion state with it - a compute job read
 * the previous job's results or never finished.  Each alias is recorded with
 * the VM object it shows.  When a pointer comes back into a recorded alias that
 * still shows that object, while the host has a different one there, the region
 * is aliased again over it; an alias the guest has since mapped its own memory
 * over shows another object and is left alone.  Memory nobody has touched yet
 * has no object at all, so an alias of such memory is not recorded: fresh guest
 * memory mapped over it would look the same.  The page clipping above treats
 * such intact aliases as free, so a buffer that grew into an older neighbour's
 * alias is shown whole (OCERZ_NO_ALIAS_REFRESH=1 turns the refresh off).
 *
 * The pointers an IOKit reply hands back are not all page-aligned.  Creating
 * an IOSurface answers with the surface's pixels and with two records inside
 * memory the kernel shares with the process.  The reply scan took page-aligned
 * values only, so those records were reached through whatever the shadow held
 * at their number: a fault aliased them when nothing was there, and anything
 * else there answered in their place.  R.E.P.O.'s CAMetalLayer then fetched
 * a new drawable's properties into a buffer of garbage size (four gigabytes,
 * with the right size in its low bits), the kernel refused, and the game
 * aborted on a nil drawable in two launches of three; with the records
 * aliased from the reply, none of five did.  An 8-byte-aligned value inside
 * IOKit or shared host memory is now a candidate too, and it is skipped when
 * the guest has its own memory at that number (OCERZ_NO_IOKIT_INNER_PTR=1
 * restores page-aligned values only).
 *
 * ---- sysctl ----
 * An x86_64 process must see 4 KB pages, as it does under Rosetta, and the
 * override has to mirror the real node's width rather than assume 4: reached by
 * name "hw.pagesize" is a 64-bit node while the legacy {CTL_HW, HW_PAGESIZE}
 * mib is the 32-bit one, and writing 4 bytes into the 8 the caller offered left
 * the top half of its variable dirty - sysconf(_SC_PHYS_PAGES) divides
 * hw.memsize by exactly that variable, so it returned 0 whenever the stack
 * happened to be non-zero and sort(1) died on "sysconf pages".  The arm64
 * kernel has no machdep.cpu nodes at all, so passed through they all failed
 * with ENOENT and code that asks hw.optional.sse4_1 before taking a fast path
 * took none; the x86 CPU description is synthesized to agree with ocerz's own
 * CPUID (SSE through SSE4.2, CX16, POPCNT; no AES, PCLMULQDQ or AVX) and pinned
 * by the dynamic test x86_sysctl.
 *
 * ---- threads ----
 * The host workqueue bridge is on unless OCERZ_NO_HOSTWQ says otherwise.  It
 * used to be opt-in, which meant every Cocoa application deadlocked out of the
 * box: AppKit and libdispatch hand work to workqueue threads and then wait for
 * it, so with nothing servicing those queues the first dispatch_sync parked the
 * main thread in __ulock_wait forever, and Calculator, TextEdit and Safari all
 * registered as foreground apps without ever reaching the WindowServer.  Native
 * mode turns the bridge off outright: registering it claims the process's single
 * _pthread_workqueue_init_with_workloop slot, and there the host's own
 * libdispatch is what needs that slot.  The mode itself travels to children as
 * OCERZ_MODE in the environment the spawn and exec paths build, so a bundled
 * helper comes up in the same universe as its parent.
 *
 * A new thread's cpu is a copy of its creator's taken inside the creator's
 * syscall, so nothing about the creator's own wait or suspension may come along
 * - a creator suspended by the GC at that moment would hand the child
 * suspend_count 1 and the child would park at its first safe point with nobody
 * left to resume it.  The signal mask, by contrast, is inherited as POSIX
 * requires.  bsdthread_create blocks until the kernel port is in the pthread
 * struct, matching the kernel: without that a pthread_join right after
 * pthread_create can read an empty port slot, conclude the thread exited, and
 * free the stack of a live thread.
 *
 * thread_info(THREAD_IDENTIFIER_INFO) answers with the thread's TSD base, which
 * the kernel reports as the host's.  It is replaced by the guest TSD of the cpu
 * whose host thread owns that base - the pthread one even while Wine has gs on
 * the TEB - rather than recognised by its address: Wine saves this value and
 * switches gs back to it on every syscall, and a host thread whose stack landed
 * above 12 GB used to pass its own TSD through untouched, so that Wine thread
 * lost its TEB and died at its first server call.
 *
 * ---- signals ----
 * The two sigaction directions do NOT share a layout: the kernel takes a
 * `struct __sigaction` (24 bytes, sa_tramp at 8) and hands back a `struct
 * sigaction` (16 bytes, no trampoline).  Writing the inbound layout to oldact
 * overran the caller's buffer by 8 bytes; in sort(1) those bytes were a saved
 * rbx, so its `outfile` pointer came back NULL from the epilogue.
 *
 * Asynchronous signals obey the guest mask; synchronous faults never come
 * through here and are never gated.  Enforcing that is what keeps Wine's server
 * protocol in one piece: Wine blocks server_block_set around a wineserver
 * request/reply pair so a suspend kick lands only between calls, and delivering
 * one mid-pair nests a second round trip inside the first on the same strictly
 * ordered fd pair, desynchronising the stream until every client parks in
 * read() forever.  Pending signals are also offered on the ENTRY edge of a
 * syscall, with rip rewound so the call re-executes afterwards: the host
 * handler only sets a bit and the return-edge drain would otherwise leave a
 * signal unnoticed until some later syscall returned - and if the next one
 * blocks, it parks with the wakeup still undelivered.  A signal that arrives on
 * a thread running a guest cpu stays pending on that cpu, because Wine aims its
 * SIGUSR1 and SIGQUIT at one thread through __pthread_kill and the handler
 * expects to run there; only a signal that reaches a thread with no guest cpu
 * goes to that thread's pool, from which every take - the entry and return
 * edges of a syscall, the bridge, sigsuspend - removes just the signals the
 * guest mask lets through (OCERZ_NO_THREAD_SIGNALS=1 pools them all again).  sigsuspend and __sigwait
 * are emulated against that pending mask (they waited for a signal the host
 * kernel could never deliver, so libc returned ENOSYS) and are pinned by the
 * dynamic test signal_wait.
 *
 * A self-directed pthread_kill - the guest's abort()/raise(), and every
 * Chromium CHECK - is delivered to the GUEST rather than forwarded to the host.
 * Forwarding raises a real signal on the ocerz process, so a guest abort became
 * a host SIGABRT, ReportCrash spawned and pegged a core, and under Steam's
 * GPU-process crash loop that starved the emulation past Steam's own watchdogs.
 * Wine has a handler for these anyway, which is both the faithful emulation and
 * free of ReportCrash.
 *
 * sigreturn leaves the gs base alone.  The real kernel saves and restores it
 * only for a task with an LDT, so a base set inside a handler survives the
 * return - measured with a probe when b5279e8 first made this rule - and Wine's
 * leave_handler depends on exactly that, installing the TEB before it goes
 * back to PE code.  ocerz stashes the interrupted bases past the 56-byte
 * ucontext of the frames it builds itself, behind a cookie; only fs is taken
 * back from there.  Putting gs back as well undid leave_handler, and PE code
 * ran on the pthread base until something read %gs:0x30.
 *
 * ---- signals in native mode ----
 * Native mode has no x86 libc in front of these calls, so sigaction, signal,
 * sigprocmask, sigaltstack, raise and pthread_kill arrive as bridged calls with
 * plain arguments and hand back 0 or a positive errno.  Each is built from the
 * syscall's own body with the register plumbing peeled off - the table install
 * and its host mirror, the oldact writer, the mask and altstack updates, the
 * decision a self-directed kill makes between pending, delivered, fatal and
 * forwarded - so a program that mixes a raw syscall with a bridged call sees one
 * handler table and one mask, and a fix to either path is a fix to both.  The
 * argument checks are the native side's alone, so the syscall path goes on
 * accepting exactly what it always has: a signal outside 1..31 is EINVAL, and so
 * is any sigaction on SIGKILL or SIGSTOP, a pure query included, which is what
 * the host kernel answers under Rosetta and natively alike.  One check is
 * shared: an alternate stack smaller than MINSIGSTKSZ is refused with ENOMEM on
 * both paths, as the kernel refuses it, after the old stack has been written
 * back; the syscall path used to install it.
 * signal() installs with an empty mask and SA_RESTART, as Apple's x86 libc does
 * for any signal siginterrupt() has not been told about.
 *
 * What native mode lacks is the trampoline.  libc's sigaction hands the kernel
 * _sigtramp as sa_tramp, and ocerz_signal_deliver enters it with the handler in
 * rdi, the signal in edx, the siginfo in rcx, the ucontext in r8 and the
 * sigreturn token in r9, on a stack 8 bytes below a 16-byte boundary as though a
 * call had just pushed a return address.  The stand-in is Apple's routine
 * reassembled without its __in_sigtramp counter: the same frame push, the
 * arguments moved into (sig, siginfo, ucontext), which a one-argument handler
 * receives as harmlessly as an SA_SIGINFO one does, the ucontext and token held
 * in callee-saved rbx and r12 across the handler, then sigreturn(ucontext,
 * UC_FLAVOR, token) made as a syscall in place rather than through a stub.  It
 * realigns the stack before the call whatever it was entered with, and a ud2
 * follows the syscall, so a sigreturn that fails can only stop the thread and
 * never runs into whatever lies beyond.  It is written once into a guest page
 * of its own that is then made read-execute; the host never runs guest bytes,
 * only their translations, so the host page is simply read-only.
 *
 * A bridged raise does not deliver.  The handler's frame has to sit on the state
 * that follows the call, and that state only exists once the crossing has
 * returned, so a signal that has a handler is left pending and the bridge hands
 * it to ocerz_guest_deliver_pending afterwards; one without a handler takes the
 * syscall path's default action on the spot.  The syscall path meets the same
 * rule from the other side: its self-directed kill does build the frame at once,
 * so it writes the syscall's result first, since the frame records the state
 * the handler returns to, and a frame built before the result was written used
 * to hand the program back a raise that had run its handler and then reported
 * failure.  pthread_kill aimed at another
 * thread is forwarded to the host just as the syscall forwards it: the real
 * signal lands on the target, whose mirrored handler records it exactly as it
 * records one sent from outside the process, and that thread delivers it at its
 * own next syscall or crossing.  Only a thread running a guest cpu can be named,
 * and any other is ESRCH.
 *
 * ---- pointers the kernel will write through ----
 * Before a syscall whose buffer the kernel writes (a read, a mach receive), any
 * page of that buffer carrying translations is unarmed: a copyout onto a
 * read-only page fails instead of faulting, and for a mach receive the reply is
 * destroyed with it - wineboot hung forever on exactly that (2026-09-07).  An
 * EFAULT with armed pages about is retried once after unarming them.  Syscalls
 * whose argument structs hide pointers the ptr_mask cannot reach (connectx,
 * sendfile, recvmsg_x) are correct only when a guest address is already a host
 * address, so outside identity mode they return ENOSYS rather than let the
 * kernel read or write the wrong memory.
 *
 * __mac_syscall is one of those, and too common to refuse: every sandbox_check
 * and quarantine query goes through it, with an argument struct whose layout
 * belongs to the policy.  What goes wrong in practice is the caller's own
 * stack - out-structures and locals the struct points at - and under Wine
 * that stack is a Unix-side kernel stack in the low-shadow window, where a
 * guest address is not the host's.  So each word of the first twelve that
 * points within 64 KB below to 1 MB above the caller's rsp is rewritten to its
 * host address for the call and put back before the guest runs again; a word
 * pointing anywhere else is left alone, because an integer that happens to
 * look like a low address must not be rewritten.  The sandbox check failed with
 * EFAULT, the Metal OpenGL renderer took that as no access to the GPU, and
 * every CGLChoosePixelFormat from a Wine thread returned 10002 - wined3d found
 * no GL adapter and Counter-Strike 2 stopped at an error box.  The dynamic test
 * mac_syscall_low_stack pins it; OCERZ_NO_MACSYS_XLATE=1 turns it off and
 * OCERZ_MACSYSLOG=1 prints the policy, call and first words of each argument.
 *
 * Metal's newBufferWithBytesNoCopy hands the GPU driver memory the caller owns:
 * the x86 framework sends the address to the GPU device user client in the
 * struct input of io_connect_method, selector 9, a 104-byte struct carrying the
 * address twice (at 0x38 and 0x40) and the length at 0x48.  The kernel wires
 * the host pages at that address, and under Wine the address is a low-shadow
 * guest address, so the GPU read and wrote whatever host memory lay at the
 * guest's number.  DXMT backs D3D11 buffers this way, so R.E.P.O.'s first frame
 * died on a GPU address fault.  When those two fields hold the same low guest
 * address and the range is mapped guest memory, both are rewritten to the host
 * address for the call and put back after it, like the descriptors above.
 * Neither the address nor the length has to be page-aligned: Metal wraps any
 * range, and DXMT's ring allocator hands it memory from the Windows heap.  The
 * call is recognised by that shape alone: IOKit will not name the class behind
 * a connection port.  The host address is right even for memory the guest only
 * sees through an alias of a host region, since an alias shares the pages it
 * shows.  OCERZ_NO_GPU_NOCOPY_XLATE=1 turns it off; OCERZ_MSGNEEDLE=<value>
 * reports every outgoing message that carries a given 64-bit value, which is
 * how this one was found.
 *
 * host_create_mach_voucher_trap (Mach trap 70) takes the recipes and the place
 * for the new voucher by address, and went to the kernel untranslated, as the
 * semaphore and switch traps it shares a case with need nothing translated.
 * From a Wine thread both live on a low-shadow stack, so the kernel answered
 * KERN_MEMORY_ERROR and libdispatch, which creates vouchers for the work it
 * queues, crashed on purpose: a dispatch_async from IOSurface code on such a
 * thread was enough.  Its sibling, trap 72, already translated its pointers.
 * OCERZ_IOKITERR=1 prints every io_connect_method call that comes back with
 * kIOReturnVMError or kIOReturnBadArgument - selector, struct input and the
 * out-of-line buffers - which is what names the field a translation missed.
 * OCERZ_IOKITSEL=<selector> prints every call with that selector the same way,
 * successful or not, with the scalar inputs, the first words of the reply and
 * the guest rip; OCERZ_IOKITSEL=all prints every call.  With either knob a
 * call whose message itself fails is printed with the mach_msg error.
 *
 * ---- what a vm_region query answers with ----
 * A guest asking mach_vm_region about its own memory is asking about the guest
 * address space, not about the host arena that happens to hold it, so the reply
 * is rewritten from ocerz's own map of the guest.  Only the low-shadow map used
 * to get this; every other map handed back the host's view, where a whole arena
 * is one read-write-execute region and an image's __DATA_CONST is therefore
 * read-write.  Electron asks about a region it expects to be read-only and
 * executes an int3 when the answer is anything else, which is what killed
 * Discord's renderers.  A guest address ocerz has no mapping for still falls
 * through to the host reply, because that is the only answer left to give.
 *
 * ---- System V shared memory ----
 * shmat cannot be told where to land: the kernel refuses a fixed address even
 * over ground the arena already reserves.  So the segment is attached wherever
 * the host wants it and mach_vm_remap carries that mapping into guest space,
 * which shares the pages rather than copying them - a write from another
 * process still shows through.  The host attachment is kept, not detached, so
 * shm_nattch counts this process once, and shmdt reverses both halves.  A
 * segment two processes share also makes their ordering visible, so attaching
 * puts the jit in ordered mode for the rest of the run.
 *
 * ---- a child with nothing to translate ----
 * A spawned or exec'd binary that carries an arm64 slice and no x86_64 slice
 * runs natively in every mode, the way Rosetta runs it.  There is nothing in
 * it for ocerz to translate, and running it under ocerz anyway ended with the
 * child dying on "cannot read": Steam spawns /usr/bin/open, which on macOS 27
 * ships as arm64 only, three times a launch.  The native-mode rules for system
 * binaries that do have Intel code are unchanged.
 *
 * The developer tools run natively in every mode too: xcrun, xcode-select and
 * the shims in /usr/bin, git, clang, make, swift and the rest, which all link
 * /usr/lib/libxcselect.dylib and run the real tool from the developer
 * directory.  The Command Line Tools on Apple silicon ship libxcrun.dylib for
 * arm64 alone, so the x86_64 slice of xcrun cannot load it under ocerz or
 * Rosetta and stopped with "unable to load libxcrun", which is what an app
 * that runs xcrun saw in cache mode.  A system binary, one under /usr, /bin,
 * /sbin, /System or /Library/Apple with an arm64 slice, that names
 * libxcselect is run as itself.
 *
 * ---- failure policy ----
 * An unimplemented call reports once and returns ENOSYS rather than aborting:
 * aborting kills the guest thread where it stands, and under Wine that is often
 * inside LdrLoadDll holding the loader lock, which deadlocks every other
 * thread.  OCERZ_STRICT_SYSCALL restores the abort for bring-up.  A contended
 * os_unfair_lock whose owner died is broken the way PTHREAD_MUTEX_ROBUST does,
 * because libplatform's reaction to EOWNERDEAD is to crash the process.
 *
 * ---- diagnostics ----
 * OCERZ_SYSFAIL logs the failures a healthy guest almost never earns (ENOMEM
 * and EFAULT are what a missing pointer translation looks like from inside),
 * and the OCERZ_*LOG family - STRACE_CPU, FDOPLOG, FDLOG, MSGLOG, SOCKLOG,
 * PIPELOG, ULOCKLOG, PREADLOG, EXITLOG, MAPFAILLOG - each exist because one
 * real failure needed exactly that view.  OCERZ_MACHMSG also prints each
 * mach_msg2 result with the id it received, which is what a diff of two runs
 * needs to see where an exchange first goes differently.  IMAGE-CLOBBER is printed, always,
 * when a guest fixed-address mmap or a munmap lands on a segment of a loaded
 * image, or an mprotect takes read or execute away from an executable one; a
 * library unmapped under running code otherwise shows up only as a wild jump
 * much later.  A fatal guest thread names its process's pid and command line,
 * because under Wine a dozen processes share one stderr.
 *
 * OCERZ_SIGMASKLOG prints every change of a guest signal mask to a wide one -
 * sixteen or more signals blocked, which Wine's own masks never reach - with
 * the code and caller chain that set it and the Windows stack: sigprocmask,
 * signal delivery and sigreturn all report.  It is what showed that the eight
 * threads spinning in R.E.P.O. with every signal blocked had been through
 * libc's abort(), called from Metal's validation layer, whose SIGABRT Wine had
 * turned into an exception while the thread kept abort's mask.
 *
 * Every cpu keeps its last 24 syscalls - number, first three arguments, result,
 * and the first words a read, write or writev moved, which for a Wine client
 * are its server request and reply headers - and SIGINFO prints them under the
 * thread's Windows stack; a signal delivery goes into the same ring as a
 * negative number.  OCERZ_SYSRING=<power of two> also keeps one ring of that
 * many entries for the whole process, each tagged with the low bits of its
 * host thread id, printed at the end of the dump.  Put on the wineserver with
 * OCERZ_EXE_ENV it shows every request, reply and wakeup the server moved, and
 * that is how a Steam hang was followed from a client's unanswered wait to a
 * SIGUSR1 the server had sent and the client had lost (see vm.c).
 */
#include "ocerz/fex.h"
#include "ocerz/syscall.h"
#include "ocerz/m32.h"
#include "ocerz/cache.h"
#include "ocerz/vm.h"
#include "ocerz/mem.h"
#include "ocerz/jit.h"
#include "ocerz/sys_raw.h"
#include "ocerz/interp.h"
#include "ocerz/dyld.h"
#include "ocerz/mode.h"
#include "ocerz/bridge.h"
#include "ocerz/abi.h"
#include "ocerz/apidb.h"
#include "ocerz/vdylib.h"
#include "ocerz/tcache.h"
#include "ocerz/flags.h"

#include <stddef.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <spawn.h>
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <signal.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <mach-o/dyld.h>
#include <time.h>

#define ENV_SET(name) ({ static int set_ = -1; if (set_ < 0) set_ = getenv(name) != NULL; set_; })

#define OCERZ_BSD_MAX 600

#define OCERZ_ENOMEM_V 12
#define OCERZ_ENOTSUP_V 45
#define OCERZ_ENOSYS_V 78

#define OCERZ_NSIG 64

#define OCERZ_MACH_KERN_SUCCESS 0
#define OCERZ_MACH_KERN_FAILURE 5
#define OCERZ_MACH_KERN_NO_SPACE 3
#define OCERZ_MACH_KERN_NOT_SUPPORTED 46
#define OCERZ_MACH_KERN_INVALID_ARGUMENT 4

#define OCERZ_F_PREALLOCATE 42
#define OCERZ_F_GETPATH 50

static void peekguard(OcerzCPU *cpu, int class, int num, const char *when);

static int ocerz_hostwq_on(void)
{
    if (ocerz_mode == OCERZ_MODE_NATIVE)
        return 0;
    static int on = -1;
    if (on < 0)
        on = getenv("OCERZ_NO_HOSTWQ") ? 0 : 1;
    return on;
}

static int ocerz_fcntl_ptr_cmd(int cmd)
{
    switch (cmd) {
    case 7: case 8: case 9:
    case 66:
    case 90: case 91: case 92:
    case OCERZ_F_PREALLOCATE:
    case 44:
    case 49: case 65:
    case OCERZ_F_GETPATH:
    case 102:
    case 52:
    case 99:
        return 1;
    default:
        return 0;
    }
}

#define OCERZ_IOV_MAX 64

struct ocerz_iovec {
    uint64_t iov_base;
    uint64_t iov_len;
};

typedef int (*ocerz_bsd_fn)(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8]);

typedef struct ocerz_bsd_entry {
    const char *name;
    uint8_t nargs;
    uint8_t ptr_mask;
    uint8_t dual_ret;
    ocerz_bsd_fn intercept;
} ocerz_bsd_entry;

typedef struct {
    uint64_t handler;
    uint64_t tramp;
    uint64_t mask;
    uint32_t flags;
} GuestSigact;
static GuestSigact guest_sigact[OCERZ_NSIG];

static uint64_t g_pthread_start;
static uint64_t g_wqthread_start;

int ocerz_is_wqthread_exit(uint64_t rip)
{
    uint64_t start =
        __atomic_load_n(&g_wqthread_start, __ATOMIC_ACQUIRE);
    return start != 0 && rip == start + 0xf;
}

#define DARWIN_NSIG 32
#define DARWIN_MINSIGSTKSZ 32768u
#define DARWIN_SA_ONSTACK 0x0001u
#define DARWIN_SA_RESTART 0x0002u
#define DARWIN_SA_RESETHAND 0x0004u
#define DARWIN_SA_NODEFER 0x0010u
#define DARWIN_SA_SIGINFO 0x0040u

static const char *errno_name(int e)
{
    switch (e) {
    case 1: return "EPERM";
    case 2: return "ENOENT";
    case 3: return "ESRCH";
    case 4: return "EINTR";
    case 5: return "EIO";
    case 9: return "EBADF";
    case 11: return "EDEADLK";
    case 12: return "ENOMEM";
    case 13: return "EACCES";
    case 14: return "EFAULT";
    case 17: return "EEXIST";
    case 20: return "ENOTDIR";
    case 21: return "EISDIR";
    case 22: return "EINVAL";
    case 24: return "EMFILE";
    case 35: return "EAGAIN";
    case 45: return "ENOTSUP";
    case 78: return "ENOSYS";
    default: return "E?";
    }
}

#define SYSRET_FLAGS_OK   (OCERZ_PF | OCERZ_AF)
#define SYSRET_FLAGS_ERR  (OCERZ_CF | OCERZ_ZF | OCERZ_PF)
#define SYSRET_FLAGS_MACH (OCERZ_AF)
#define SYSRET_ARITH_FLAGS (OCERZ_CF | OCERZ_PF | OCERZ_AF | OCERZ_ZF | OCERZ_SF | OCERZ_OF)
static void sysret_flags(OcerzCPU *cpu, uint64_t pattern)
{
    cpu->rflags = (cpu->rflags & ~(uint64_t)SYSRET_ARITH_FLAGS) | pattern;
}

static void ret_ok(OcerzCPU *cpu, uint64_t v)
{
    sysret_flags(cpu, SYSRET_FLAGS_OK);
    cpu->gpr[OCERZ_RAX] = v;
    cpu->gpr[OCERZ_RDX] = 0;
}

static void ret_ok2(OcerzCPU *cpu, uint64_t v, uint64_t v2)
{
    sysret_flags(cpu, SYSRET_FLAGS_OK);
    cpu->gpr[OCERZ_RAX] = v;
    cpu->gpr[OCERZ_RDX] = v2;
}

static void ret_err(OcerzCPU *cpu, uint64_t errno_v)
{
    sysret_flags(cpu, SYSRET_FLAGS_ERR);
    cpu->gpr[OCERZ_RAX] = errno_v;
    cpu->gpr[OCERZ_RDX] = 0;
}

static void mach_ret(OcerzCPU *cpu, uint64_t kr)
{
    sysret_flags(cpu, SYSRET_FLAGS_MACH);
    cpu->gpr[OCERZ_RAX] = kr;
}

static void machdep_ret(OcerzCPU *cpu, uint64_t v)
{
    sysret_flags(cpu, SYSRET_FLAGS_MACH);
    cpu->gpr[OCERZ_RAX] = v;
}
static void machdep_err(OcerzCPU *cpu, uint64_t errno_v)
{
    sysret_flags(cpu, SYSRET_FLAGS_ERR);
    cpu->gpr[OCERZ_RAX] = errno_v;
}

static int sys_exit(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    if (getenv("OCERZ_EXITLOG")) {
        extern char ocerz_cmdline_summary[];
        fprintf(stderr, "ocerz: EXITLOG[%d \"%s\"] code=%d rip=%#llx ret-chain:",
                (int)getpid(), ocerz_cmdline_summary, (int)a[0], (unsigned long long)cpu->rip);
        uint64_t fp = cpu->gpr[OCERZ_RBP];
        for (int d = 0; d < 8 && fp >= ocerz_arena_lo && fp < ocerz_arena_hi; d++) {
            fprintf(stderr, " %#llx", (unsigned long long)ocerz_ld(fp + 8, 8));
            fp = ocerz_ld(fp, 8);
        }
        fprintf(stderr, "\n");
        {
            extern unsigned ocerz_vm_riphist(uint64_t *out, unsigned max);
            uint64_t h[32];
            unsigned n = ocerz_vm_riphist(h, 32);
            fprintf(stderr, "ocerz: EXIT-BLOCKHIST[%d]", (int)getpid());
            for (unsigned k = 0; k < n; k++)
                fprintf(stderr, " %#llx", (unsigned long long)h[k]);
            fprintf(stderr, "\n");
        }
        {
            const char *eh = getenv("OCERZ_EXITHIST");
            if (eh && ((uint32_t)a[0] != 0 || !strcmp(eh, "all"))) {
            uint64_t rh[32]; unsigned rn = ocerz_vm_riphist(rh, 32);
            fprintf(stderr, "ocerz: EXITHIST[%d] riphist:", (int)getpid());
            for (unsigned i = 0; i < rn; i++) fprintf(stderr, " %#llx", (unsigned long long)rh[i]);
            fprintf(stderr, "\nocerz: EXITHIST[%d] stackscan:", (int)getpid());
            uint64_t sp = cpu->gpr[OCERZ_RSP];
            int printed = 0;
            for (uint64_t o = 0; o < 0x3000 && printed < 48; o += 8) {
                if (!ocerz_addr_readable(sp + o)) break;
                uint64_t v = ocerz_ld(sp + o, 8);
                int codey = (v >= 0x7ff800000000ull && v < 0x7ffb00000000ull) ||
                            (v >= 0x700000000000ull && v < 0x710000000000ull) ||
                            (v >= 0x6fff00000000ull && v < 0x700000000000ull) ||
                            (v >= 0x140000000ull && v < 0x180000000ull) ||
                            (v >= 0x7ff000000000ull && v < 0x7ff100000000ull);
                if (codey) { fprintf(stderr, " +%llx:%#llx", (unsigned long long)o, (unsigned long long)v); printed++; }
            }
            fprintf(stderr, "\n");
            }
        }
    }
    ocerz_vm_request_exit(vm, (int)(uint32_t)a[0] & 0xff);
    if (!pthread_main_np()) {
        extern void ocerz_guestprof_final(void);
        extern void ocerz_tier_final(void);
        ocerz_tier_final();
        extern void ocerz_jit_tcache_final(void);
        ocerz_guestprof_final();
        ocerz_jit_tcache_final();
        fflush(stderr);
        _exit((int)(uint32_t)a[0] & 0xff);
    }
    return OCERZ_STEP_EXIT;
}

static int sys_unsupported(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    (void)cpu;
    (void)a;
    return OCERZ_STEP_FATAL;
}

static int sys_abort_payload(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    OCERZ_LOG("guest abort_with_payload: reason_namespace=%llu reason_code=%llu\n",
              (unsigned long long)a[0], (unsigned long long)a[1]);
    (void)cpu;
    ocerz_vm_request_exit(vm, 134);
    if (!pthread_main_np()) {
        fflush(stderr);
        _exit(134);
    }
    return OCERZ_STEP_EXIT;
}

static void memtrace(const char *op, uint64_t a, uint64_t l, int prot, int flags)
{
    static int on = -1;
    if (on < 0)
        on = getenv("OCERZ_MEMTRACE") != NULL ? 1 : 0;
    static int all = -1;
    if (all < 0)
        all = getenv("OCERZ_MEMTRACE_ALL") != NULL ? 1 : 0;
    if (on && (all || (a >= 0x7ff00000ull && a < 0x80000000ull)))
        fprintf(stderr, "ocerz: MEM %s addr=%#llx len=%#llx prot=%#x flags=%#x comm=%d\n",
                op, (unsigned long long)a, (unsigned long long)l, prot, flags,
                ocerz_addr_committed(a));
}

static void image_clobber_check(const char *op, OcerzCPU *cpu, uint64_t addr, uint64_t len, int exec_only)
{
    if (!len || addr + len < addr)
        return;
    uint64_t base = 0;
    const char *img = ocerz_dyld_image_overlapping(addr, addr + len, exec_only, &base);
    if (img)
        fprintf(stderr, "ocerz: IMAGE-CLOBBER[%d] guest %s addr=%#llx len=%#llx lands on %s (base %#llx) rip=%#llx\n",
                (int)getpid(), op, (unsigned long long)addr, (unsigned long long)len, img,
                (unsigned long long)base, (unsigned long long)cpu->rip);
}

static void invalidate_guest_mapping(OcerzVM *vm, uint64_t addr, uint64_t len)
{
    ocerz_jit_invalidate_range(vm, addr, len);
}

static int readonly_shared_subpage(uint64_t addr, uint64_t len, int prot,
                                   int flags)
{
    return (flags & MAP_SHARED) && !(prot & PROT_WRITE) &&
           ((addr | len) & (OCERZ_HOST_PAGE_SIZE - 1));
}

static int wine_kuser_shared_page(uint64_t addr, uint64_t len, int prot,
                                  int flags, uint64_t pos)
{
    return addr == 0x7ffe0000ull && len == OCERZ_GUEST_PAGE_SIZE &&
           pos == 0 && (flags & (MAP_FIXED | MAP_SHARED)) ==
                       (MAP_FIXED | MAP_SHARED) &&
           !(prot & PROT_WRITE);
}

static struct { uint64_t lo, hi; } g_shared_ro[64];
static int g_n_shared_ro;
static void shared_ro_record(uint64_t gaddr, uint64_t len)
{
    if (g_n_shared_ro < 64) { g_shared_ro[g_n_shared_ro].lo = gaddr; g_shared_ro[g_n_shared_ro].hi = gaddr + len; g_n_shared_ro++; }
    else g_shared_ro[0].lo = 0, g_shared_ro[0].hi = ~0ull;
}
static int shared_ro_overlaps(uint64_t gaddr, uint64_t len)
{
    for (int i = 0; i < g_n_shared_ro; i++)
        if (gaddr < g_shared_ro[i].hi && gaddr + len > g_shared_ro[i].lo) return 1;
    return 0;
}

static void pe_scan_print(OcerzCPU *cpu, const char *tag, const char *detail);
static void pagetrap_init(void);
static uint64_t g_pagetrap_lo = ~0ull, g_pagetrap_hi;
static void mmap_fail_log(OcerzCPU *cpu, uint64_t addr, uint64_t len, int prot, int flags, int fd, uint64_t pos)
{
    static int lg = -1;
    if (lg < 0) lg = getenv("OCERZ_MAPFAILLOG") ? 1 : 0;
    if (lg)
        fprintf(stderr, "ocerz: MMAPFAIL[%d] addr=%#llx len=%#llx prot=%#x flags=%#x fd=%d off=%#llx rip=%#llx\n",
                (int)getpid(), (unsigned long long)addr, (unsigned long long)len, prot, flags, fd,
                (unsigned long long)pos, (unsigned long long)cpu->rip);
}

static int pread_range(int fd, uint64_t gaddr, uint64_t lo, uint64_t hi, uint64_t pos)
{
    while (lo < hi) {
        ssize_t n = pread(fd, ocerz_g2h(lo), (size_t)(hi - lo), (off_t)(pos + (lo - gaddr)));
        if (n < 0) {
            if (errno == EINTR) continue;
            return errno;
        }
        if (n == 0) break;
        lo += (uint64_t)n;
    }
    return 0;
}

static int private_file_backing(uint64_t gaddr, uint64_t len, int fd, uint64_t pos)
{
    static int off = -1;
    if (off < 0) off = getenv("OCERZ_NO_FILEMAP") ? 1 : 0;
    uint64_t lo = gaddr, hi = gaddr + len;
    uint64_t ilo = (lo + 0x3fffull) & ~0x3fffull, ihi = hi & ~0x3fffull;
    struct stat st;
    if (!off && ((pos - gaddr) & 0x3fffull) == 0 && ihi > ilo &&
        fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && (uint64_t)st.st_size > pos) {
        uint64_t file_hi = gaddr + ((uint64_t)st.st_size - pos);
        uint64_t mhi = (file_hi + 0x3fffull) & ~0x3fffull;
        if (mhi > ihi) mhi = ihi;
        if (mhi > ilo) {
            void *hp = ocerz_g2h(ilo);
            if (mmap(hp, (size_t)(mhi - ilo), PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_FIXED, fd, (off_t)(pos + (ilo - lo))) == hp) {
                if (ENV_SET("OCERZ_MEMTRACE"))
                    fprintf(stderr, "ocerz: FILEMAP-DIRECT gaddr=%#llx interior=[%#llx,%#llx) of len=%#llx\n",
                            (unsigned long long)gaddr, (unsigned long long)ilo,
                            (unsigned long long)mhi, (unsigned long long)len);
                int e = pread_range(fd, gaddr, lo, ilo, pos);
                if (!e) e = pread_range(fd, gaddr, mhi, hi, pos);
                return e;
            }
        }
    }
    return pread_range(fd, gaddr, lo, hi, pos);
}

static int guest_mmap_apply(OcerzVM *vm, OcerzCPU *cpu, uint64_t addr, uint64_t len, int prot,
                            int flags, int fd, uint64_t pos, uint64_t *out)
{
    int anon = (flags & MAP_ANON) != 0 || fd < 0;
    int fixed = (flags & MAP_FIXED) != 0;
    uint64_t gaddr;

    if ((flags & MAP_SHARED) && (prot & PROT_WRITE))
        ocerz_jit_require_ordered(vm);

    memtrace(anon ? "mmap-anon" : "mmap-file", addr, len, prot, flags);
    if (fixed)
        image_clobber_check(anon ? "mmap-fixed-anon" : "mmap-fixed-file", cpu, addr, len, 0);
    if (anon) {
        if (fixed) {
            invalidate_guest_mapping(vm, addr, len);
            int rc = ocerz_map_fixed(addr, len, prot);
            if (rc != OCERZ_OK &&
                ocerz_mem_register_range(addr, addr + len) == OCERZ_OK)
                rc = ocerz_map_fixed(addr, len, prot);
            if (rc != OCERZ_OK) {
                mmap_fail_log(cpu, addr, len, prot, flags, fd, pos);
                return OCERZ_ENOMEM_V;
            }
            if ((flags & MAP_SHARED) &&
                ocerz_map_shared_anon(addr, len, prot) != OCERZ_OK) {
                ocerz_unmap(addr, len);
                mmap_fail_log(cpu, addr, len, prot, flags, fd, pos);
                return OCERZ_ENOMEM_V;
            }
            if (prot == PROT_NONE && addr <= 0x10000ull &&
                len >= 0x100000000ull - addr)
                ocerz_init_gate_release();
            *out = addr;
            return 0;
        }

        gaddr = 0;
        if (addr != 0 && !ENV_SET("OCERZ_NO_MMAP_HINT") &&
            ocerz_map_hint(addr, len, prot) == OCERZ_OK)
            gaddr = addr & ~0x3fffull;
        if (gaddr == 0)
            gaddr = ocerz_map_anywhere(len, prot);
        if (gaddr == 0) {
            mmap_fail_log(cpu, addr, len, prot, flags, fd, pos);
            return OCERZ_ENOMEM_V;
        }
        invalidate_guest_mapping(vm, gaddr, len);
        if ((flags & MAP_SHARED) &&
            ocerz_map_shared_anon(gaddr, len, prot) != OCERZ_OK) {
            ocerz_unmap(gaddr, len);
            mmap_fail_log(cpu, addr, len, prot, flags, fd, pos);
            return OCERZ_ENOMEM_V;
        }
        *out = gaddr;
        return 0;
    }

    if (fixed) {
        invalidate_guest_mapping(vm, addr, len);
        int rc = ocerz_map_fixed(addr, len, PROT_READ | PROT_WRITE);
        if (rc != OCERZ_OK &&
            ocerz_mem_register_range(addr, addr + len) == OCERZ_OK)
            rc = ocerz_map_fixed(addr, len, PROT_READ | PROT_WRITE);
        if (rc != OCERZ_OK) {
            mmap_fail_log(cpu, addr, len, prot, flags, fd, pos);
            return OCERZ_ENOMEM_V;
        }
        gaddr = addr;
    } else {
        gaddr = ocerz_map_anywhere(len, PROT_READ | PROT_WRITE);
        if (gaddr == 0) {
            mmap_fail_log(cpu, addr, len, prot, flags, fd, pos);
            return OCERZ_ENOMEM_V;
        }
        invalidate_guest_mapping(vm, gaddr, len);
    }

    if (ENV_SET("OCERZ_MEMTRACE")) {
        char path[256];
        path[0] = 0;
        fcntl(fd, F_GETPATH, path);
        fprintf(stderr, "ocerz: FILEMAP gaddr=%#llx len=%#llx prot=%#x SHARED=%d fd=%d off=%#llx path=%s\n",
                (unsigned long long)gaddr, (unsigned long long)len, prot,
                (flags & MAP_SHARED) ? 1 : 0, fd, (unsigned long long)pos, path);
    }

    if (flags & MAP_SHARED) {
        int padded_kuser = wine_kuser_shared_page(gaddr, len, prot,
                                                  flags, pos);
        int src = padded_kuser
                ? ocerz_map_shared_file_padded(gaddr, len, prot, fd, pos)
                : ocerz_map_shared_file(gaddr, len, prot, fd, pos);
        (void)readonly_shared_subpage;
        if (ENV_SET("OCERZ_MEMTRACE") || ENV_SET("OCERZ_SHAREDLOG")) {
            char path[256];
            path[0] = 0;
            fcntl(fd, F_GETPATH, path);
            const char *result = src == OCERZ_OK
                               ? (padded_kuser ? "shared-padded" : "shared-ok")
                               : (prot & PROT_WRITE)
                                 ? "FAILED(writable-shared)"
                                 : "private-copy(readonly)";
            fprintf(stderr, "ocerz: SHAREDMAP[%d] gaddr=%#llx len=%#llx prot=%#x off=%#llx -> %s (src=%d) %s\n",
                    (int)getpid(), (unsigned long long)gaddr,
                    (unsigned long long)len, prot, (unsigned long long)pos,
                    result, src, path);
        }
        if (src == OCERZ_OK) {
            if (!(prot & PROT_WRITE)) shared_ro_record(gaddr, len);
            if (padded_kuser) ocerz_jit_require_ordered(vm);
            *out = gaddr;
            return 0;
        }
        if (padded_kuser) {
            ocerz_unmap(gaddr, len);
            mmap_fail_log(cpu, addr, len, prot, flags, fd, pos);
            return src == OCERZ_EUNSUP ? EINVAL : OCERZ_ENOMEM_V;
        }
        if (prot & PROT_WRITE) {
            ocerz_unmap(gaddr, len);
            mmap_fail_log(cpu, addr, len, prot, flags, fd, pos);
            return src == OCERZ_EUNSUP ? EINVAL : OCERZ_ENOMEM_V;
        }
    }
    {
        int e = private_file_backing(gaddr, len, fd, pos);
        if (e) {
            ocerz_unmap(gaddr, len);
            return e;
        }
    }
    if (ocerz_protect(gaddr, len, prot) != OCERZ_OK) {
        ocerz_unmap(gaddr, len);
        mmap_fail_log(cpu, addr, len, prot, flags, fd, pos);
        return OCERZ_ENOMEM_V;
    }
    *out = gaddr;
    return 0;
}

static int sys_mmap(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    uint64_t gaddr = 0;
    int e = guest_mmap_apply(vm, cpu, a[0], a[1], (int)a[2], (int)a[3], (int)(int32_t)a[4], a[5],
                             &gaddr);
    if (e)
        ret_err(cpu, (uint64_t)e);
    else
        ret_ok(cpu, gaddr);
    return OCERZ_STEP_OK;
}

static int sys_munmap(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    image_clobber_check("munmap", cpu, a[0], a[1], 0);
    invalidate_guest_mapping(vm, a[0], a[1]);
    ocerz_unmap(a[0], a[1]);
    ret_ok(cpu, 0);
    return OCERZ_STEP_OK;
}

static int guest_mprotect_apply(OcerzVM *vm, OcerzCPU *cpu, uint64_t addr, uint64_t len, int prot)
{
    memtrace("mprotect", addr, len, prot, 0);
    if ((prot & (PROT_READ | PROT_EXEC)) != (PROT_READ | PROT_EXEC))
        image_clobber_check(prot & PROT_READ ? "mprotect-noexec" : "mprotect-noread", cpu, addr, len, 1);
    if (ocerz_cache_region((uintptr_t)addr)) {
        int e = ocerz_cache_protect((uintptr_t)addr, len, prot);
        if (e)
            return e;
        if (prot & PROT_WRITE) invalidate_guest_mapping(vm, addr, len);
        return 0;
    }
    if ((prot & PROT_WRITE) && shared_ro_overlaps(addr, len))
        ocerz_jit_require_ordered(vm);
    invalidate_guest_mapping(vm, addr, len);
    int rc = ocerz_protect(addr, len, prot);
    if (rc != OCERZ_OK && getenv("OCERZ_MAPFAILLOG"))
        fprintf(stderr, "ocerz: PROTFAIL[%d] addr=%#llx len=%#llx prot=%#x rc=%d rip=%#llx\n", (int)getpid(),
                (unsigned long long)addr, (unsigned long long)len, (unsigned)prot, rc, (unsigned long long)cpu->rip);
    if (rc == OCERZ_OK)
        return 0;
    return rc == OCERZ_EUNSUP ? EINVAL : OCERZ_ENOMEM_V;
}

static int sys_mprotect(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    int e = guest_mprotect_apply(vm, cpu, a[0], a[1], (int)a[2]);
    if (e)
        ret_err(cpu, (uint64_t)e);
    else
        ret_ok(cpu, 0);
    return OCERZ_STEP_OK;
}

static int sys_madvise(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    (void)a;
    ret_ok(cpu, 0);
    return OCERZ_STEP_OK;
}

int ocerz_guest_mmap(struct OcerzVM *vm, OcerzCPU *cpu, uint64_t addr, uint64_t len, int prot,
                     int flags, int fd, uint64_t off, uint64_t *out)
{
    return guest_mmap_apply(vm, cpu, addr, len, prot, flags, fd, off, out);
}

int ocerz_guest_munmap(struct OcerzVM *vm, OcerzCPU *cpu, uint64_t addr, uint64_t len)
{
    invalidate_guest_mapping(vm, addr, len);
    if (!ocerz_mem_overlaps(addr, len))
        return munmap(ocerz_g2h(addr), (size_t)len) == 0 ? 0 : errno;
    ocerz_unmap(addr, len);
    return 0;
}

int ocerz_guest_mprotect(struct OcerzVM *vm, OcerzCPU *cpu, uint64_t addr, uint64_t len, int prot)
{
    if (ocerz_mem_overlaps(addr, len))
        return guest_mprotect_apply(vm, cpu, addr, len, prot);
    invalidate_guest_mapping(vm, addr, len);
    return mprotect(ocerz_g2h(addr), (size_t)len, prot) == 0 ? 0 : errno;
}

int ocerz_guest_madvise(struct OcerzVM *vm, OcerzCPU *cpu, uint64_t addr, uint64_t len, int advice)
{
    if (ocerz_mem_overlaps(addr, len))
        return 0;
    return madvise(ocerz_g2h(addr), (size_t)len, advice) == 0 ? 0 : errno;
}

static int sys_shared_region_check_np(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    (void)a;
    ret_err(cpu, OCERZ_ENOSYS_V);
    return OCERZ_STEP_OK;
}

static int sys_bsdthread_register(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;

    __atomic_store_n(&g_pthread_start, a[0], __ATOMIC_RELEASE);
    __atomic_store_n(&g_wqthread_start, a[1], __ATOMIC_RELEASE);
    if (getenv("OCERZ_THREADLOG"))
        fprintf(stderr,
                "ocerz: THREADREG pthread_start=%#llx wqthread_start=%#llx "
                "pthsize=%#llx data=%#llx targetconc=%#llx dqoff=%#llx flags=%#llx\n",
                (unsigned long long)a[0], (unsigned long long)a[1],
                (unsigned long long)a[2], (unsigned long long)a[3],
                (unsigned long long)a[4], (unsigned long long)a[5],
                (unsigned long long)a[6]);

    uint64_t feat = 0x4000005f;
    if (ocerz_hostwq_on())
        feat |= 0x80ull;
    if (getenv("OCERZ_NO_KEVWQ"))
        feat &= ~0xc0ull;
    ret_ok(cpu, feat);
    return OCERZ_STEP_OK;
}

static int sys_workq_stub(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    (void)a;
    ret_ok(cpu, 0);
    return OCERZ_STEP_OK;
}

/*
 * bsdthread_ctl.  Its commands set a thread's QoS and voucher, which the guest's threads leave to ocerz, so they
 * succeed without doing anything, as they always did here.  One is a question: QOS_MAX_PARALLELISM (0x800) asks
 * how many threads of a QoS class, or of the time-constraint band, can run at once, which is the processor count
 * a program sizes its thread pools by.  It answered 0 with the rest; pthread_qos_max_parallelism and
 * pthread_time_constraint_max_parallelism then said 0 where Rosetta says the count.  Its arguments are numbers,
 * so the host's kernel answers it.
 */
extern int __bsdthread_ctl(uintptr_t cmd, uintptr_t arg1, uintptr_t arg2, uintptr_t arg3);
static int sys_bsdthread_ctl(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    if (a[0] != 0x800)
        return sys_workq_stub(vm, cpu, a);
    int r = __bsdthread_ctl((uintptr_t)a[0], (uintptr_t)a[1], (uintptr_t)a[2], (uintptr_t)a[3]);
    if (r < 0)
        ret_err(cpu, (uint64_t)errno);
    else
        ret_ok(cpu, (uint64_t)r);
    return OCERZ_STEP_OK;
}

struct ocerz_sysctl_ovr {
    const char *name;
    int is_str;
    const char *sval;
    uint32_t ival;
    int mib[8];
    size_t miblen;
    int resolved;
    uint8_t width;
};

static struct ocerz_sysctl_ovr g_sysctl_ovr[] = {
    { "hw.machine",             1, "x86_64", 0,           {0}, 0, 0, 0 },
    { "hw.cputype",             0, NULL,     7,           {0}, 0, 0, 0 },
    { "hw.cpusubtype",          0, NULL,     4,           {0}, 0, 0, 0 },
    { "hw.cpufamily",           0, NULL,     0x573B5EECu, {0}, 0, 0, 0 },
    { "sysctl.proc_translated", 0, NULL,     1,           {0}, 0, 0, 0 },
    { "hw.pagesize",            0, NULL,     4096,        {0}, 0, 0, 0 },
    { "hw.pagesize32",          0, NULL,     4096,        {0}, 0, 0, 0 },
    { "vm.pagesize",            0, NULL,     4096,        {0}, 0, 0, 0 },
    /* an Intel Mac's cache line is 64 bytes, the M-series' 128 (tools/native-diff.py, sysfacts) */
    { "hw.cachelinesize",       0, NULL,     64,          {0}, 0, 0, 0 },
};

static void ocerz_sysctl_ovr_resolve(void)
{
    static int done;
    if (done)
        return;
    done = 1;
    for (unsigned i = 0; i < sizeof g_sysctl_ovr / sizeof g_sysctl_ovr[0]; i++) {
        g_sysctl_ovr[i].miblen = 8;
        if (sysctlnametomib(g_sysctl_ovr[i].name, g_sysctl_ovr[i].mib,
                            &g_sysctl_ovr[i].miblen) != 0)
            continue;
        g_sysctl_ovr[i].resolved = 1;
        if (g_sysctl_ovr[i].is_str)
            continue;
        uint64_t probe = 0;
        size_t plen = sizeof probe;
        if (sysctl(g_sysctl_ovr[i].mib, (unsigned)g_sysctl_ovr[i].miblen,
                   &probe, &plen, NULL, 0) == 0 && (plen == 4 || plen == 8))
            g_sysctl_ovr[i].width = (uint8_t)plen;
    }
}

static int ocerz_sysctl_ovr_emit(OcerzCPU *cpu, const struct ocerz_sysctl_ovr *o,
                                 uint64_t oldp, uint64_t oldlenp)
{
    uint64_t need = o->is_str ? (uint64_t)strlen(o->sval) + 1
                             : (o->width ? o->width : 4);
    if (oldp) {
        uint64_t cap = oldlenp ? ocerz_ld(oldlenp, 8) : need;
        if (cap < need) {
            if (oldlenp)
                ocerz_st(oldlenp, 8, need);
            ret_err(cpu, OCERZ_ENOMEM_V);
            return OCERZ_STEP_OK;
        }
        if (o->is_str)
            memcpy(ocerz_g2h(oldp), o->sval, (size_t)need);
        else
            ocerz_st(oldp, (int)need, o->ival);
    }
    if (oldlenp)
        ocerz_st(oldlenp, 8, need);
    ret_ok(cpu, 0);
    return OCERZ_STEP_OK;
}

#define X86_SYSCTL_MIB 0x4f43
static const struct { const char *name; uint8_t width; uint64_t val; const char *sval; } g_x86_sysctl[] = {
    { "hw.optional.mmx",              4, 1, NULL }, { "hw.optional.sse",               4, 1, NULL },
    { "hw.optional.sse2",             4, 1, NULL }, { "hw.optional.sse3",              4, 1, NULL },
    { "hw.optional.supplementalsse3", 4, 1, NULL }, { "hw.optional.sse4_1",            4, 1, NULL },
    { "hw.optional.sse4_2",           4, 1, NULL }, { "hw.optional.x86_64",            4, 1, NULL },
    { "hw.optional.aes",              4, 0, NULL }, { "hw.optional.avx1_0",            4, 0, NULL },
    { "hw.optional.rdrand",           4, 0, NULL }, { "hw.optional.f16c",              4, 0, NULL },
    { "hw.optional.enfstrg",          4, 0, NULL }, { "hw.optional.fma",               4, 0, NULL },
    { "hw.optional.avx2_0",           4, 0, NULL }, { "hw.optional.bmi1",              4, 0, NULL },
    { "hw.optional.bmi2",             4, 0, NULL }, { "hw.optional.rtm",               4, 0, NULL },
    { "hw.optional.hle",              4, 0, NULL }, { "hw.optional.adx",               4, 0, NULL },
    { "hw.optional.mpx",              4, 0, NULL }, { "hw.optional.sgx",               4, 0, NULL },
    { "hw.optional.avx512f",          4, 0, NULL }, { "hw.optional.avx512cd",          4, 0, NULL },
    { "hw.optional.avx512dq",         4, 0, NULL }, { "hw.optional.avx512bw",          4, 0, NULL },
    { "hw.optional.avx512vl",         4, 0, NULL }, { "hw.optional.avx512ifma",        4, 0, NULL },
    { "hw.optional.avx512vbmi",       4, 0, NULL },
    { "machdep.cpu.features", 0, 0, "FPU VME DE PSE TSC MSR PAE MCE CX8 APIC SEP MTRR PGE MCA CMOV PAT "
                                    "PSE36 CLFSH MMX FXSR SSE SSE2 SSE3 SSSE3 CX16 SSE4.1 SSE4.2 POPCNT" },
    { "machdep.cpu.feature_bits",     8, 0x00982201078bfbffull, NULL },
    { "machdep.cpu.extfeatures",      0, 0, "SYSCALL XD RDTSCP EM64T LAHF" },
    { "machdep.cpu.extfeature_bits",  8, 0x0000000128100800ull, NULL },
    { "machdep.cpu.leaf7_features",   0, 0, "" },
    { "machdep.cpu.leaf7_feature_bits", 8, 0, NULL },
    { "machdep.cpu.family",           4, 6, NULL },
};

static int x86_sysctl_find(const char *name)
{
    for (unsigned i = 0; i < sizeof g_x86_sysctl / sizeof g_x86_sysctl[0]; i++)
        if (strcmp(name, g_x86_sysctl[i].name) == 0)
            return (int)i;
    return -1;
}

/* Under an engine with a CPUID of its own (-fex), the x86 feature answers follow it, as a Mac's follow its processor. */
static uint64_t x86_sysctl_value(int idx)
{
    static const struct { const char *name; uint32_t leaf; uint8_t reg, bit; } bits[] = {
        { "hw.optional.aes", 1, 2, 25 }, { "hw.optional.avx1_0", 1, 2, 28 }, { "hw.optional.rdrand", 1, 2, 30 },
        { "hw.optional.f16c", 1, 2, 29 }, { "hw.optional.fma", 1, 2, 12 }, { "hw.optional.enfstrg", 7, 1, 9 },
        { "hw.optional.avx2_0", 7, 1, 5 }, { "hw.optional.bmi1", 7, 1, 3 }, { "hw.optional.bmi2", 7, 1, 8 },
        { "hw.optional.rtm", 7, 1, 11 }, { "hw.optional.hle", 7, 1, 4 }, { "hw.optional.adx", 7, 1, 19 },
        { "hw.optional.mpx", 7, 1, 14 }, { "hw.optional.sgx", 7, 1, 2 }, { "hw.optional.avx512f", 7, 1, 16 },
        { "hw.optional.avx512cd", 7, 1, 28 }, { "hw.optional.avx512dq", 7, 1, 17 }, { "hw.optional.avx512bw", 7, 1, 30 },
        { "hw.optional.avx512vl", 7, 1, 31 }, { "hw.optional.avx512ifma", 7, 1, 21 }, { "hw.optional.avx512vbmi", 7, 2, 1 },
    };
    if (ocerz_engine_cpuid)
        for (unsigned i = 0; i < sizeof bits / sizeof bits[0]; i++)
            if (strcmp(bits[i].name, g_x86_sysctl[idx].name) == 0) {
                uint32_t r[4];
                ocerz_engine_cpuid(bits[i].leaf, 0, r);
                return (r[bits[i].reg] >> bits[i].bit) & 1;
            }
    return g_x86_sysctl[idx].val;
}

static int x86_sysctl_emit(OcerzCPU *cpu, int idx, uint64_t oldp, uint64_t oldlenp)
{
    const char *s = g_x86_sysctl[idx].sval;
    uint64_t need = s ? (uint64_t)strlen(s) + 1 : g_x86_sysctl[idx].width;
    if (oldp) {
        uint64_t cap = oldlenp ? ocerz_ld(oldlenp, 8) : need;
        if (cap < need) {
            if (oldlenp)
                ocerz_st(oldlenp, 8, need);
            ret_err(cpu, OCERZ_ENOMEM_V);
            return OCERZ_STEP_OK;
        }
        if (s)
            memcpy(ocerz_g2h(oldp), s, (size_t)need);
        else
            ocerz_st(oldp, (int)need, x86_sysctl_value(idx));
    }
    if (oldlenp)
        ocerz_st(oldlenp, 8, need);
    ret_ok(cpu, 0);
    return OCERZ_STEP_OK;
}

/*
 * The same answers for native mode, whose sysctl, sysctlbyname,
 * sysctlnametomib and uname reach the host's own functions (src/sysbridge.c)
 * and would tell the guest it runs on an arm64 Mac: uname -m said arm64.
 * ocerz_sysctl_x86_value gives what a name is answered with, a string in *s
 * or a number of *width bytes in *v.  ocerz_sysctl_x86_name gives the name
 * behind a MIB: an overridden name the host resolves, hw.pagesize's fixed
 * number, or the {X86_SYSCTL_MIB, index} pair ocerz_sysctl_x86_mib hands out
 * for an x86-only name, the way cache mode's sysctl answers name2oid.
 */
int ocerz_sysctl_x86_value(const char *name, const char **s, uint64_t *v, unsigned *width)
{
    ocerz_sysctl_ovr_resolve();
    for (unsigned i = 0; i < sizeof g_sysctl_ovr / sizeof g_sysctl_ovr[0]; i++) {
        const struct ocerz_sysctl_ovr *o = &g_sysctl_ovr[i];
        if (strcmp(o->name, name) != 0)
            continue;
        *s = o->is_str ? o->sval : NULL;
        *v = o->ival;
        *width = o->width ? o->width : 4;
        return 1;
    }
    int x = x86_sysctl_find(name);
    if (x < 0)
        return 0;
    *s = g_x86_sysctl[x].sval;
    *v = x86_sysctl_value(x);
    *width = g_x86_sysctl[x].width;
    return 1;
}

const char *ocerz_sysctl_x86_name(const int *mib, unsigned n)
{
    if (n == 2 && mib[0] == X86_SYSCTL_MIB)
        return (unsigned)mib[1] < sizeof g_x86_sysctl / sizeof g_x86_sysctl[0] ? g_x86_sysctl[mib[1]].name : NULL;
    ocerz_sysctl_ovr_resolve();
    for (unsigned i = 0; i < sizeof g_sysctl_ovr / sizeof g_sysctl_ovr[0]; i++) {
        const struct ocerz_sysctl_ovr *o = &g_sysctl_ovr[i];
        if (o->resolved && o->miblen == n && memcmp(mib, o->mib, (size_t)n * sizeof(int)) == 0)
            return o->name;
    }
    return n == 2 && mib[0] == CTL_HW && mib[1] == HW_PAGESIZE ? "hw.pagesize" : NULL;
}

int ocerz_sysctl_x86_mib(const char *name, int mib[2])
{
    int x = x86_sysctl_find(name);
    if (x < 0)
        return 0;
    mib[0] = X86_SYSCTL_MIB;
    mib[1] = x;
    return 1;
}

static int sys_sysctl(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    uint64_t nlen = a[1];
    static int sclog2 = -1;
    if (sclog2 < 0) sclog2 = getenv("OCERZ_SYSCTLLOG") ? 1 : 0;
    if (nlen == 2 && a[4] && a[5] && a[5] < 160 &&
        ocerz_ld(a[0], 4) == 0 && ocerz_ld(a[0] + 4, 4) == 3) {
        char nm[160];
        memcpy(nm, ocerz_g2h(a[4]), (size_t)a[5]);
        nm[a[5]] = 0;
        int idx = x86_sysctl_find(nm);
        if (idx >= 0) {
            uint64_t cap = a[3] ? ocerz_ld(a[3], 8) : 0;
            if (!a[2] || cap < 8) {
                ret_err(cpu, OCERZ_ENOMEM_V);
                return OCERZ_STEP_OK;
            }
            ocerz_st(a[2], 4, X86_SYSCTL_MIB);
            ocerz_st(a[2] + 4, 4, (uint64_t)idx);
            ocerz_st(a[3], 8, 8);
            ret_ok(cpu, 0);
            return OCERZ_STEP_OK;
        }
    }
    if (a[4] == 0 && nlen == 2 && ocerz_ld(a[0], 4) == X86_SYSCTL_MIB) {
        uint32_t idx = (uint32_t)ocerz_ld(a[0] + 4, 4);
        if (idx < sizeof g_x86_sysctl / sizeof g_x86_sysctl[0])
            return x86_sysctl_emit(cpu, (int)idx, a[2], a[3]);
    }
    if (a[4] == 0 && nlen >= 2 && nlen <= 8) {
        int mib[8];
        for (uint64_t i = 0; i < nlen; i++)
            mib[i] = (int)(int32_t)ocerz_ld(a[0] + i * 4, 4);
        ocerz_sysctl_ovr_resolve();
        if (sclog2)
            fprintf(stderr, "ocerz: sysctl mib=%d.%d nlen=%llu oldp=%#llx oldlenp=%#llx\n",
                    mib[0], nlen>1?mib[1]:-1, (unsigned long long)nlen,
                    (unsigned long long)a[2], (unsigned long long)a[3]);
        for (unsigned i = 0; i < sizeof g_sysctl_ovr / sizeof g_sysctl_ovr[0]; i++) {
            const struct ocerz_sysctl_ovr *o = &g_sysctl_ovr[i];
            if (!o->resolved || o->miblen != nlen)
                continue;
            if (memcmp(mib, o->mib, (size_t)nlen * sizeof(int)) == 0)
                return ocerz_sysctl_ovr_emit(cpu, o, a[2], a[3]);
        }
        if (nlen == 2 && mib[0] == 6 && mib[1] == 7 ) {
            static const struct ocerz_sysctl_ovr pgo =
                { "hw.pagesize(legacy)", 0, NULL, 4096, {0}, 2, 1, 4 };
            return ocerz_sysctl_ovr_emit(cpu, &pgo, a[2], a[3]);
        }
    }
    uint64_t fa[8];
    memcpy(fa, a, sizeof fa);
    for (int i = 0; i < 8; i++)
        if ((0x1du & (1u << i)) && fa[i] != 0)
            fa[i] = (uint64_t)(uintptr_t)ocerz_g2h(fa[i]);
    int err = 0;
    uint64_t ret2 = 0;
    uint64_t r = ocerz_host_syscall(202, fa, &ret2, &err);
    if (err)
        ret_err(cpu, r);
    else
        ret_ok(cpu, r);
    return OCERZ_STEP_OK;
}

static void sys_mac_syscall_log(OcerzCPU *cpu, uint64_t a[8])
{
    (void)cpu;
    char pol[32] = "";
    for (int i = 0; a[0] && i < 31; i++) {
        pol[i] = (char)ocerz_ld(a[0] + (uint64_t)i, 1);
        if (!pol[i]) break;
    }
    fprintf(stderr, "ocerz: MACSYS[%d] policy=%s call=%#llx arg=%#llx:", (int)getpid(), pol,
            (unsigned long long)a[1], (unsigned long long)a[2]);
    for (int i = 0; a[2] && i < 8 && ocerz_addr_readable(a[2] + (uint64_t)i * 8); i++)
        fprintf(stderr, " %#llx", (unsigned long long)ocerz_ld(a[2] + (uint64_t)i * 8, 8));
    fprintf(stderr, "\n");
}

static int sys_mac_syscall(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    static int log = -1;
    if (log < 0) log = getenv("OCERZ_MACSYSLOG") ? 1 : 0;
    if (log)
        sys_mac_syscall_log(cpu, a);
    uint64_t fa[8];
    memcpy(fa, a, sizeof fa);
    if (fa[0])
        fa[0] = (uint64_t)(uintptr_t)ocerz_g2h(fa[0]);
    uint64_t slot[12], orig[12];
    int ns = 0;
    if (a[2]) {
        uint64_t sp = cpu->gpr[OCERZ_RSP];
        uint64_t lo = sp > 0x10000 ? sp - 0x10000 : 0, hi = sp + 0x100000;
        static int off = -1;
        if (off < 0) off = getenv("OCERZ_NO_MACSYS_XLATE") ? 1 : 0;
        for (int i = 0; !off && i < 12 && ocerz_addr_readable(a[2] + (uint64_t)i * 8 + 7); i++) {
            uint64_t at = a[2] + (uint64_t)i * 8, w = ocerz_ld(at, 8);
            uint64_t hw = w >= lo && w < hi ? (uint64_t)(uintptr_t)ocerz_g2h(w) : w;
            if (hw != w) {
                slot[ns] = at;
                orig[ns] = w;
                ns++;
                ocerz_st(at, 8, hw);
            }
        }
        fa[2] = (uint64_t)(uintptr_t)ocerz_g2h(a[2]);
    }
    int err = 0;
    uint64_t ret2 = 0;
    uint64_t r = ocerz_host_syscall(381, fa, &ret2, &err);
    for (int k = ns - 1; k >= 0; k--)
        ocerz_st(slot[k], 8, orig[k]);
    if (err)
        ret_err(cpu, r);
    else
        ret_ok(cpu, r);
    return OCERZ_STEP_OK;
}

static int sys_sysctlbyname(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    char name[160];
    uint64_t nl = a[1];
    if (nl >= sizeof name) nl = sizeof name - 1;
    if (nl)
        memcpy(name, ocerz_g2h(a[0]), (size_t)nl);
    name[nl] = 0;
    static int sclog = -1;
    if (sclog < 0) sclog = getenv("OCERZ_SYSCTLLOG") ? 1 : 0;
    if (sclog)
        fprintf(stderr, "ocerz: sysctlbyname '%s' oldp=%#llx\n", name, (unsigned long long)a[2]);
    if (strcmp(name, "sysctl.proc_translated") == 0) {
        if (a[3]) {
            uint64_t cap = ocerz_ld(a[3], 8);
            if (a[2] && cap >= 4)
                ocerz_st(a[2], 4, 1);
            ocerz_st(a[3], 8, 4);
        }
        ret_ok(cpu, 0);
        return OCERZ_STEP_OK;
    }
    int x86 = x86_sysctl_find(name);
    if (x86 >= 0)
        return x86_sysctl_emit(cpu, x86, a[2], a[3]);
    uint64_t fa[8];
    memcpy(fa, a, sizeof fa);
    for (int i = 0; i < 8; i++)
        if ((0x1du & (1u << i)) && fa[i] != 0)
            fa[i] = (uint64_t)(uintptr_t)ocerz_g2h(fa[i]);
    int err = 0;
    uint64_t ret2 = 0;
    uint64_t r = ocerz_host_syscall(274, fa, &ret2, &err);
    if (err)
        ret_err(cpu, r);
    else
        ret_ok(cpu, r);
    return OCERZ_STEP_OK;
}

struct ocerz_kevent_qos_s {
    uint64_t ident;
    int16_t  filter;
    uint16_t flags;
    uint32_t qos;
    uint64_t udata;
    uint32_t fflags;
    uint32_t xflags;
    int64_t  data;
    uint64_t ext[4];
};

_Static_assert(sizeof(struct ocerz_kevent_qos_s) == 72, "kevent_qos_s must be 72 bytes");
_Static_assert(offsetof(struct ocerz_kevent_qos_s, ident)  == 0x00, "kevent ident offset");
_Static_assert(offsetof(struct ocerz_kevent_qos_s, filter) == 0x08, "kevent filter offset");
_Static_assert(offsetof(struct ocerz_kevent_qos_s, flags)  == 0x0a, "kevent flags offset");
_Static_assert(offsetof(struct ocerz_kevent_qos_s, qos)    == 0x0c, "kevent qos offset");
_Static_assert(offsetof(struct ocerz_kevent_qos_s, udata)  == 0x10, "kevent udata offset");
_Static_assert(offsetof(struct ocerz_kevent_qos_s, fflags) == 0x18, "kevent fflags offset");
_Static_assert(offsetof(struct ocerz_kevent_qos_s, xflags) == 0x1c, "kevent xflags offset");
_Static_assert(offsetof(struct ocerz_kevent_qos_s, data)   == 0x20, "kevent data offset");
_Static_assert(offsetof(struct ocerz_kevent_qos_s, ext)    == 0x28, "kevent ext offset");

static uint64_t ocerz_kev_stride(void)
{
    static int s40 = -1;
    if (s40 < 0)
        s40 = getenv("OCERZ_STRIDE40") != NULL ? 1 : 0;
    return s40 ? (uint64_t)0x40 : (uint64_t)0x48;
}
#define OCERZ_KEVENT_QOS_S (ocerz_kev_stride())

#define OCERZ_WQ_KEVENT_LIST_LEN 16
#define OCERZ_OOL_COPY_MAX (64ull * 1024 * 1024)

#define OCERZ_KEVENT_QOS_REARM ((uint64_t)0x48)

static int sys_kevent_id(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8]);
static void ocerz_hostwq_register(OcerzVM *vm);
static void ocerz_kev_timer_to_host(void *hev, int nev);
void ocerz_unstick_start(void);

#define OCERZ_EVFILT_TIMER (-7)
#define OCERZ_NOTE_LEEWAY   0x00000010u
#define OCERZ_NOTE_MACHTIME 0x00000100u

#define OCERZ_WQ_FLAG_OVERCOMMIT 0x10000ull
#define OCERZ_PTHREAD_PRIORITY_OVERCOMMIT 0x80000000ull
/* A request for, or a thread of, libdispatch's cooperative pool: Swift concurrency's global executor runs there. */
#define OCERZ_PTHREAD_PRIORITY_COOPERATIVE 0x08000000ull
#define OCERZ_WQ_FLAG_COOPERATIVE 0x01000000ull

static void wl_dqdump(const char *tag, uint64_t id, unsigned cpun, unsigned kp)
{
    if (!id)
        return;
    fprintf(stderr, "ocerz: DQ %-6s id=%#llx cpu#%u kport=%#x |", tag,
            (unsigned long long)id, cpun, kp);
    for (uint64_t off = 0; off <= 0x48; off += 8)
        fprintf(stderr, " +%02llx=%016llx", (unsigned long long)off,
                (unsigned long long)ocerz_ld(id + off, 8));
    fprintf(stderr, "\n");
}

static __thread void **g_hostwq_tl_events;
static __thread int   *g_hostwq_tl_nevents;
static __thread int    g_hostwq_tl_evcap;

struct ocerz_worker_pub {
    pthread_mutex_t m;
    pthread_cond_t c;
    int published;
};

static void cpu_fresh_thread_state(OcerzCPU *c)
{
    c->suspend_count = 0;
    c->susp_parked = 0;
    c->susp_host = 0;
    c->susp_have_gpr = 0;
    c->block_since_ns = 0;
    c->block_started_ns = 0;
    c->block_nokick = 0;
    c->unix_gs_base = 0;
}

struct ocerz_worker {
    OcerzVM *vm;
    OcerzCPU cpu;
    int counts_wq;
    struct ocerz_worker_pub *pub;
};

static volatile int g_wq_running;

static uint64_t g_active_wl[128];
static pthread_mutex_t g_wl_lock = PTHREAD_MUTEX_INITIALIZER;

static int wl_try_acquire(uint64_t id)
{
    if (id == 0)
        return 0;
    pthread_mutex_lock(&g_wl_lock);
    int slot = -1;
    for (int i = 0; i < 128; i++) {
        if (g_active_wl[i] == id) {
            pthread_mutex_unlock(&g_wl_lock);
            return 0;
        }
        if (g_active_wl[i] == 0 && slot < 0)
            slot = i;
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_wl_lock);
        return 0;
    }
    g_active_wl[slot] = id;
    pthread_mutex_unlock(&g_wl_lock);
    return 1;
}

static void wl_release(uint64_t id)
{
    if (id == 0)
        return;
    pthread_mutex_lock(&g_wl_lock);
    for (int i = 0; i < 128; i++)
        if (g_active_wl[i] == id) {
            g_active_wl[i] = 0;
            break;
        }
    pthread_mutex_unlock(&g_wl_lock);
}

static int ocerz_cpu_count(void)
{
    static int n;
    int cur = __atomic_load_n(&n, __ATOMIC_RELAXED);
    if (cur)
        return cur;
    size_t sz = sizeof(cur);
    int v = 0;
    if (sysctlbyname("hw.activecpu", &v, &sz, NULL, 0) != 0 || v < 1)
        v = 1;
    __atomic_store_n(&n, v, __ATOMIC_RELAXED);
    return v;
}

static int ocerz_next_cpu_number(void)
{
    static volatile int seq;
    int idx = __atomic_fetch_add(&seq, 1, __ATOMIC_SEQ_CST);
    int ncpu = ocerz_cpu_count();
    return 1 + (idx % (ncpu > 1 ? ncpu - 1 : 1));
}

static int ocerz_wq_run_exit(OcerzVM *vm, OcerzCPU *t, uint64_t pth, mach_port_t kp);

static void *ocerz_worker_entry(void *p)
{
    struct ocerz_worker *w = (struct ocerz_worker *)p;

    ocerz_init_gate_wait();
    mach_port_t kp = mach_thread_self();
    w->cpu.gpr[OCERZ_RSI] = kp;
    ocerz_st(w->cpu.gpr[OCERZ_RDI] + 0xf8, 4, (uint64_t)(uint32_t)kp);
    if (w->pub) {
        struct ocerz_worker_pub *pub = w->pub;
        w->pub = NULL;
        pthread_mutex_lock(&pub->m);
        pub->published = 1;
        pthread_cond_signal(&pub->c);
        pthread_mutex_unlock(&pub->m);
    }
    if (getenv("OCERZ_THREADLOG"))
        fprintf(stderr, "ocerz: THREADSTART[%d] cpu#%u rip=%#llx pth=%#llx kp=%#x\n",
                (int)getpid(), w->cpu.cpu_number,
                (unsigned long long)w->cpu.rip,
                (unsigned long long)w->cpu.gpr[OCERZ_RDI], kp);
    int wrc = ocerz_vm_run_cpu(w->vm, &w->cpu);
    if (getenv("OCERZ_THREADLOG"))
        fprintf(stderr, "ocerz: THREADDONE[%d] cpu#%u rip=%#llx rc=%d\n",
                (int)getpid(), w->cpu.cpu_number, (unsigned long long)w->cpu.rip, wrc);
    extern char ocerz_cmdline_summary[];
    if (wrc == 125) {
        fprintf(stderr, "ocerz: fatal on guest thread cpu#%u; exiting process %d \"%s\"\n",
                w->cpu.cpu_number, (int)getpid(), ocerz_cmdline_summary);
        exit(125);
    }
    if (w->counts_wq && w->cpu.wq_returned && !w->vm->exited) {
        wrc = ocerz_wq_run_exit(w->vm, &w->cpu, w->cpu.gs_base - 0xe0, kp);
        if (wrc == 125) {
            fprintf(stderr, "ocerz: fatal on guest thread cpu#%u; exiting process %d \"%s\"\n",
                    w->cpu.cpu_number, (int)getpid(), ocerz_cmdline_summary);
            exit(125);
        }
    }
    mach_port_deallocate(mach_task_self(), kp);
    if (w->counts_wq) {
        wl_release(w->cpu.wq_workloop_id);
        __atomic_fetch_sub(&g_wq_running, 1, __ATOMIC_SEQ_CST);
    }
    free(w);
    return NULL;
}

static int ocerz_spawn_worker(OcerzVM *vm, const OcerzCPU *tmpl)
{
    ocerz_jit_thread_appears(vm);
    struct ocerz_worker *w = (struct ocerz_worker *)calloc(1, sizeof *w);
    if (!w)
        return -1;
    w->vm = vm;
    w->cpu = *tmpl;
    cpu_fresh_thread_state(&w->cpu);
    w->counts_wq = 1;

    w->cpu.ras_top = 0;
    memset(w->cpu.ras, 0, sizeof w->cpu.ras);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16ull * 1024 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    int rc = pthread_create(&th, &attr, ocerz_worker_entry, w);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        free(w);
        return -1;
    }
    ocerz_unstick_start();
    return 0;
}

void ocerz_vm_atfork_prepare(void);
void ocerz_vm_atfork_parent(void);
void ocerz_vm_atfork_child(void);

static void ocerz_fork_prepare(void)
{
    ocerz_init_gate_prefork();
    ocerz_vm_atfork_prepare();
    pthread_mutex_lock(&g_wl_lock);
    ocerz_jit_prefork();
    ocerz_mem_prefork();
    ocerz_cache_prefork();
}

static void ocerz_fork_parent(void)
{
    ocerz_mem_postfork();
    ocerz_jit_postfork();
    pthread_mutex_unlock(&g_wl_lock);
    ocerz_vm_atfork_parent();
    ocerz_init_gate_postfork_parent();
    ocerz_cache_postfork();
}

static void ocerz_fork_child(void)
{
    ocerz_hwtso_postfork_child();
    ocerz_mem_pin_refresh();
    ocerz_mem_postfork();
    ocerz_jit_postfork();
    ocerz_jit_postfork_child();
    ocerz_bridge_postfork_child();
    ocerz_tcache_child();
    ocerz_abi_postfork_child();
    ocerz_apidb_postfork_child();
    ocerz_vdylib_postfork_child();
    memset(g_active_wl, 0, sizeof g_active_wl);
    pthread_mutex_unlock(&g_wl_lock);
    ocerz_vm_atfork_child();
    __atomic_store_n(&g_wq_running, 0, __ATOMIC_SEQ_CST);
    ocerz_init_gate_postfork_child();
    ocerz_cache_postfork();
}

static pthread_once_t g_fork_atfork_once = PTHREAD_ONCE_INIT;
static int g_fork_atfork_error;

static void ocerz_fork_register_atfork(void)
{
    g_fork_atfork_error = pthread_atfork(
        ocerz_fork_prepare, ocerz_fork_parent, ocerz_fork_child);
}

void ocerz_fork_register(void)
{
    pthread_once(&g_fork_atfork_once, ocerz_fork_register_atfork);
}

static int guest_fork_apply(OcerzVM *vm, pid_t *out)
{
    ocerz_jit_fork_appears(vm);
    int once_error = pthread_once(&g_fork_atfork_once, ocerz_fork_register_atfork);
    if (once_error != 0 || g_fork_atfork_error != 0)
        return once_error ? once_error : g_fork_atfork_error;
    pid_t pid = fork();
    if (pid == 0) {
    if (getenv("OCERZ_HOSTMASKLOG")) {
        sigset_t hm_; unsigned hv_ = 0;
        if (pthread_sigmask(SIG_BLOCK, NULL, &hm_) == 0)
            for (int sg_ = 1; sg_ < 32; sg_++) if (sigismember(&hm_, sg_)) hv_ |= 1u << sg_;
        fprintf(stderr, "ocerz: HOSTMASK-FORKCHILD[%d] mask=%#x\n", (int)getpid(), hv_);
    }
    }
    if (pid < 0)
        return errno;
    *out = pid;
    return 0;
}

static int sys_fork(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)a;
    pid_t pid = 0;
    int e = guest_fork_apply(vm, &pid);
    if (e) {
        ret_err(cpu, (uint64_t)e);
        return OCERZ_STEP_OK;
    }
    if (pid == 0) {
        ret_ok2(cpu, 0, 1);
        return OCERZ_STEP_OK;
    }
    ret_ok2(cpu, (uint64_t)pid, 0);
    return OCERZ_STEP_OK;
}

int ocerz_guest_fork(struct OcerzVM *vm, OcerzCPU *cpu, int *pid_out)
{
    (void)cpu;
    pid_t pid = 0;
    int e = guest_fork_apply(vm, &pid);
    if (!e)
        *pid_out = pid;
    return e;
}

static const char *ocerz_self_path(void)
{
    static char buf[1024];
    if (!buf[0]) {
        uint32_t sz = sizeof buf;
        if (_NSGetExecutablePath(buf, &sz) != 0)
            buf[0] = 0;
    }
    return buf[0] ? buf : NULL;
}

static int env_inject_lowbase(char **henv, int m, int cap)
{
    static char lowbase_kv[40];
    static char topbase_kv[40];
    static char mode_kv[] = "OCERZ_MODE=native";
    int have_low = 0, have_top = 0, have_nano = 0, have_mode = 0;
    for (int i = 0; i < m; i++) {
        if (strncmp(henv[i], "OCERZ_LOWBASE=", 14) == 0)
            have_low = 1;
        if (strncmp(henv[i], "OCERZ_TOPBASE=", 14) == 0)
            have_top = 1;
        if (strncmp(henv[i], "MallocNanoZone=", 15) == 0)
            have_nano = 1;
        if (strncmp(henv[i], "OCERZ_MODE=", 11) == 0)
            have_mode = 1;
    }
    if (!have_nano && m < cap)
        henv[m++] = (char *)"MallocNanoZone=0";
    if (ocerz_mode == OCERZ_MODE_NATIVE && !have_mode && m < cap)
        henv[m++] = mode_kv;
    if (!ocerz_low_base)
        return m;
    if (!have_low && m < cap) {
        snprintf(lowbase_kv, sizeof lowbase_kv, "OCERZ_LOWBASE=%#llx",
                 (unsigned long long)ocerz_low_base);
        henv[m++] = lowbase_kv;
    }
    if (!have_top && m < cap) {
        snprintf(topbase_kv, sizeof topbase_kv, "OCERZ_TOPBASE=%#llx",
                 (unsigned long long)ocerz_top_base);
        henv[m++] = topbase_kv;
    }
    return m;
}

#define PSFA_STRIDE 1040
enum { PSFA_OPEN, PSFA_CLOSE, PSFA_DUP2, PSFA_INHERIT, PSFA_FILEPORT_DUP2, PSFA_CHDIR, PSFA_FCHDIR };
#define SPAWN_FLAGS_PUBLIC 0x44cf

static const char *spawn_guest_path(uint64_t g)
{
    const char *p = (const char *)ocerz_g2h(g);
    return memchr(p, 0, PATH_MAX) ? p : NULL;
}

static void spawn_attr_sanitized(posix_spawnattr_t *at, short flags, const sigset_t *def,
                                 sigset_t mask, pid_t pgroup)
{
    static const int keep[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, SIGUSR1, SIGEMT };
    for (size_t i = 0; i < sizeof keep / sizeof keep[0]; i++)
        sigdelset(&mask, keep[i]);
    posix_spawnattr_init(at);
    posix_spawnattr_setflags(at, (short)(flags & SPAWN_FLAGS_PUBLIC));
    posix_spawnattr_setsigdefault(at, def);
    posix_spawnattr_setsigmask(at, &mask);
    posix_spawnattr_setpgroup(at, pgroup);
}

static int spawn_guest_args(uint64_t adesc, posix_spawnattr_t *at, int *have_at,
                            posix_spawn_file_actions_t *fa, int *have_fa)
{
    *have_at = *have_fa = 0;
    if (!adesc)
        return 0;
    uint64_t attr_size = ocerz_ld(adesc, 8), attrp = ocerz_ld(adesc + 8, 8);
    uint64_t fa_size = ocerz_ld(adesc + 16, 8), fap = ocerz_ld(adesc + 24, 8);
    if (attrp && attr_size >= 16) {
        sigset_t def = (sigset_t)ocerz_ld(attrp + 4, 4);
        sigset_t mask = (sigset_t)ocerz_ld(attrp + 8, 4);
        spawn_attr_sanitized(at, (short)ocerz_ld(attrp, 2), &def, mask,
                             (pid_t)ocerz_ld(attrp + 12, 4));
        *have_at = 1;
    }
    if (!fap || fa_size < 8)
        return 0;
    uint32_t count = (uint32_t)ocerz_ld(fap + 4, 4);
    if (8 + (uint64_t)count * PSFA_STRIDE > fa_size)
        return EINVAL;
    posix_spawn_file_actions_init(fa);
    *have_fa = 1;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t act = fap + 8 + (uint64_t)i * PSFA_STRIDE;
        int type = (int)ocerz_ld(act, 4), fd = (int)ocerz_ld(act + 4, 4), arg = (int)ocerz_ld(act + 8, 4);
        const char *path = NULL;
        int rc;
        switch (type) {
        case PSFA_OPEN:
            path = spawn_guest_path(act + 14);
            rc = path ? posix_spawn_file_actions_addopen(fa, fd, path, arg, (mode_t)ocerz_ld(act + 12, 2))
                      : EINVAL;
            break;
        case PSFA_CLOSE:
            rc = posix_spawn_file_actions_addclose(fa, fd);
            break;
        case PSFA_DUP2:
            rc = posix_spawn_file_actions_adddup2(fa, fd, arg);
            break;
        case PSFA_INHERIT:
            rc = posix_spawn_file_actions_addinherit_np(fa, fd);
            break;
        case PSFA_FILEPORT_DUP2: {
            static int (*add_fileport)(posix_spawn_file_actions_t *, mach_port_t, int);
            if (!add_fileport)
                add_fileport = (int (*)(posix_spawn_file_actions_t *, mach_port_t, int))
                    dlsym(RTLD_DEFAULT, "posix_spawn_file_actions_add_fileportdup2_np");
            rc = add_fileport ? add_fileport(fa, (mach_port_t)fd, arg) : ENOTSUP;
            break;
        }
        case PSFA_CHDIR:
        case PSFA_FCHDIR: {
            static int (*add_chdir)(posix_spawn_file_actions_t *, const char *);
            static int (*add_fchdir)(posix_spawn_file_actions_t *, int);
            if (!add_chdir) {
                add_chdir = (int (*)(posix_spawn_file_actions_t *, const char *))
                    dlsym(RTLD_DEFAULT, "posix_spawn_file_actions_addchdir_np");
                add_fchdir = (int (*)(posix_spawn_file_actions_t *, int))
                    dlsym(RTLD_DEFAULT, "posix_spawn_file_actions_addfchdir_np");
            }
            if (type == PSFA_FCHDIR)
                rc = add_fchdir ? add_fchdir(fa, fd) : ENOTSUP;
            else if (!(path = spawn_guest_path(act + 8)))
                rc = EINVAL;
            else
                rc = add_chdir ? add_chdir(fa, path) : ENOTSUP;
            break;
        }
        default:
            fprintf(stderr, "ocerz: posix_spawn: skipping unknown file action %d\n", type);
            rc = 0;
            break;
        }
        if (rc)
            return rc;
    }
    return 0;
}

static int file_has_slice(const char *path, uint32_t cputype)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    uint8_t h[4096];
    ssize_t n = read(fd, h, sizeof h);
    close(fd);
    if (n < 8) return 0;
    uint32_t m = ((uint32_t)h[0] << 24) | ((uint32_t)h[1] << 16) | ((uint32_t)h[2] << 8) | h[3];
    if (m == 0xcafebabe || m == 0xcafebabf) {
        uint32_t nf = ((uint32_t)h[4] << 24) | ((uint32_t)h[5] << 16) | ((uint32_t)h[6] << 8) | h[7];
        int is64 = m == 0xcafebabf;
        size_t off = 8, esz = is64 ? 32 : 20;
        for (uint32_t i = 0; i < nf && off + esz <= (size_t)n; i++, off += esz) {
            uint32_t ct = ((uint32_t)h[off] << 24) | ((uint32_t)h[off+1] << 16) |
                          ((uint32_t)h[off+2] << 8) | h[off+3];
            if (ct == cputype) return 1;
        }
        return 0;
    }
    if (m == 0xcffaedfe)
        return ((uint32_t)h[4] | ((uint32_t)h[5] << 8) | ((uint32_t)h[6] << 16) |
                ((uint32_t)h[7] << 24)) == cputype;
    return 0;
}

static int file_has_x86_slice(const char *path)
{
    return file_has_slice(path, 0x01000007);
}

static int file_links_xcselect(const char *path)
{
    static const char want[] = "/usr/lib/libxcselect.dylib";
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    struct stat st;
    int found = 0;
    if (fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size <= (8 << 20)) {
        void *map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (map != MAP_FAILED) {
            found = memmem(map, (size_t)st.st_size, want, sizeof want - 1) != NULL;
            munmap(map, (size_t)st.st_size);
        }
    }
    close(fd);
    return found;
}

static int guest_child_runs_native(const char *path)
{
    static const char *const roots[] = { "/usr/", "/bin/", "/sbin/", "/System/", "/Library/Apple/" };
    static const char *const launchers[] = {
        "sh", "bash", "zsh", "dash", "ksh", "csh", "tcsh", "env", "xargs", "nohup", "nice", "time",
        "script", "sudo", "arch", "caffeinate", "perl", "python3", "ruby", "osascript",
    };
    static int off = -1;
    if (off < 0)
        off = getenv("OCERZ_NO_NATIVE_CHILDREN") ? 1 : 0;
    if (off || !path)
        return 0;
    char real[PATH_MAX];
    if (!realpath(path, real))
        return 0;
    if (!file_has_x86_slice(real) && file_has_slice(real, 0x0100000c))
        return 1;
    if (strncmp(real, "/usr/local/", 11) == 0)
        return 0;
    int system_path = 0;
    for (size_t i = 0; i < sizeof roots / sizeof roots[0] && !system_path; i++)
        system_path = strncmp(real, roots[i], strlen(roots[i])) == 0;
    if (!system_path)
        return 0;
    if (file_has_slice(real, 0x0100000c) && file_links_xcselect(real))
        return 1;
    if (ocerz_mode != OCERZ_MODE_NATIVE)
        return 0;
    const char *leaf = strrchr(real, '/');
    leaf = leaf ? leaf + 1 : real;
    for (size_t i = 0; i < sizeof launchers / sizeof launchers[0]; i++)
        if (strcmp(leaf, launchers[i]) == 0)
            return 0;
    return file_has_slice(real, 0x0100000c);
}

static int extract_plist_path(const char *cmd, char *out, size_t outsz)
{
    const char *dot = strstr(cmd, ".plist");
    if (!dot) return 0;
    const char *end = dot + 6;
    const char *q = NULL;
    for (const char *c = dot; c > cmd; c--)
        if (c[-1] == '\'' || c[-1] == '"') { q = c; break; }
    if (!q) return 0;
    size_t len = (size_t)(end - q);
    if (!len || len >= outsz) return 0;
    memcpy(out, q, len);
    out[len] = 0;
    return 1;
}

static void launchctl_enable_label(const char *label)
{
    if (!label || !label[0])
        return;
    char target[512];
    snprintf(target, sizeof target, "gui/%u/%s", (unsigned)getuid(), label);
    char *const argv[] = { (char *)"launchctl", (char *)"enable", target, NULL };
    extern char **environ;
    pid_t pid = 0;
    if (posix_spawn(&pid, "/bin/launchctl", NULL, NULL, argv, environ) != 0 || pid <= 0)
        return;
    int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
}

static int plistbuddy(const char *path, const char *cmd, char *out, size_t outsz)
{
    char tmpl[] = "/tmp/ocerz_plb.XXXXXX";
    int fd = -1;
    if (out) {
        fd = mkstemp(tmpl);
        if (fd < 0)
            return 0;
    }
    char *const argv[] = { (char *)"PlistBuddy", (char *)"-c", (char *)cmd,
                           (char *)path, NULL };
    posix_spawn_file_actions_t fa;
    int have_fa = 0;
    if (fd >= 0) {
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_adddup2(&fa, fd, 1);
        have_fa = 1;
    }
    extern char **environ;
    pid_t pid = 0;
    int rc = posix_spawn(&pid, "/usr/libexec/PlistBuddy", have_fa ? &fa : NULL,
                         NULL, argv, environ);
    if (have_fa)
        posix_spawn_file_actions_destroy(&fa);
    if (fd >= 0)
        close(fd);
    if (rc != 0 || pid <= 0) {
        if (fd >= 0)
            unlink(tmpl);
        return 0;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    int ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (fd >= 0) {
        if (ok) {
            int r = open(tmpl, O_RDONLY);
            if (r >= 0) {
                ssize_t n = read(r, out, outsz - 1);
                close(r);
                if (n > 0) {
                    out[n] = 0;
                    char *nl = strchr(out, '\n');
                    if (nl)
                        *nl = 0;
                } else {
                    ok = 0;
                }
            } else {
                ok = 0;
            }
        }
        unlink(tmpl);
    }
    return ok;
}

static int file_contains(const char *path, const char *needle)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > (1 << 20)) {
        close(fd);
        return 0;
    }
    char *buf = (char *)malloc((size_t)st.st_size);
    if (!buf) {
        close(fd);
        return 0;
    }
    ssize_t n = read(fd, buf, (size_t)st.st_size);
    close(fd);
    int found = n > 0 && memmem(buf, (size_t)n, needle, strlen(needle)) != NULL;
    free(buf);
    return found;
}

static void launchd_plist_mode(const char *path)
{
    char cur[64];
    int has = plistbuddy(path, "Print :EnvironmentVariables:OCERZ_MODE", cur, sizeof cur) && cur[0];
    if (ocerz_mode != OCERZ_MODE_NATIVE) {
        if (has)
            plistbuddy(path, "Delete :EnvironmentVariables:OCERZ_MODE", NULL, 0);
        return;
    }
    if (has && strcmp(cur, "native") == 0)
        return;
    plistbuddy(path, "Add :EnvironmentVariables dict", NULL, 0);
    if (!plistbuddy(path, "Add :EnvironmentVariables:OCERZ_MODE string native", NULL, 0))
        plistbuddy(path, "Set :EnvironmentVariables:OCERZ_MODE native", NULL, 0);
}

static void rewrite_launchd_plist_for_ocerz(const char *path, const char *self)
{
    char label[256];
    if (plistbuddy(path, "Print :Label", label, sizeof label))
        launchctl_enable_label(label);
    if (file_contains(path, self)) {
        launchd_plist_mode(path);
        return;
    }
    char exe[1024];
    int had_args = plistbuddy(path, "Print :ProgramArguments:0", exe, sizeof exe) && exe[0];
    if (!had_args && (!plistbuddy(path, "Print :Program", exe, sizeof exe) || !exe[0]))
        return;
    if (strcmp(exe, self) == 0 || !file_has_x86_slice(exe))
        return;
    char cmd[1400];
    if (!had_args) {
        plistbuddy(path, "Delete :ProgramArguments", NULL, 0);
        if (!plistbuddy(path, "Add :ProgramArguments array", NULL, 0))
            return;
    }
    snprintf(cmd, sizeof cmd, "Add :ProgramArguments:0 string %s", self);
    if (!plistbuddy(path, cmd, NULL, 0))
        return;
    if (!had_args) {
        snprintf(cmd, sizeof cmd, "Add :ProgramArguments:1 string %s", exe);
        plistbuddy(path, cmd, NULL, 0);
    }
    snprintf(cmd, sizeof cmd, "Add :Program string %s", self);
    plistbuddy(path, cmd, NULL, 0);
    snprintf(cmd, sizeof cmd, "Set :Program %s", self);
    plistbuddy(path, cmd, NULL, 0);
    launchd_plist_mode(path);
    if (getenv("OCERZ_IPCLOG")) {
        plistbuddy(path, "Add :StandardErrorPath string /tmp/ocerz_ipcserver.err", NULL, 0);
        plistbuddy(path, "Set :StandardErrorPath /tmp/ocerz_ipcserver.err", NULL, 0);
        plistbuddy(path, "Add :StandardOutPath string /tmp/ocerz_ipcserver.err", NULL, 0);
        plistbuddy(path, "Set :StandardOutPath /tmp/ocerz_ipcserver.err", NULL, 0);
    }
}

static void spawn_rewrite_launchd(char *const *hargv, int n, const char *self)
{
    for (int k = 0; k < n; k++) {
        if (!hargv[k] || !strstr(hargv[k], "launchctl") || !strstr(hargv[k], ".plist"))
            continue;
        char pp[1200];
        if (extract_plist_path(hargv[k], pp, sizeof pp) &&
            strstr(pp, "valvesoftware.steam"))
            rewrite_launchd_plist_for_ocerz(pp, self);
    }
}

static int spawn_mock_keychain(char **hargv, int n, int at, const char *gpath)
{
    const char *base = strrchr(gpath, '/');
    base = base ? base + 1 : gpath;
    if (strcmp(base, "Steam Helper") != 0 || getenv("OCERZ_NO_MOCK_KEYCHAIN") || n >= 259 || at > n)
        return n;
    for (int k = at; k < n; k++)
        if (hargv[k] && (strcmp(hargv[k], "--use-mock-keychain") == 0 ||
                         strncmp(hargv[k], "--type=crashpad-handler", 23) == 0))
            return n;
    memmove(&hargv[at + 1], &hargv[at], sizeof hargv[0] * (size_t)(n - at));
    hargv[at] = (char *)"--use-mock-keychain";
    return n + 1;
}

static int shebang_split(const char *path, char *line, size_t cap,
                         const char **interp, const char **arg)
{
    *interp = NULL;
    *arg = NULL;
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    ssize_t n = read(fd, line, cap - 1);
    close(fd);
    if (n < 2 || line[0] != '#' || line[1] != '!')
        return 0;
    line[n] = '\0';
    char *nl = strchr(line, '\n');
    if (nl)
        *nl = '\0';
    char *p = line + 2;
    while (*p == ' ' || *p == '\t')
        p++;
    if (!*p)
        return 0;
    *interp = p;
    while (*p && *p != ' ' && *p != '\t')
        p++;
    if (*p) {
        *p++ = '\0';
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p)
            *arg = p;
    }
    return 1;
}

static int guest_child_argv(char **hargv, int cap, const char *self, const char *path,
                            char *const *argv, char *shline, size_t shcap)
{
    int n = 0;
    hargv[n++] = (char *)(uintptr_t)self;
    hargv[n++] = (char *)"-path";
    const char *interp = NULL, *iarg = NULL;
    if (shebang_split(path, shline, shcap, &interp, &iarg)) {
        hargv[n++] = (char *)interp;
        hargv[n++] = (char *)"--";
        hargv[n++] = (char *)interp;
        if (iarg)
            hargv[n++] = (char *)iarg;
        hargv[n++] = (char *)path;
        for (int k = 1; argv && argv[0] && argv[k] && n < cap - 2; k++)
            hargv[n++] = argv[k];
    } else {
        hargv[n++] = (char *)path;
        hargv[n++] = (char *)"--";
        int first = n;
        for (int k = 0; argv && argv[k] && n < cap - 2; k++)
            hargv[n++] = argv[k];
        if (n == first)
            hargv[n++] = (char *)path;
        n = spawn_mock_keychain(hargv, n, first + 1, path);
    }
    hargv[n] = NULL;
    return n;
}

static void guest_child_env(char **henv, int cap, char *const *envp)
{
    int m = 0;
    for (int k = 0; envp && envp[k] && m < cap - 2; k++)
        henv[m++] = envp[k];
    m = env_inject_lowbase(henv, m, cap - 2);
    henv[m] = NULL;
}

static void guest_child_profile(const char *path)
{
    char abspath[PATH_MAX];
    ocerz_tcache_profile_exec(realpath(path, abspath) ? abspath : path);
}

static int guest_vector(uint64_t gv, char **out, int cap)
{
    int n = 0;
    uint64_t p;
    for (uint64_t at = gv; gv && n < cap - 1 && (p = ocerz_ld(at, 8)) != 0; at += 8)
        out[n++] = (char *)ocerz_g2h(p);
    out[n] = NULL;
    return n;
}

#define GUEST_ARGV_MAX 256
#define GUEST_ENV_MAX 512

static int guest_spawn_apply(OcerzVM *vm, pid_t *pid, const char *path,
                             const posix_spawn_file_actions_t *fa, const posix_spawnattr_t *at,
                             char *const *argv, char *const *envp)
{
    const char *self = ocerz_self_path();
    if (!self || !path)
        return EINVAL;
    if (access(path, X_OK) != 0)
        return errno;
    if (guest_child_runs_native(path)) {
        int count = 0;
        while (argv && argv[count])
            count++;
        spawn_rewrite_launchd(argv, count, self);
        return posix_spawn(pid, path, fa, at, argv, envp);
    }
    char *hargv[GUEST_ARGV_MAX + 12];
    char shline[1024];
    int n = guest_child_argv(hargv, GUEST_ARGV_MAX + 12, self, path, argv, shline, sizeof shline);
    spawn_rewrite_launchd(hargv, n, self);
    char *henv[GUEST_ENV_MAX + 8];
    guest_child_env(henv, GUEST_ENV_MAX + 8, envp);
    ocerz_jit_thread_appears(vm);
    guest_child_profile(path);
    short sf = 0;
    if (at && posix_spawnattr_getflags(at, &sf) == 0 && (sf & POSIX_SPAWN_SETEXEC))
        ocerz_tcache_flush();
    return posix_spawn(pid, self, fa, at, hargv, henv);
}

static int guest_exec_apply(const char *path, char *const *argv, char *const *envp)
{
    const char *self = ocerz_self_path();
    if (!self || !path || !argv)
        return EINVAL;
    if (getenv("OCERZ_HOSTMASKLOG")) {
        sigset_t hm_; unsigned hv_ = 0;
        if (pthread_sigmask(SIG_BLOCK, NULL, &hm_) == 0)
            for (int sg_ = 1; sg_ < 32; sg_++) if (sigismember(&hm_, sg_)) hv_ |= 1u << sg_;
        fprintf(stderr, "ocerz: HOSTMASK-EXEC[%d] mask=%#x path=%s\n", (int)getpid(), hv_, path);
    }
    if (access(path, X_OK) != 0)
        return errno;
    if (!guest_child_runs_native(path))
        guest_child_profile(path);
    ocerz_tcache_flush();
    if (guest_child_runs_native(path)) {
        execve(path, argv, envp);
        return errno;
    }
    char *hargv[GUEST_ARGV_MAX + 12];
    char shline[1024];
    int n = guest_child_argv(hargv, GUEST_ARGV_MAX + 12, self, path, argv, shline, sizeof shline);
    char *henv[GUEST_ENV_MAX + 8];
    guest_child_env(henv, GUEST_ENV_MAX + 8, envp);
    if (getenv("OCERZ_EXECLOG")) {
        fprintf(stderr, "ocerz: EXECLOG ->");
        for (int k = 0; k < n; k++)
            fprintf(stderr, " %s", hargv[k] ? hargv[k] : "(null)");
        fprintf(stderr, "\n");
    }
    execve(self, hargv, henv);
    int exec_errno = errno;
    if (getenv("OCERZ_EXECLOG"))
        fprintf(stderr, "ocerz: EXECFAIL[%d] %s: %s (%d)\n",
                (int)getpid(), self, strerror(exec_errno), exec_errno);
    return exec_errno;
}

static int sys_posix_spawn(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    if (!a[1]) {
        ret_err(cpu, EINVAL);
        return OCERZ_STEP_OK;
    }
    char *argv[GUEST_ARGV_MAX], *envp[GUEST_ENV_MAX];
    guest_vector(a[3], argv, GUEST_ARGV_MAX);
    guest_vector(a[4], envp, GUEST_ENV_MAX);
    posix_spawnattr_t at;
    posix_spawn_file_actions_t fa;
    int have_at, have_fa;
    pid_t hpid = 0;
    int rc = spawn_guest_args(a[2], &at, &have_at, &fa, &have_fa);
    if (rc == 0)
        rc = guest_spawn_apply(vm, &hpid, (const char *)ocerz_g2h(a[1]), have_fa ? &fa : NULL,
                               have_at ? &at : NULL, a[3] ? argv : NULL, a[4] ? envp : NULL);
    if (have_fa)
        posix_spawn_file_actions_destroy(&fa);
    if (have_at)
        posix_spawnattr_destroy(&at);
    if (rc != 0) {
        ret_err(cpu, (uint64_t)rc);
        return OCERZ_STEP_OK;
    }
    if (a[0])
        ocerz_st(a[0], 4, (uint64_t)(uint32_t)hpid);
    ret_ok(cpu, 0);
    return OCERZ_STEP_OK;
}

static int sys_execve(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    if (!a[0] || !a[1]) {
        ret_err(cpu, EINVAL);
        return OCERZ_STEP_OK;
    }
    char *argv[GUEST_ARGV_MAX], *envp[GUEST_ENV_MAX];
    guest_vector(a[1], argv, GUEST_ARGV_MAX);
    guest_vector(a[2], envp, GUEST_ENV_MAX);
    ret_err(cpu, (uint64_t)guest_exec_apply((const char *)ocerz_g2h(a[0]), argv, a[2] ? envp : NULL));
    return OCERZ_STEP_OK;
}

int ocerz_guest_execve(struct OcerzVM *vm, OcerzCPU *cpu, const char *path, char *const *argv,
                       char *const *envp)
{
    (void)vm;
    (void)cpu;
    return guest_exec_apply(path, argv, envp);
}

int ocerz_guest_posix_spawn(struct OcerzVM *vm, OcerzCPU *cpu, int *pid, const char *path,
                            const posix_spawn_file_actions_t *fa, const posix_spawnattr_t *attr,
                            char *const *argv, char *const *envp)
{
    (void)cpu;
    posix_spawnattr_t at;
    int have_at = 0;
    if (attr && *attr) {
        short flags = 0;
        sigset_t def, mask;
        pid_t pgroup = 0;
        sigemptyset(&def);
        sigemptyset(&mask);
        posix_spawnattr_getflags(attr, &flags);
        posix_spawnattr_getsigdefault(attr, &def);
        posix_spawnattr_getsigmask(attr, &mask);
        posix_spawnattr_getpgroup(attr, &pgroup);
        spawn_attr_sanitized(&at, flags, &def, mask, pgroup);
        have_at = 1;
    }
    pid_t hpid = 0;
    int rc = guest_spawn_apply(vm, &hpid, path, fa && *fa ? fa : NULL, have_at ? &at : NULL, argv,
                               envp);
    if (have_at)
        posix_spawnattr_destroy(&at);
    if (rc == 0 && pid)
        *pid = hpid;
    return rc;
}

#define OCERZ_PTHREAD_COOKIE 0x7ff8436bd690ull
#define OCERZ_WQ_GUARD_SIZE 0x1000ull

extern uint32_t ocerz_take_pending_async_sig(void);
extern uint32_t ocerz_take_pending_async_sig_mask(uint32_t accept);
static uint32_t async_accept(uint64_t guest_mask)
{
    return ~((uint32_t)guest_mask << 1) & ~1u;
}
extern uint32_t ocerz_peek_pending_async_sig(void);

#define OCERZ_ENV_ON(name) (__extension__({ static int _env_c = -1; if (_env_c < 0) _env_c = getenv(name) ? 1 : 0; _env_c; }))

static int sys_workq_kernreturn(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    uint64_t op = a[0];
    if (OCERZ_ENV_ON("OCERZ_WQLOG"))
        fprintf(stderr, "WQ cpu#%u op=%#llx a1=%#llx a2=%#llx a3=%#llx hostwq=%d\n", cpu->cpu_number,
                (unsigned long long)op, (unsigned long long)a[1], (unsigned long long)a[2],
                (unsigned long long)a[3], ocerz_hostwq_on());
    if (op == 0x4) {
        cpu->wq_returned = 1;
        cpu->terminated = 1;
        ret_ok(cpu, 0);
        return OCERZ_STEP_OK;
    }
    if (op == 0x40 || op == 0x100) {

        static int rearm40 = -1;
        if (rearm40 < 0)
            rearm40 = getenv("OCERZ_REARM40") != NULL;

        const uint64_t rstride = rearm40 ? (uint64_t)0x40 : OCERZ_KEVENT_QOS_REARM;

        void **evp = g_hostwq_tl_events;
        int   *nvp = g_hostwq_tl_nevents;
        if (evp && nvp) {
            int n = (int)(int64_t)a[2];

            if (n < 0) n = 0;

            if (OCERZ_ENV_ON("OCERZ_KRLOG")) {
                fprintf(stderr, "ocerz: KRET cpu#%u op=%#llx n=%d evcap=%d%s |",
                        cpu->cpu_number, (unsigned long long)op, n, g_hostwq_tl_evcap,
                        n > g_hostwq_tl_evcap ? "  **TRUNCATED**" : "");
                for (int i = 0; i < n && i < 8; i++) {
                    uint64_t k = a[1] + (uint64_t)i * rstride;
                    uint64_t wl = ocerz_ld(k + 0x00, 8);
                    fprintf(stderr, " [%d]{id=%#llx filt=%d fl=%#llx fflags=%#llx dqs+38=%#llx}%s", i,
                            (unsigned long long)wl,
                            (int)(int16_t)ocerz_ld(k + 0x08, 2),
                            (unsigned long long)ocerz_ld(k + 0x0a, 2),
                            (unsigned long long)ocerz_ld(k + 0x18, 4),
                            (unsigned long long)(wl ? ocerz_ld(wl + 0x38, 8) : 0),
                            i >= g_hostwq_tl_evcap ? "<<DROPPED" : "");
                }
                fprintf(stderr, "\n");
            }

            if (n > g_hostwq_tl_evcap) {
                fprintf(stderr,
                        "ocerz: BUG: workq_kernreturn re-arm list n=%d exceeds kernel buffer "
                        "capacity %d (op=%#llx) -- libdispatch's ddi_maxevents contract is "
                        "broken on this OS build; re-arms are being DROPPED\n",
                        n, g_hostwq_tl_evcap, (unsigned long long)op);
                n = g_hostwq_tl_evcap;
            }
            void *hbuf = *evp;
            if (hbuf && a[1]) {
                for (int i = 0; i < n; i++)
                    memcpy((char *)hbuf + (size_t)i * rstride,
                           ocerz_g2h(a[1] + (uint64_t)i * rstride),
                           rstride);
                ocerz_kev_timer_to_host(hbuf, n);
            } else {
                n = 0;
            }
            *nvp = n;
            g_hostwq_tl_events = NULL;
            g_hostwq_tl_nevents = NULL;
        }
        cpu->wq_returned = 1;
        cpu->terminated = 1;
        ret_ok(cpu, 0);
        return OCERZ_STEP_OK;
    }
    /* 0x20 asks for threads; 0x30 (REQTHREADS2) is how libdispatch asks for cooperative ones, and dropping it left
     * every Swift task unrun: Hearts of Iron IV's main thread waited forever in NSSpeechSynthesizer's init for one
     * that AXCoreUtilities runs synchronously. */
    if (op == 0x20 || op == 0x30) {

        if (ocerz_hostwq_on()) {
            ocerz_hostwq_register(vm);
            uint64_t fa[8];
            memcpy(fa, a, sizeof fa);
            uint64_t r2 = 0;
            int err = 0;
            uint64_t result = ocerz_host_syscall(368, fa, &r2, &err);
            if (err)
                ret_err(cpu, (int)result);
            else
                ret_ok(cpu, result);
            return OCERZ_STEP_OK;
        }
        int reqcount = (int)a[2];
        if (reqcount < 1)
            reqcount = 1;
        uint64_t prio = a[3];
        uint64_t cookie = ocerz_ld(OCERZ_PTHREAD_COOKIE, 8);
        uint64_t wqthread_start = __atomic_load_n(&g_wqthread_start, __ATOMIC_ACQUIRE);
        if (!wqthread_start) {
            ret_err(cpu, OCERZ_ENOTSUP_V);
            return OCERZ_STEP_OK;
        }
        int running = __atomic_load_n(&g_wq_running, __ATOMIC_SEQ_CST);
        int want = reqcount;
        if (want > 8)
            want = 8;
        if (running + want > 32)
            want = 32 - running;
        for (int i = 0; i < want; i++) {
            uint64_t region = ocerz_map_anywhere(0x200000, PROT_READ | PROT_WRITE);
            if (region == 0)
                break;
            __atomic_fetch_add(&g_wq_running, 1, __ATOMIC_SEQ_CST);
            uint64_t pth = region + 0x1f0000;
            ocerz_st(pth, 8, pth ^ cookie);
            ocerz_st(pth + 0xe0, 8, pth);
            OcerzCPU t = *cpu;
            t.terminated = 0;
            t.cpu_number = ocerz_next_cpu_number();
            t.rip = wqthread_start;
            uint32_t qosbits = (uint32_t)((prio >> 8) & 0x3fff);
            int qos_idx = qosbits ? (__builtin_ctz(qosbits) + 1) : 4;
            if (qos_idx < 1)
                qos_idx = 1;
            if (qos_idx > 6)
                qos_idx = 6;
            t.gpr[OCERZ_RSP] = pth - 0x100;
            t.gpr[OCERZ_RDI] = pth;
            t.gpr[OCERZ_RSI] = 0;
            t.gpr[OCERZ_RDX] = region + OCERZ_WQ_GUARD_SIZE;
            t.gpr[OCERZ_RCX] = 0;
            t.gpr[OCERZ_R8] = 0x40000ull | 0x200000ull | 0x4000ull | (uint64_t)qos_idx
                            | ((prio & OCERZ_PTHREAD_PRIORITY_OVERCOMMIT)
                               ? OCERZ_WQ_FLAG_OVERCOMMIT : 0)
                            | ((prio & OCERZ_PTHREAD_PRIORITY_COOPERATIVE) ? OCERZ_WQ_FLAG_COOPERATIVE : 0);
            t.gpr[OCERZ_R9] = 0;
            t.gs_base = pth + 0xe0;
            t.sig_altstack_sp = 0;
            t.sig_altstack_size = 0;
            t.sig_mask = 0;
            t.sig_pending = 0;
            t.sig_stop_n = 0;
            t.sig_on_stack = 0;
            t.sig_last_fault = 0;
            t.sig_repeat = 0;
            if (ocerz_spawn_worker(vm, &t) != 0) {
                __atomic_fetch_sub(&g_wq_running, 1, __ATOMIC_SEQ_CST);
                break;
            }
        }
        ret_ok(cpu, 0);
        return OCERZ_STEP_OK;
    }
    ret_ok(cpu, 0);
    return OCERZ_STEP_OK;
}

#define OCERZ_WQ_FLAG_BASE   (0x40000ull | 0x200000ull | 0x4000ull)
#define OCERZ_WQ_FLAG_WORKLOOP 0x400000ull
#define OCERZ_WQ_FLAG_KEVENT   0x80000ull

#define OCERZ_WQ_FLAG_REUSE    0x20000ull
#define OCERZ_WQ_FLAG_EVENT_MANAGER 0x100000ull

#define OCERZ_PTHREAD_PRIORITY_EVENT_MANAGER 0x02000000u
#define OCERZ_PTHREAD_TSD_SLOT_QOS ((pthread_key_t)4)

static int ocerz_hostwq_is_manager(void)
{
    uintptr_t pri = (uintptr_t)pthread_getspecific(OCERZ_PTHREAD_TSD_SLOT_QOS);
    return (pri & OCERZ_PTHREAD_PRIORITY_EVENT_MANAGER) != 0;
}

#define OCERZ_EVFILT_WORKLOOP (-17)

static int ocerz_spawn_workloop_worker(OcerzVM *vm, const OcerzCPU *cpu,
                                       uint64_t workloop_id, uint64_t changelist, int nchanges)
{
    if (nchanges > 16)
        nchanges = 16;
    int has_wl = 0;
    for (int i = 0; i < nchanges; i++)
        if ((int16_t)ocerz_ld(changelist + (uint64_t)i * OCERZ_KEVENT_QOS_S + 8, 2)
            == OCERZ_EVFILT_WORKLOOP) {
            has_wl = 1;
            break;
        }
    if (!has_wl)
        return -1;
    uint64_t cookie = ocerz_ld(OCERZ_PTHREAD_COOKIE, 8);
    uint64_t wqthread_start = __atomic_load_n(&g_wqthread_start, __ATOMIC_ACQUIRE);
    if (!wqthread_start)
        return -1;
    uint64_t region = ocerz_map_anywhere(0x200000, PROT_READ | PROT_WRITE);
    if (region == 0)
        return -1;
    uint64_t pth = region + 0x1f0000;
    uint64_t evbuf = pth + 0x8000;
    ocerz_st(evbuf - 8, 8, workloop_id);
    int nev = 0;
    uint64_t prio = 0;
    for (int i = 0; i < nchanges; i++) {
        uint64_t src = changelist + (uint64_t)i * OCERZ_KEVENT_QOS_S;
        if ((int16_t)ocerz_ld(src + 8, 2) != OCERZ_EVFILT_WORKLOOP)
            continue;
        uint64_t dst = evbuf + (uint64_t)nev * OCERZ_KEVENT_QOS_S;
        for (uint64_t off = 0; off < OCERZ_KEVENT_QOS_S; off += 8)
            ocerz_st(dst + off, 8, ocerz_ld(src + off, 8));
        uint16_t fl = (uint16_t)ocerz_ld(dst + 0x0a, 2);
        fl &= (uint16_t) ~(uint16_t)(0x0001u | 0x0004u);
        ocerz_st(dst + 0x0a, 2, fl);
        if (nev == 0)
            prio = (uint32_t)ocerz_ld(src + 0x0c, 4);
        nev++;
    }
    int nchanges_out = nev;
    __atomic_fetch_add(&g_wq_running, 1, __ATOMIC_SEQ_CST);
    ocerz_st(pth, 8, pth ^ cookie);
    ocerz_st(pth + 0xe0, 8, pth);
    OcerzCPU t = *cpu;
    t.terminated = 0;
    t.cpu_number = ocerz_next_cpu_number();
    t.rip = wqthread_start;
    for (int r = 0; r < 16; r++)
        t.gpr[r] = 0;
    uint32_t qosbits = (uint32_t)((prio >> 8) & 0x3fff);
    int qos_idx = qosbits ? (__builtin_ctz(qosbits) + 1) : 4;
    if (qos_idx < 1)
        qos_idx = 1;
    if (qos_idx > 6)
        qos_idx = 6;
    t.gpr[OCERZ_RSP] = pth - 0x100;
    t.gpr[OCERZ_RDI] = pth;
    t.gpr[OCERZ_RSI] = 0;
    t.gpr[OCERZ_RDX] = region + OCERZ_WQ_GUARD_SIZE;
    t.gpr[OCERZ_RCX] = evbuf;
    t.gpr[OCERZ_R8] = OCERZ_WQ_FLAG_BASE | OCERZ_WQ_FLAG_WORKLOOP | OCERZ_WQ_FLAG_KEVENT | (uint64_t)qos_idx;
    t.gpr[OCERZ_R9] = (uint64_t)nchanges_out;
    t.gs_base = pth + 0xe0;
    t.wq_workloop_id = workloop_id;
    t.sig_altstack_sp = 0;
    t.sig_altstack_size = 0;
    t.sig_mask = 0;
    t.sig_pending = 0;
    t.sig_stop_n = 0;
    t.sig_on_stack = 0;
    t.sig_last_fault = 0;
    t.sig_repeat = 0;
    if (ocerz_spawn_worker(vm, &t) != 0) {
        __atomic_fetch_sub(&g_wq_running, 1, __ATOMIC_SEQ_CST);
        return -1;
    }
    return 0;
}

typedef unsigned long ocerz_pthread_priority_t;
extern int _pthread_workqueue_init_with_workloop(
    void (*queue_func)(ocerz_pthread_priority_t),
    void (*kevent_func)(void **events, int *nevents),
    void (*workloop_func)(uint64_t *workloop_id, void **events, int *nevents),
    int offset, int flags);

static OcerzVM *g_hostwq_vm;

static __thread uint64_t g_hostwq_tl_region;

static __thread int g_hostwq_tl_fatal;
static pthread_key_t g_hostwq_exit_key;
static pthread_once_t g_hostwq_exit_once = PTHREAD_ONCE_INIT;

static void ocerz_hostwq_thread_exit(void *arg);

static void ocerz_hostwq_exit_key_init(void)
{
    pthread_key_create(&g_hostwq_exit_key, ocerz_hostwq_thread_exit);
}

static void ocerz_hostwq_mark_region(uint64_t region)
{
    pthread_once(&g_hostwq_exit_once, ocerz_hostwq_exit_key_init);
    pthread_setspecific(g_hostwq_exit_key, (void *)(uintptr_t)region);
}

static int ocerz_no_stackbounds(void)
{
    static int v = -1;
    if (v < 0) v = getenv("OCERZ_NO_STACKBOUNDS") ? 1 : 0;
    return v;
}

static void ocerz_shadow_scan(const char *tag, uint64_t id, uint64_t gaddr, uint64_t len)
{
    static int on = -1;
    if (on < 0) on = getenv("OCERZ_MACHLEAK") != NULL ? 1 : 0;
    if (!on || !ocerz_low_base || !gaddr)
        return;
    if (len > 0x2000)
        len = 0x2000;
    int hits = 0;
    for (uint64_t off = 0; off + 8 <= len && hits < 8; off += 4) {
        uint64_t v = ocerz_ld(gaddr + off, 8);
        if (v - ocerz_low_base < OCERZ_LOW_LIMIT) {
            fprintf(stderr,
                    "ocerz: SHADOWLEAK[%d] %s id=%llu off=%#llx addr=%#llx val=%#llx guest=%#llx\n",
                    (int)getpid(), tag, (unsigned long long)id,
                    (unsigned long long)off, (unsigned long long)(gaddr + off),
                    (unsigned long long)v,
                    (unsigned long long)(v - ocerz_low_base));
            hits++;
        }
    }
}

static void ocerz_release_received_ool(const mach_msg_descriptor_t *descriptor,
                                       uint8_t type, uint64_t address,
                                       uint64_t bytes, int keep_port_rights)
{
    if (!address || !bytes || ENV_SET("OCERZ_KEEP_RAW_OOL"))
        return;
    if (type == MACH_MSG_OOL_PORTS_DESCRIPTOR && !keep_port_rights) {
        struct {
            mach_msg_header_t header;
            mach_msg_body_t body;
            mach_msg_ool_ports_descriptor_t descriptor;
        } message;
        memset(&message, 0, sizeof message);
        message.header.msgh_bits = MACH_MSGH_BITS_COMPLEX;
        message.header.msgh_size = sizeof message;
        message.body.msgh_descriptor_count = 1;
        memcpy(&message.descriptor, descriptor,
               sizeof message.descriptor);
        mach_msg_destroy(&message.header);
        return;
    }
    mach_vm_deallocate(mach_task_self(), address, bytes);
}

static uint64_t ocerz_bridge_mach_msg(uint64_t hbuf, uint64_t sz)
{
    if (!hbuf || !sz || sz > 0x100000)
        return 0;

    uint64_t total = sz;
    if (!ENV_SET("OCERZ_NO_AUXTAIL")) {

        uint32_t aux[2] = { 0, 0 };
        memcpy(aux, (const void *)(uintptr_t)(hbuf + sz), sizeof aux);
        if (aux[0] >= 8 && aux[0] <= 0x4000 && (aux[0] & 7u) == 0 && aux[1] == 0)
            total = sz + aux[0];
    }
    uint64_t gbuf = ocerz_map_anywhere((total + 0x3fffull) & ~0x3fffull, PROT_READ | PROT_WRITE);
    if (!gbuf)
        return 0;
    unsigned char *g = (unsigned char *)ocerz_g2h(gbuf);
    memcpy(g, (const void *)(uintptr_t)hbuf, (size_t)total);
    static int g_mm_log = -1;
    if (g_mm_log < 0) g_mm_log = getenv("OCERZ_MACHMSG") ? 1 : 0;
    int mm_ool = 0, mm_oolfail = 0, mm_unhandled = 0;
    uint32_t bits;
    memcpy(&bits, g, 4);
    if (bits & 0x80000000u) {
        uint32_t dcnt;
        memcpy(&dcnt, g + 0x18, 4);
        uint64_t off = 0x1c;
        for (uint32_t d = 0; d < dcnt && off + 12 <= sz; d++) {
            uint8_t type = g[off + 11];
            if (type == 0) { off += 12; continue; }
            if (type == 4) { off += 16; continue; }
            if (type == 1 || type == 2 || type == 3) {
                if (off + 16 > sz)
                    break;
                uint64_t ool_addr;
                uint32_t ool_n;
                memcpy(&ool_addr, g + off, 8);
                memcpy(&ool_n, g + off + 12, 4);

                uint64_t bytes = (type == 2) ? (uint64_t)ool_n * 4u : ool_n;
                if (g_mm_log)
                    fprintf(stderr, "ocerz: BRIDGE-OOL type=%u ool_addr=%#llx bytes=%#llx\n",
                            type, (unsigned long long)ool_addr,
                            (unsigned long long)bytes);
                if (ool_addr && bytes) {
                    uint64_t ogb = bytes <= OCERZ_OOL_COPY_MAX
                        ? ocerz_map_anywhere((bytes + 0x3fffull) & ~0x3fffull,
                                            PROT_READ | PROT_WRITE)
                        : 0;
                    if (ogb) {
                        memcpy(ocerz_g2h(ogb), (const void *)(uintptr_t)ool_addr, (size_t)bytes);
                        memcpy(g + off, &ogb, 8);
                        mm_ool++;
                    } else {

                        uint64_t z = 0;
                        uint32_t z4 = 0;
                        memcpy(g + off, &z, 8);
                        memcpy(g + off + 12, &z4, 4);
                        mm_oolfail++;
                    }
                }
                off += 16;
                continue;
            }
            if (g_mm_log)
                fprintf(stderr, "ocerz: BRIDGE unknown desc type=%u off=%#llx dcnt=%u (walk aborts; rest un-relocated)\n",
                        type, (unsigned long long)off, dcnt);
            mm_unhandled = 1;
            break;
        }
    }
    if (g_mm_log) {
        uint32_t msgh_size = 0, msgh_id = 0, dcnt2 = 0;
        memcpy(&msgh_size, g + 4, 4);
        memcpy(&msgh_id, g + 0x14, 4);
        if (bits & 0x80000000u) memcpy(&dcnt2, g + 0x18, 4);
        fprintf(stderr, "ocerz: BRIDGE-MSG recv_sz=%#llx msgh_size=%#x bits=%#x id=%u dcnt=%u ool=%d oolfail=%d unhandled=%d%s\n",
                (unsigned long long)sz, msgh_size, bits, msgh_id, dcnt2,
                mm_ool, mm_oolfail, mm_unhandled,
                (msgh_size > sz ? " **MSGH_SIZE>RECV**" : ""));
    }
    ocerz_shadow_scan("bridge", (uint32_t)ocerz_ld(gbuf + 0x14, 4), gbuf, total);

    return gbuf;
}

static int ocerz_mach_err_interesting(uint64_t r)
{
    if ((r & 0xfffff000ull) == 0x10000000ull)
        return 1;
    if ((r & 0xfffff000ull) == 0x10004000ull)
        return r != 0x10004003ull && r != 0x10004004ull;
    return 0;
}

static uint64_t ocerz_guest_ns_to_host_ticks(uint64_t ns)
{
    static uint32_t numer, denom;
    if (!denom) {
        mach_timebase_info_data_t tb;
        if (mach_timebase_info(&tb) != KERN_SUCCESS || tb.numer == 0 || tb.denom == 0) {
            numer = denom = 1;
        } else {
            numer = tb.numer;
            denom = tb.denom;
        }
    }
    if (numer == denom || ns == 0)
        return ns;
    return (uint64_t)(((__uint128_t)ns * denom) / numer);
}

static uint64_t ocerz_host_ticks_to_guest_ns(uint64_t ticks)
{
    static uint32_t numer, denom;
    if (!denom) {
        mach_timebase_info_data_t tb;
        if (mach_timebase_info(&tb) != KERN_SUCCESS || tb.numer == 0 || tb.denom == 0) {
            numer = denom = 1;
        } else {
            numer = tb.numer;
            denom = tb.denom;
        }
    }
    if (numer == denom || ticks == 0)
        return ticks;
    return (uint64_t)(((__uint128_t)ticks * numer) / denom);
}

/* A time-constraint thread policy is in mach_absolute_time units.  The guest
   sees a 1/1 timebase, so it computes them in nanoseconds; for a Rosetta
   process the kernel converts them, for ocerz nothing did, and the kernel
   took nanoseconds for host ticks.  CoreAudio's I/O thread then asked for 41
   times its real computation time, was refused with KERN_INVALID_ARGUMENT,
   and every output unit and audio queue failed to start (89).  So period,
   computation and constraint of a thread_policy_set go out in host ticks, and
   a thread_policy_get reply for the same flavors comes back in nanoseconds.
   The request is put back if the send fails, because the guest's mach_msg
   retries an interrupted send with the same buffer.  OCERZ_NO_TC_XLATE=1
   sends the values as they are. */
#define TC_POLICY_FLAVOR(f) ((f) == 2 || (f) == 10)
struct tc_policy_save { uint64_t msg; uint32_t orig[3]; int n; };

static int tc_policy_xlate_off(void)
{
    static int off = -1;
    if (off < 0) off = getenv("OCERZ_NO_TC_XLATE") ? 1 : 0;
    return off;
}

static void tc_policy_send(uint64_t gmsg, uint32_t send_size, struct tc_policy_save *ts)
{
    ts->n = 0;
    if (!gmsg || tc_policy_xlate_off() || (uint32_t)ocerz_ld(gmsg + 0x14, 4) != 3617 ||
        ((uint32_t)ocerz_ld(gmsg, 4) & 0x80000000u))
        return;
    uint32_t msz = (uint32_t)ocerz_ld(gmsg + 4, 4);
    uint32_t flavor = (uint32_t)ocerz_ld(gmsg + 0x20, 4), cnt = (uint32_t)ocerz_ld(gmsg + 0x24, 4);
    if (msz < 0x28 + 12 || (send_size && send_size < msz) || !TC_POLICY_FLAVOR(flavor) ||
        cnt < 3 || cnt > 16 || 0x28 + cnt * 4 > msz)
        return;
    ts->msg = gmsg;
    for (int i = 0; i < 3; i++) {
        ts->orig[i] = (uint32_t)ocerz_ld(gmsg + 0x28 + 4 * i, 4);
        uint64_t t = ocerz_guest_ns_to_host_ticks(ts->orig[i]);
        ocerz_st(gmsg + 0x28 + 4 * i, 4, t > UINT32_MAX ? UINT32_MAX : t);
    }
    ts->n = 3;
    if (ENV_SET("OCERZ_POLICYLOG"))
        fprintf(stderr, "ocerz: TCPOLICY[%d] set flavor=%u ns %u/%u/%u -> ticks %u/%u/%u\n", (int)getpid(),
                flavor, ts->orig[0], ts->orig[1], ts->orig[2],
                (uint32_t)ocerz_ld(gmsg + 0x28, 4), (uint32_t)ocerz_ld(gmsg + 0x2c, 4),
                (uint32_t)ocerz_ld(gmsg + 0x30, 4));
}

static void tc_policy_send_done(const struct tc_policy_save *ts, uint64_t kr)
{
    if (!ts->n || (kr & 0xfffff000ull) != 0x10000000ull)
        return;
    for (int i = 0; i < 3; i++)
        ocerz_st(ts->msg + 0x28 + 4 * i, 4, ts->orig[i]);
}

static int tc_policy_get_request(uint64_t gmsg)
{
    return gmsg && !tc_policy_xlate_off() && (uint32_t)ocerz_ld(gmsg + 0x14, 4) == 3618 &&
           (uint32_t)ocerz_ld(gmsg + 4, 4) >= 0x2c &&
           TC_POLICY_FLAVOR((uint32_t)ocerz_ld(gmsg + 0x20, 4));
}

static void tc_policy_get_reply(uint64_t reply, uint32_t rcv_size)
{
    if (!reply || (uint32_t)ocerz_ld(reply + 0x14, 4) != 3718)
        return;
    uint32_t rsize = (uint32_t)ocerz_ld(reply + 4, 4);
    if (rcv_size && rsize > rcv_size)
        return;
    uint32_t cnt = (uint32_t)ocerz_ld(reply + 0x24, 4);
    if (rsize < 0x28 + 12 || ocerz_ld(reply + 0x20, 4) != 0 || cnt < 3 || cnt > 16 ||
        0x28 + cnt * 4 > rsize)
        return;
    for (int i = 0; i < 3; i++) {
        uint64_t ns = ocerz_host_ticks_to_guest_ns((uint32_t)ocerz_ld(reply + 0x28 + 4 * i, 4));
        ocerz_st(reply + 0x28 + 4 * i, 4, ns > UINT32_MAX ? UINT32_MAX : ns);
    }
}

/*
 * The commpage's time-of-day block at 0xd0, as the kernel keeps it: the tick (x86 mach_absolute_time, which is
 * nanoseconds here) at which the time was taken, its seconds and its fraction of a second in 2^-64 units, the
 * fraction one tick adds, and the ticks in a second.  x86 gettimeofday, time() and clock_gettime read it and make
 * the syscall only when it is empty or a second old (XNU's __commpage_gettimeofday), and the syscall is what fills
 * it.  ocerz's commpage never had it, so every one of them was a syscall: 215 ns against Rosetta's 18.  The tick
 * is cleared first and set last, which is the reader's retry check; one writer at a time.
 *
 * Three things keep it as close as Rosetta's (within a microsecond of the kernel's clock, never stepping back).
 * The tick and the time are read together, again while more than a microsecond passes between the two tick
 * readings: a preemption between them once put a block 31 us ahead, and the next one stepped back.  The fraction
 * a tick adds is measured against the clock between refreshes 0.2 s or more apart, as the kernel's is slewed,
 * not taken as one nanosecond's.  And a new block never starts behind where the old one had got to (within a
 * millisecond), and the syscall answers the new block's own time, so no reading comes out behind an earlier one.
 */
static uint64_t tod_block_ns(const uint64_t *q, uint64_t tick)
{
    uint64_t t0 = q[0];
    if (!t0 || tick < t0)
        return 0;
    __uint128_t f = (__uint128_t)q[2] + (__uint128_t)q[3] * (tick - t0);
    uint64_t sec = q[1] + (uint64_t)(f >> 64);
    return sec * 1000000000u + (uint64_t)(((__uint128_t)(uint64_t)f * 1000000000u) >> 64);
}

static uint64_t commpage_timeofday_refresh(uint64_t *tick_out)
{
    static int busy;
    static uint64_t prev_tick, prev_real, scale;
    const uint64_t nominal = (uint64_t)(((__uint128_t)1 << 64) / 1000000000u);
    if (!ocerz_commpage || OCERZ_ENV_ON("OCERZ_NO_COMMPAGE_TOD") || __atomic_test_and_set(&busy, __ATOMIC_ACQUIRE))
        return 0;
    uint64_t t1 = 0, t2 = 0, real = 0;
    for (int i = 0; i < 8; i++) {
        t1 = mach_absolute_time();
        real = clock_gettime_nsec_np(CLOCK_REALTIME);
        t2 = mach_absolute_time();
        if (ocerz_host_ticks_to_guest_ns(t2 - t1) <= 1000)
            break;
    }
    uint64_t tick = ocerz_host_ticks_to_guest_ns(t1 + (t2 - t1) / 2);
    if (!scale || !prev_tick || real < prev_real || tick < prev_tick) {
        scale = nominal;
        prev_tick = tick;
        prev_real = real;
    } else if (tick - prev_tick >= 200000000u) {
        __uint128_t sc = ((__uint128_t)(real - prev_real) << 64) / ((__uint128_t)(tick - prev_tick) * 1000000000u);
        scale = sc > nominal - nominal / 2000 && sc < nominal + nominal / 2000 ? (uint64_t)sc : nominal;
        prev_tick = tick;
        prev_real = real;
    }
    uint64_t *q = (uint64_t *)(void *)(ocerz_commpage + 0xd0);
    uint64_t now = real, old = tod_block_ns(q, tick);
    if (old > now && old - now < 1000000u)
        now = old;
    __atomic_store_n(&q[0], 0, __ATOMIC_RELEASE);
    __atomic_store_n(&q[1], now / 1000000000u, __ATOMIC_RELAXED);
    __atomic_store_n(&q[2], (uint64_t)(((__uint128_t)(now % 1000000000u) << 64) / 1000000000u), __ATOMIC_RELAXED);
    __atomic_store_n(&q[3], scale, __ATOMIC_RELAXED);
    __atomic_store_n(&q[4], 1000000000u, __ATOMIC_RELAXED);
    __atomic_store_n(&q[0], tick, __ATOMIC_RELEASE);
    __atomic_clear(&busy, __ATOMIC_RELEASE);
    *tick_out = tick;
    return now;
}

static int sys_gettimeofday(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    uint64_t fa[8];
    memcpy(fa, a, sizeof fa);
    for (int i = 0; i < 3; i++)
        if (fa[i])
            fa[i] = (uint64_t)(uintptr_t)ocerz_g2h(fa[i]);
    uint64_t ret2 = 0;
    int err = 0;
    uint64_t r = ocerz_host_syscall(116, fa, &ret2, &err);
    if (err) {
        ret_err(cpu, r);
        return OCERZ_STEP_OK;
    }
    uint64_t tick = 0, now = commpage_timeofday_refresh(&tick);
    if (now) {
        if (a[0]) {
            ocerz_st(a[0], 8, now / 1000000000u);
            ocerz_st(a[0] + 8, 4, (now % 1000000000u) / 1000u);
        }
        if (a[2])
            ocerz_st(a[2], 8, tick);
    } else if (a[2]) {
        ocerz_st(a[2], 8, ocerz_host_ticks_to_guest_ns(ocerz_ld(a[2], 8)));
    }
    ret_ok(cpu, r);
    return OCERZ_STEP_OK;
}

static void ocerz_kev_timer_to_host(void *hev, int nev)
{
    if (!hev || nev <= 0)
        return;
    for (int i = 0; i < nev; i++) {
        unsigned char *e = (unsigned char *)hev + (size_t)i * OCERZ_KEVENT_QOS_S;
        int16_t filt;
        uint32_t fflags;
        memcpy(&filt, e + 0x08, 2);
        if (filt != OCERZ_EVFILT_TIMER)
            continue;
        memcpy(&fflags, e + 0x18, 4);
        if (!(fflags & OCERZ_NOTE_MACHTIME))
            continue;
        uint64_t v;
        memcpy(&v, e + 0x20, 8);
        v = ocerz_guest_ns_to_host_ticks(v);
        memcpy(e + 0x20, &v, 8);
        if (fflags & OCERZ_NOTE_LEEWAY) {
            memcpy(&v, e + 0x30, 8);
            v = ocerz_guest_ns_to_host_ticks(v);
            memcpy(e + 0x30, &v, 8);
        }
    }
}

static void ocerz_log_mach_send_err(int trap, uint64_t kr, const uint64_t *a, uint64_t gmsg,
                                    const OcerzCPU *cpu)
{
    static int slog = -1;
    if (slog < 0) slog = getenv("OCERZ_MACHMSG") ? 1 : 0;
    if (!slog) return;

    uint32_t rbits = (uint32_t)(a[2] & 0xffffffffu);
    uint32_t rsize = (uint32_t)(a[2] >> 32);
    uint32_t rdcnt = (uint32_t)(a[5] & 0xffffffffu);
    int complex = (trap == 47) ? ((rbits & 0x80000000u) != 0)
                               : (((uint32_t)ocerz_ld(gmsg, 4) & 0x80000000u) != 0);
    uint32_t dc = complex ? ((trap == 47) ? rdcnt : (uint32_t)ocerz_ld(gmsg + 0x18, 4)) : 0;
    fprintf(stderr,
            "ocerz: MACH-SEND-ERR(t%d)[%d] kr=%#llx opt=%#llx REG{bits=%#x size=%#x ports=%#llx dcnt=%u} BUF{bits=%#x size=%#x} complex=%d",
            trap, (int)getpid(), (unsigned long long)kr, (unsigned long long)a[1],
            rbits, rsize, (unsigned long long)a[3], rdcnt,
            (uint32_t)ocerz_ld(gmsg, 4), (uint32_t)ocerz_ld(gmsg + 4, 4), complex);
    if (dc > 8) dc = 8;
    for (uint32_t di = 0; di < dc; di++) {
        uint64_t doff = gmsg + 0x1c + (uint64_t)di * 16;
        uint64_t da = ocerz_ld(doff, 8);
        uint8_t dt = (uint8_t)ocerz_ld(doff + 11, 1);
        fprintf(stderr, " d%u{addr=%#llx type=%u committed=%d low=%d}", di,
                (unsigned long long)da, dt, ocerz_addr_committed(da), da < OCERZ_LOW_LIMIT);
    }
    fprintf(stderr, " buf:");
    for (int k = 0; k < 0x30; k += 8)
        fprintf(stderr, " %016llx", (unsigned long long)ocerz_ld(gmsg + (uint64_t)k, 8));
    mach_port_t dest = (trap == 47) ? (mach_port_t)a[3]
                                    : (mach_port_t)ocerz_ld(gmsg + 8, 4);
    mach_port_type_t pt = 0;
    kern_return_t pkr = mach_port_type(mach_task_self(), dest, &pt);
    fprintf(stderr, " dest=%#x type_kr=%d type=%#x rip=%#llx ret0=%#llx bt:", dest, pkr, pt,
            (unsigned long long)cpu->rip,
            (unsigned long long)ocerz_ld(cpu->gpr[OCERZ_RSP], 8));
    uint64_t fp = cpu->gpr[OCERZ_RBP];
    for (int d = 0; d < 6 && fp > 0x1000; d++) {
        fprintf(stderr, " %#llx", (unsigned long long)ocerz_ld(fp + 8, 8));
        uint64_t nf = ocerz_ld(fp, 8);
        if (nf <= fp)
            break;
        fp = nf;
    }
    fprintf(stderr, "\n");
}

struct ocerz_ool_save { uint64_t off; uint64_t orig; };

static int g_sendxlate_off = -1;

static __thread struct {
    int armed;
    uint64_t head_lo, head_n;
    uint64_t tail_lo, tail_n;
    uint8_t *head, *tail;
} g_vmmap_pad;

static uint8_t *vmmap_pad_take(uint64_t lo, uint64_t n)
{
    if (!n)
        return NULL;
    uint8_t *b = (uint8_t *)malloc((size_t)n);
    if (!b)
        return NULL;
    for (uint64_t i = 0; i < n;) {
        uint64_t a = lo + i;
        uint64_t c = OCERZ_GUEST_PAGE_SIZE - (a & (OCERZ_GUEST_PAGE_SIZE - 1));
        if (c > n - i)
            c = n - i;
        if (!ocerz_addr_readable(a) &&
            !(ocerz_cache_region((uintptr_t)a) && ocerz_cache_region((uintptr_t)(a + c - 1)))) {
            free(b);
            return NULL;
        }
        memcpy(b + i, ocerz_g2h(a), (size_t)c);
        i += c;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return b;
}

static void vmmap_pad_save(uint64_t gmsg, uint32_t send_size)
{
    g_vmmap_pad.armed = 0;
    if (send_size && send_size < 0x4c)
        return;
    uint32_t flags = (uint32_t)ocerz_ld(gmsg + 0x48, 4);
    if ((flags & 0x1u) || !(flags & 0x4000u))
        return;
    uint64_t addr = ocerz_ld(gmsg + 0x30, 8);
    uint64_t size = ocerz_ld(gmsg + 0x38, 8);
    if (!addr || !size || size > (1ull << 30))
        return;
    const uint64_t hp = OCERZ_HOST_PAGE_SIZE;
    uint64_t lo = addr & ~(hp - 1);
    uint64_t hi = (addr + size + hp - 1) & ~(hp - 1);
    if (lo == addr && hi == addr + size)
        return;
    g_vmmap_pad.head_lo = lo;
    g_vmmap_pad.head_n  = addr - lo;
    g_vmmap_pad.tail_lo = addr + size;
    g_vmmap_pad.tail_n  = hi - (addr + size);
    g_vmmap_pad.head = vmmap_pad_take(g_vmmap_pad.head_lo, g_vmmap_pad.head_n);
    g_vmmap_pad.tail = vmmap_pad_take(g_vmmap_pad.tail_lo, g_vmmap_pad.tail_n);
    g_vmmap_pad.armed = (g_vmmap_pad.head || g_vmmap_pad.tail);
    if (g_vmmap_pad.armed && ENV_SET("OCERZ_VMMAPLOG"))
        fprintf(stderr, "ocerz: VMMAP-PAD save addr=%#llx size=%#llx head=%#llx+%#llx tail=%#llx+%#llx\n",
                (unsigned long long)addr, (unsigned long long)size,
                (unsigned long long)g_vmmap_pad.head_lo, (unsigned long long)g_vmmap_pad.head_n,
                (unsigned long long)g_vmmap_pad.tail_lo, (unsigned long long)g_vmmap_pad.tail_n);
}

static void vmmap_pad_restore(void)
{
    if (!g_vmmap_pad.armed)
        return;
    g_vmmap_pad.armed = 0;
    if (g_vmmap_pad.head) {
        for (uint64_t i = 0; i < g_vmmap_pad.head_n; i++)
            ocerz_st(g_vmmap_pad.head_lo + i, 1, g_vmmap_pad.head[i]);
        free(g_vmmap_pad.head);
        g_vmmap_pad.head = NULL;
    }
    if (g_vmmap_pad.tail) {
        for (uint64_t i = 0; i < g_vmmap_pad.tail_n; i++)
            ocerz_st(g_vmmap_pad.tail_lo + i, 1, g_vmmap_pad.tail[i]);
        free(g_vmmap_pad.tail);
        g_vmmap_pad.tail = NULL;
    }
}

static uint64_t peer_g2h(uint64_t ga)
{
    static int init;
    static uint64_t low, top;
    if (!init) {
        const char *l = getenv("OCERZ_LOWBASE"), *t = getenv("OCERZ_TOPBASE");
        low = l ? strtoull(l, NULL, 0) : 0;
        top = t ? strtoull(t, NULL, 0) : 0;
        init = 1;
    }
    if (low && ga < OCERZ_LOW_LIMIT)
        return ga + low;
    if (top && ga - OCERZ_TOP_LO < OCERZ_TOP_HI - OCERZ_TOP_LO)
        return ga - OCERZ_TOP_LO + top;
    return ga;
}

static void xlate_task_vm_request(uint64_t gmsg, uint32_t send_size, uint32_t msg_id)
{
    static int off = -1;
    if (off < 0)
        off = getenv("OCERZ_NO_PEER_VM") ? 1 : 0;
    if (off)
        return;
    uint64_t aoff = msg_id == 4806 ? 0x34 : 0x20;
    uint32_t need = msg_id == 4806 ? 0x40 : msg_id == 4808 ? 0x38 : 0x30;
    if (send_size && send_size < need)
        return;
    int self = (uint32_t)ocerz_ld(gmsg + 8, 4) == (uint32_t)mach_task_self();
    uint64_t ga = ocerz_ld(gmsg + aoff, 8);
    uint64_t ha = self ? (uint64_t)(uintptr_t)ocerz_g2h(ga) : peer_g2h(ga);
    if (ha != ga)
        ocerz_st(gmsg + aoff, 8, ha);
    if (msg_id == 4808) {
        uint64_t local = ocerz_ld(gmsg + 0x30, 8);
        uint64_t hl = (uint64_t)(uintptr_t)ocerz_g2h(local);
        if (hl != local)
            ocerz_st(gmsg + 0x30, 8, hl);
    }
}

static int xlate_gpu_nocopy_buffer(uint64_t gmsg, uint32_t send_size, struct ocerz_ool_save *saved)
{
    static int off = -1;
    if (off < 0)
        off = getenv("OCERZ_NO_GPU_NOCOPY_XLATE") ? 1 : 0;
    if (off)
        return 0;
    if ((uint32_t)ocerz_ld(gmsg + 0x20, 4) != 9 || (uint32_t)ocerz_ld(gmsg + 0x24, 4) != 0)
        return 0;
    const uint64_t ib = gmsg + 0x2c;
    if ((uint32_t)ocerz_ld(gmsg + 0x28, 4) != 104 || (send_size && 0x2c + 104 > send_size))
        return 0;
    uint64_t a0 = ocerz_ld(ib + 0x38, 8), a1 = ocerz_ld(ib + 0x40, 8), len = ocerz_ld(ib + 0x48, 8);
    if (a0 == 0 || a0 != a1 || a0 >= OCERZ_LOW_LIMIT || len == 0 || len > OCERZ_LOW_LIMIT - a0)
        return 0;
    uint64_t ha = (uint64_t)(uintptr_t)ocerz_g2h(a0);
    if (ha == a0 || !ocerz_addr_readable(a0) || !ocerz_addr_readable(a0 + len - 1))
        return 0;
    for (int k = 0; k < 2; k++) {
        saved[k].off = 0x2c + 0x38 + 8u * (unsigned)k;
        saved[k].orig = a0;
        ocerz_st(gmsg + saved[k].off, 8, ha);
    }
    if (ENV_SET("OCERZ_MIGTRACE"))
        fprintf(stderr, "ocerz: GPU-NOCOPY[%d] buffer %#llx+%#llx -> host %#llx\n", (int)getpid(),
                (unsigned long long)a0, (unsigned long long)len, (unsigned long long)ha);
    return 2;
}

static int ocerz_send_xlate_descriptors(uint64_t gmsg, uint32_t send_size,
                                        struct ocerz_ool_save *saved, int max_saved)
{
    if (g_sendxlate_off < 0)
        g_sendxlate_off = getenv("OCERZ_NO_SENDXLATE") ? 1 : 0;
    if (g_sendxlate_off || gmsg == 0)
        return 0;
    uint32_t bits = (uint32_t)ocerz_ld(gmsg, 4);
    uint32_t msg_id = (uint32_t)ocerz_ld(gmsg + 0x14, 4);
    int n = 0;
    if ((msg_id == 2888 || msg_id == 2889) && n < max_saved) {
        uint32_t msz = (uint32_t)ocerz_ld(gmsg + 4, 4);
        if (msz >= 0x30 && (!send_size || msz <= send_size)) {
            uint64_t poff = msz - 0x10;
            uint64_t ga = ocerz_ld(gmsg + poff, 8);
            if (ga) {
                uint64_t ha = (uint64_t)(uintptr_t)ocerz_g2h(ga);
                if (ha != ga) {
                    saved[n].off = poff;
                    saved[n].orig = ga;
                    n++;
                    ocerz_st(gmsg + poff, 8, ha);
                }
            }
        }
    }
    if ((msg_id == 2865 || msg_id == 2866) && n + 2 <= max_saved) {
        uint32_t msz = (uint32_t)ocerz_ld(gmsg + 4, 4);
        if (msz >= 0x28 + 0x28 && (!send_size || msz <= send_size)) {
            const uint64_t offs[2] = { msz - 0x28, msz - 0x10 };
            for (int k = 0; k < 2; k++) {
                uint64_t ga = ocerz_ld(gmsg + offs[k], 8);
                if (!ga) continue;
                uint64_t ha = (uint64_t)(uintptr_t)ocerz_g2h(ga);
                if (ha != ga) {
                    saved[n].off = offs[k];
                    saved[n].orig = ga;
                    n++;
                    ocerz_st(gmsg + offs[k], 8, ha);
                }
            }
        }
    }
    if (msg_id == 2865 && ocerz_low_base && !(bits & 0x80000000u) && n + 2 <= max_saved)
        n += xlate_gpu_nocopy_buffer(gmsg, send_size, saved + n);
    if (msg_id == 4802 || msg_id == 4804 || msg_id == 4806 || msg_id == 4808 || msg_id == 4809)
        xlate_task_vm_request(gmsg, send_size, msg_id);
    if (msg_id == 4811) {
        if ((!send_size || send_size >= 0x4c) && ENV_SET("OCERZ_VMMAPLOG"))
            fprintf(stderr, "ocerz: VMMAP-REQ addr=%#llx size=%#llx mask=%#llx flags=%#x\n",
                    (unsigned long long)ocerz_ld(gmsg + 0x30, 8),
                    (unsigned long long)ocerz_ld(gmsg + 0x38, 8),
                    (unsigned long long)ocerz_ld(gmsg + 0x40, 8),
                    (unsigned)ocerz_ld(gmsg + 0x48, 4));
        vmmap_pad_save(gmsg, send_size);
    }
    if (msg_id == 4811 && ocerz_low_base && (bits & 0x80000000u) &&
        (!send_size || send_size >= 0x4c) && !ENV_SET("OCERZ_NO_VMMAP_STEER")) {
        uint32_t flags = (uint32_t)ocerz_ld(gmsg + 0x48, 4);
        uint64_t size = ocerz_ld(gmsg + 0x38, 8);
        uint64_t mask = ocerz_ld(gmsg + 0x40, 8);
        if ((flags & 0x1u) && size != 0 && size < (1ull << 32) && mask < (1ull << 30)) {
            uint64_t align = mask ? mask + 1 : 0x4000;
            if (align < 0x4000) align = 0x4000;
            uint64_t rsz = (size + 0x3fffull) & ~0x3fffull;
            uint64_t g = ocerz_map_anywhere_aligned(rsz, PROT_READ | PROT_WRITE, align);
            if (g && g >= OCERZ_LOW_LIMIT && g < OCERZ_TOP_LO &&
                (uint64_t)(uintptr_t)ocerz_g2h(g) == g) {
                ocerz_st(gmsg + 0x30, 8, g);
                ocerz_st(gmsg + 0x48, 4, (flags & ~0x1u) | 0x4000u);
                if (ENV_SET("OCERZ_MIGTRACE"))
                    fprintf(stderr, "ocerz: VMMAP-STEER[%d] size=%#llx mask=%#llx -> guest identity %#llx\n",
                            (int)getpid(), (unsigned long long)size, (unsigned long long)mask,
                            (unsigned long long)g);
            }
        }
    }
    if ((msg_id == 4815 || msg_id == 4816) &&
        (!send_size || send_size >= 0x28) && n < max_saved) {
        uint64_t ga = ocerz_ld(gmsg + 0x20, 8);
        uint64_t ha = ocerz_low_base ? ocerz_low_base
                                     : (uint64_t)(uintptr_t)ocerz_g2h(ga);
        if (ha != ga) {
            saved[n].off = 0x20;
            saved[n].orig = ga;
            n++;
            ocerz_st(gmsg + 0x20, 8, ha);
        }
    }
    if (!(bits & 0x80000000u))
        return n;
    uint32_t dcnt = (uint32_t)ocerz_ld(gmsg + 0x18, 4);
    if (dcnt == 0 || dcnt > 4096)
        return n;
    uint64_t off = 0x1c;
    for (uint32_t d = 0; d < dcnt; d++) {
        if (send_size && off + 12 > send_size)
            break;
        uint8_t type = (uint8_t)ocerz_ld(gmsg + off + 11, 1);
        if (type == 0) { off += 12; continue; }
        if (type == 1 || type == 2 || type == 3) {
            if (send_size && off + 16 > send_size)
                break;
            uint64_t ga = ocerz_ld(gmsg + off, 8);
            if (ga != 0) {
                uint64_t ha = (uint64_t)(uintptr_t)ocerz_g2h(ga);
                if (ha != ga && n < max_saved) {
                    saved[n].off = off;
                    saved[n].orig = ga;
                    n++;
                    ocerz_st(gmsg + off, 8, ha);
                }
            }
            off += 16;
            continue;
        }
        if (type == 4) { off += 16; continue; }
        break;
    }
    return n;
}

static void ocerz_send_restore_descriptors(uint64_t gmsg, const struct ocerz_ool_save *saved, int n)
{
    for (int i = 0; i < n; i++) {
        uint64_t ha = (uint64_t)(uintptr_t)ocerz_g2h(saved[i].orig);
        if (ocerz_ld(gmsg + saved[i].off, 8) == ha)
            ocerz_st(gmsg + saved[i].off, 8, saved[i].orig);
    }
}

static void ocerz_reply_xlate_vm_region(uint64_t reply_buf, uint32_t recv_size,
                                        uint64_t req_addr)
{
    if (!reply_buf)
        return;
    uint32_t bits = (uint32_t)ocerz_ld(reply_buf, 4);
    uint32_t size = (uint32_t)ocerz_ld(reply_buf + 4, 4);
    if (recv_size && size > recv_size)
        size = recv_size;
    uint32_t reply_id = (uint32_t)ocerz_ld(reply_buf + 0x14, 4);
    uint64_t address_off;
    if (reply_id == 4915) {
        if ((bits & 0x80000000u) || size < 0x2c ||
            (uint32_t)ocerz_ld(reply_buf + 0x20, 4) != OCERZ_MACH_KERN_SUCCESS)
            return;
        address_off = 0x24;
    } else if (reply_id == 4916) {
        if (!(bits & 0x80000000u) || size < 0x38)
            return;
        address_off = 0x30;
    } else {
        return;
    }

    if (req_addr != (uint64_t)-1) {
        uint64_t ga = req_addr, gsz = 0;
        unsigned prot = 0, maxprot = 0;
        ocerz_guest_vm_region(&ga, &gsz, &prot, &maxprot);
        if (!ocerz_low_base && !prot && !maxprot)
            goto host_reply;
        ocerz_st(reply_buf + address_off, 8, ga);
        ocerz_st(reply_buf + address_off + 8, 8, gsz);
        if (reply_id == 4915 && size >= 0x44) {
            ocerz_st(reply_buf + 0x34, 4, 0);
            ocerz_st(reply_buf + 0x3c, 4, prot);
            ocerz_st(reply_buf + 0x40, 4, maxprot);
        } else if (reply_id == 4916 && size >= 0x4c) {
            ocerz_st(reply_buf + 0x44, 4, prot);
            ocerz_st(reply_buf + 0x48, 4, maxprot);
        }
        return;
    }

host_reply:;
    uint64_t haddr = ocerz_ld(reply_buf + address_off, 8);
    if (ocerz_host_in_guest_space((const void *)(uintptr_t)haddr))
        ocerz_st(reply_buf + address_off, 8,
                 ocerz_h2g((const void *)(uintptr_t)haddr));
}

static int ocerz_send_xlate_vector(uint64_t gvec, uint32_t count, int sending, int receiving,
                                   struct ocerz_ool_save *saved, int max_saved)
{
    if (g_sendxlate_off < 0)
        g_sendxlate_off = getenv("OCERZ_NO_SENDXLATE") ? 1 : 0;
    if (g_sendxlate_off || gvec == 0 || count == 0 || count > 64)
        return 0;
    static int vlog = -1;
    if (vlog < 0) vlog = getenv("OCERZ_MACHMSG") ? 1 : 0;
    uint64_t seg0 = ocerz_ld(gvec, 8);
    uint32_t seg0_size = (uint32_t)ocerz_ld(gvec + 0x10, 4);
    int n = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t e = gvec + (uint64_t)i * 24;
        if (vlog && i < 4)
            fprintf(stderr, "ocerz: VEC[%u] data=%#llx rcv_addr=%#llx ssize=%#x rsize=%#x\n", i,
                    (unsigned long long)ocerz_ld(e, 8), (unsigned long long)ocerz_ld(e + 8, 8),
                    (uint32_t)ocerz_ld(e + 0x10, 4), (uint32_t)ocerz_ld(e + 0x14, 4));

        for (int f = 0; f < 16; f += 8) {
            uint64_t rcv_addr = ocerz_ld(e + 8, 8);
            if (f == 0
                    ? (!sending && !(receiving && rcv_addr == 0))
                    : !receiving)
                continue;
            uint64_t ga = ocerz_ld(e + f, 8);
            if (ga == 0)
                continue;
            uint64_t ha = (uint64_t)(uintptr_t)ocerz_g2h(ga);
            if (ha != ga && n < max_saved) {
                saved[n].off = (e + (uint64_t)f) - gvec;
                saved[n].orig = ga;
                n++;
                ocerz_st(e + f, 8, ha);
            }
        }
    }

    if (sending && seg0 != 0 && ocerz_addr_committed(seg0) == 1) {
        struct ocerz_ool_save segsv[32];
        int segn = ocerz_send_xlate_descriptors(seg0, seg0_size, segsv, 32);
        for (int j = 0; j < segn && n < max_saved; j++) {
            saved[n].off = (seg0 + segsv[j].off) - gvec;
            saved[n].orig = segsv[j].orig;
            n++;
        }
    }
    return n;
}

static void ocerz_hostwq_bridge(uint64_t extra_r8, uint64_t workloop_id, const void *hev, int nev)
{
    OcerzVM *vm = g_hostwq_vm;
    if (!vm || nev <= 0 || !hev)
        return;
    uint64_t wqthread_start = __atomic_load_n(&g_wqthread_start, __ATOMIC_ACQUIRE);
    if (!wqthread_start)
        return;
    if (nev > OCERZ_WQ_KEVENT_LIST_LEN)
        nev = OCERZ_WQ_KEVENT_LIST_LEN;
    uint64_t cookie = ocerz_ld(OCERZ_PTHREAD_COOKIE, 8);

    uint64_t region = g_hostwq_tl_region;
    if (region == 0) {
        region = ocerz_map_anywhere(0x200000, PROT_READ | PROT_WRITE);
        if (region == 0)
            return;
        g_hostwq_tl_region = region;
        ocerz_hostwq_mark_region(region);
    }
    uint64_t pth = region + 0x1f0000;
    uint64_t evbuf = pth + 0x8000;
    ocerz_st(evbuf - 8, 8, workloop_id);

    if (nev > 1 && OCERZ_ENV_ON("OCERZ_NEVLOG")) {
        fprintf(stderr, "ocerz: HOSTWQ-NEV nev=%d filters=", nev);
        for (int i = 0; i < nev; i++)
            fprintf(stderr, "%s%d", i ? "," : "",
                    (int)(int16_t)ocerz_ld(evbuf + (uint64_t)i * OCERZ_KEVENT_QOS_S + 8, 2));
        fprintf(stderr, "\n");
    }

    for (int i = 0; i < nev; i++)
        memcpy(ocerz_g2h(evbuf + (uint64_t)i * OCERZ_KEVENT_QOS_S),
               (const char *)hev + (size_t)i * OCERZ_KEVENT_QOS_S,
               (size_t)OCERZ_KEVENT_QOS_S);
    if (ENV_SET("OCERZ_WSIG"))
        for (int i = 0; i < nev; i++) {
            const unsigned char *e = (const unsigned char *)hev + (size_t)i * OCERZ_KEVENT_QOS_S;
            uint64_t ident, udata, data, ext0, ext1; int16_t filt; uint16_t fl;
            memcpy(&ident, e + 0x00, 8); memcpy(&filt, e + 0x08, 2);
            memcpy(&fl, e + 0x0a, 2); memcpy(&udata, e + 0x10, 8);
            memcpy(&data, e + 0x20, 8); memcpy(&ext0, e + 0x28, 8); memcpy(&ext1, e + 0x30, 8);
            fprintf(stderr,
                    "ocerz: HOSTWQ-EV[%d] filt=%d flags=%#x ident=%#llx udata=%#llx data=%#llx ext0=%#llx ext1=%#llx\n",
                    i, filt, fl, (unsigned long long)ident, (unsigned long long)udata,
                    (unsigned long long)data, (unsigned long long)ext0, (unsigned long long)ext1);
        }

    if (!ENV_SET("OCERZ_NO_MACHBRIDGE"))
        for (int i = 0; i < nev; i++) {
            uint64_t dst = evbuf + (uint64_t)i * OCERZ_KEVENT_QOS_S;
            if ((int16_t)ocerz_ld(dst + 0x08, 2) != -8) continue;
            uint64_t hbuf = ocerz_ld(dst + 0x28, 8);
            uint64_t sz = ocerz_ld(dst + 0x30, 8);
            uint64_t gbuf = ocerz_bridge_mach_msg(hbuf, sz);
            if (gbuf)
                ocerz_st(dst + 0x28, 8, gbuf);
            else if (hbuf)
                ocerz_st(dst + 0x28, 8, 0);

            if (gbuf && ENV_SET("OCERZ_WSIG"))
                fprintf(stderr, "ocerz: MACHBRIDGE ev[%d] hbuf=%#llx sz=%#llx -> gbuf=%#llx%s\n",
                        i, (unsigned long long)hbuf, (unsigned long long)sz,
                        (unsigned long long)gbuf,
                        (*(volatile uint32_t *)(uintptr_t)hbuf & 0x80000000u) ? " COMPLEX" : "");
        }
    ocerz_shadow_scan("wqev", (uint64_t)nev, evbuf,
                      (uint64_t)nev * OCERZ_KEVENT_QOS_S);
    mach_port_t kp = mach_thread_self();

    if (g_hostwq_tl_fatal || !ENV_SET("OCERZ_NO_DDIRESET")) {
        ocerz_st(pth + 0x1c8, 8, 0);
        ocerz_st(pth + 0x1b8, 8, 0);
        g_hostwq_tl_fatal = 0;
    }
    int registered = ocerz_ld(pth + 0xd8, 8) != 0;
    if (!registered) {
        ocerz_st(pth, 8, pth ^ cookie);
        ocerz_st(pth + 0xe0, 8, pth);
    }
    ocerz_st(pth + 0xf8, 4, (uint64_t)(uint32_t)kp);

    if (!ocerz_no_stackbounds()) {
        ocerz_st(pth + 0xb0, 8, pth);
        ocerz_st(pth + 0xb8, 8, region + OCERZ_WQ_GUARD_SIZE);
    }
    OcerzCPU t;
    memset(&t, 0, sizeof t);
    t.vm = vm;
    t.mxcsr = 0x1f80;
    t.fcw = 0x037f;
    t.cpu_number = ocerz_next_cpu_number();
    t.rip = wqthread_start;
    t.gpr[OCERZ_RSP] = pth - 0x100;
    t.gpr[OCERZ_RDI] = pth;
    t.gpr[OCERZ_RSI] = kp;
    t.gpr[OCERZ_RDX] = region + OCERZ_WQ_GUARD_SIZE;
    t.gpr[OCERZ_RCX] = evbuf;
    uint64_t mgr = ocerz_hostwq_is_manager() && !ENV_SET("OCERZ_NO_MGRFLAG")
                 ? OCERZ_WQ_FLAG_EVENT_MANAGER : 0;
    t.gpr[OCERZ_R8] = OCERZ_WQ_FLAG_BASE | extra_r8 | mgr | (mgr ? 0 : 4u)
                    | (registered ? OCERZ_WQ_FLAG_REUSE : 0);
    if (mgr && ENV_SET("OCERZ_ULOCKLOG"))
        fprintf(stderr, "ocerz: WQ-MANAGER delivery nev=%d guest_tsd_qos=%#llx\n", nev,
                (unsigned long long)ocerz_ld(pth + 0xe0 + 4 * 8, 8));
    t.gpr[OCERZ_R9] = (uint64_t)nev;
    t.gs_base = pth + 0xe0;
    if (ENV_SET("OCERZ_GSTRACE"))
        fprintf(stderr, "ocerz: HOSTWQ worker enter region=%#llx pth=%#llx gs=%#llx rsp=%#llx nev=%d\n",
                (unsigned long long)region, (unsigned long long)pth,
                (unsigned long long)t.gs_base, (unsigned long long)t.gpr[OCERZ_RSP], nev);
    ocerz_init_gate_wait();
    int flt0 = nev > 0 ? (int)(int16_t)ocerz_ld(evbuf + 0x08, 2) : 0;
    uint64_t ident0 = nev > 0 ? ocerz_ld(evbuf + 0x00, 8) : 0;
    if (ENV_SET("OCERZ_ULOCKLOG"))
        fprintf(stderr, "ocerz: WQ-ENTER cpu#%u kport=%#x nev=%d flt0=%d ident0=%#llx\n",
                t.cpu_number, (unsigned)kp, nev, flt0, (unsigned long long)ident0);
    int dqdump = ENV_SET("OCERZ_DQDUMP");
    if (dqdump)
        wl_dqdump("ENTER", workloop_id, t.cpu_number, (unsigned)kp);
    int wrc = ocerz_vm_run_cpu(vm, &t);
    if (dqdump)
        wl_dqdump(wrc == 125 ? "FATAL" : "EXIT", workloop_id, t.cpu_number, (unsigned)kp);

    if (wrc == 125) {

        g_hostwq_tl_fatal = 1;
        uint64_t gs = t.gs_base;
        uint64_t ddi = ocerz_ld(gs + 0xe8, 8) & ~2ull;
        uint64_t sdq = ddi ? ocerz_ld(ddi + 8, 8) : 0;
        fprintf(stderr,
                "ocerz: WQ-FATAL cpu#%u kport=%#x wlid=%#llx rsp_base=%#llx | "
                "wlh(gs:0xd8)=%#llx ddi(gs:0xe8)=%#llx tid(gs:0x18)=%#llx "
                "stashed_dq=%#llx dq_state=%#llx\n",
                t.cpu_number, (unsigned)kp, (unsigned long long)workloop_id,
                (unsigned long long)(pth - 0x100),
                (unsigned long long)ocerz_ld(gs + 0xd8, 8),
                (unsigned long long)ddi, (unsigned long long)ocerz_ld(gs + 0x18, 8),
                (unsigned long long)sdq,
                (unsigned long long)(sdq ? ocerz_ld(sdq + 0x38, 8) : 0));
    }
    if (ENV_SET("OCERZ_ULOCKLOG"))
        fprintf(stderr, "ocerz: WQ-EXIT  cpu#%u kport=%#x rc=%d\n", t.cpu_number, (unsigned)kp, wrc);
    if (ENV_SET("OCERZ_WQHIST") && wrc == 125) {
        uint64_t rh[32]; unsigned rn = ocerz_vm_riphist(rh, 32);
        fprintf(stderr, "ocerz: WQ-HIST cpu#%u flt0=%d ident0=%#llx rip=%#llx hist:",
                t.cpu_number, flt0, (unsigned long long)ident0,
                (unsigned long long)t.rip);
        for (unsigned i = 0; i < rn; i++)
            fprintf(stderr, " %#llx", (unsigned long long)rh[i]);
        fprintf(stderr, "\n");
    }
    mach_port_deallocate(mach_task_self(), kp);
}

static void ocerz_hostwq_queue_cb(ocerz_pthread_priority_t pri)
{
    OcerzVM *vm = g_hostwq_vm;
    if (!vm)
        return;
    uint64_t wqthread_start = __atomic_load_n(&g_wqthread_start, __ATOMIC_ACQUIRE);
    if (!wqthread_start)
        return;
    uint64_t cookie = ocerz_ld(OCERZ_PTHREAD_COOKIE, 8);
    uint64_t region = g_hostwq_tl_region;
    if (region == 0) {
        region = ocerz_map_anywhere(0x200000, PROT_READ | PROT_WRITE);
        if (region == 0)
            return;
        g_hostwq_tl_region = region;
        ocerz_hostwq_mark_region(region);
    }
    uint64_t pth = region + 0x1f0000;

    if (g_hostwq_tl_fatal || !ENV_SET("OCERZ_NO_DDIRESET")) {
        ocerz_st(pth + 0x1c8, 8, 0);
        ocerz_st(pth + 0x1b8, 8, 0);
        g_hostwq_tl_fatal = 0;
    }
    mach_port_t kp = mach_thread_self();
    int registered = ocerz_ld(pth + 0xd8, 8) != 0;
    if (!registered) {
        ocerz_st(pth, 8, pth ^ cookie);
        ocerz_st(pth + 0xe0, 8, pth);
    }
    ocerz_st(pth + 0xf8, 4, (uint64_t)(uint32_t)kp);

    if (!ocerz_no_stackbounds()) {
        ocerz_st(pth + 0xb0, 8, pth);
        ocerz_st(pth + 0xb8, 8, region + OCERZ_WQ_GUARD_SIZE);
    }
    uint32_t qosbits = (uint32_t)(((uint64_t)pri >> 8) & 0x3fff);
    int qos_idx = qosbits ? (__builtin_ctz(qosbits) + 1) : 4;
    if (qos_idx < 1)
        qos_idx = 1;
    if (qos_idx > 6)
        qos_idx = 6;
    OcerzCPU t;
    memset(&t, 0, sizeof t);
    t.vm = vm;
    t.mxcsr = 0x1f80;
    t.fcw = 0x037f;
    t.cpu_number = ocerz_next_cpu_number();
    t.rip = wqthread_start;
    t.gpr[OCERZ_RSP] = pth - 0x100;
    t.gpr[OCERZ_RDI] = pth;
    t.gpr[OCERZ_RSI] = kp;
    t.gpr[OCERZ_RDX] = region + OCERZ_WQ_GUARD_SIZE;
    t.gpr[OCERZ_RCX] = 0;
    t.gpr[OCERZ_R8] = OCERZ_WQ_FLAG_BASE | (uint64_t)qos_idx
                    | (registered ? OCERZ_WQ_FLAG_REUSE : 0)
                    | (((uint64_t)pri & OCERZ_PTHREAD_PRIORITY_OVERCOMMIT)
                       ? OCERZ_WQ_FLAG_OVERCOMMIT : 0)
                    | (((uint64_t)pri & OCERZ_PTHREAD_PRIORITY_COOPERATIVE) ? OCERZ_WQ_FLAG_COOPERATIVE : 0);
    if (OCERZ_ENV_ON("OCERZ_WQLOG"))
        fprintf(stderr, "WQCB pri=%#llx r8=%#llx\n", (unsigned long long)pri, (unsigned long long)t.gpr[OCERZ_R8]);
    t.gpr[OCERZ_R9] = 0;
    t.gs_base = pth + 0xe0;
    ocerz_init_gate_wait();
    if (ocerz_vm_run_cpu(vm, &t) == 125)
        g_hostwq_tl_fatal = 1;
    mach_port_deallocate(mach_task_self(), kp);
}

static int ocerz_wq_run_exit(OcerzVM *vm, OcerzCPU *t, uint64_t pth, mach_port_t kp)
{
    uint64_t wqthread_start = __atomic_load_n(&g_wqthread_start, __ATOMIC_ACQUIRE);
    if (!wqthread_start || !pth)
        return 0;
    t->terminated = 0;
    t->wq_returned = 0;
    t->ras_top = 0;
    memset(t->ras, 0, sizeof t->ras);
    t->rip = wqthread_start;
    t->gpr[OCERZ_RSP] = pth - 0x100;
    t->gpr[OCERZ_RDI] = pth;
    t->gpr[OCERZ_RSI] = kp;
    t->gpr[OCERZ_RDX] = pth - 0x1f0000 + OCERZ_WQ_GUARD_SIZE;
    t->gpr[OCERZ_RCX] = 0;
    t->gpr[OCERZ_R8] = OCERZ_WQ_FLAG_BASE | 4u | OCERZ_WQ_FLAG_REUSE;
    t->gpr[OCERZ_R9] = 0xffffffffull;
    t->gs_base = pth + 0xe0;
    ocerz_init_gate_wait();
    return ocerz_vm_run_cpu(vm, t);
}

static void ocerz_hostwq_thread_exit(void *arg)
{
    uint64_t region = (uint64_t)(uintptr_t)arg;
    OcerzVM *vm = g_hostwq_vm;
    if (!vm || vm->exited || !region)
        return;
    uint64_t pth = region + 0x1f0000;
    if (ocerz_ld(pth + 0xd8, 8) == 0)
        return;
    mach_port_t kp = mach_thread_self();
    ocerz_st(pth + 0xf8, 4, (uint64_t)(uint32_t)kp);
    OcerzCPU t;
    memset(&t, 0, sizeof t);
    t.vm = vm;
    t.mxcsr = 0x1f80;
    t.fcw = 0x037f;
    t.cpu_number = ocerz_next_cpu_number();
    ocerz_wq_run_exit(vm, &t, pth, kp);
    mach_port_deallocate(mach_task_self(), kp);
}

static void ocerz_hostwq_kevent_cb(void **events, int *nevents)
{

    g_hostwq_tl_events  = events;
    g_hostwq_tl_nevents = nevents;

    g_hostwq_tl_evcap   = OCERZ_WQ_KEVENT_LIST_LEN;
    ocerz_hostwq_bridge(OCERZ_WQ_FLAG_KEVENT, 0,
                        events ? *events : NULL, nevents ? *nevents : 0);

    if (g_hostwq_tl_nevents) {
        if (nevents) *nevents = 0;
        g_hostwq_tl_events = NULL;
        g_hostwq_tl_nevents = NULL;
    }
    if (ENV_SET("OCERZ_REARMLOG") && nevents && *nevents > 0 && events && *events) {
        for (int i = 0; i < *nevents; i++) {
            const unsigned char *e = (const unsigned char *)*events
                                   + (size_t)i * OCERZ_KEVENT_QOS_S;
            uint64_t ident, udata; int16_t filt; uint16_t fl;
            uint32_t fflags; int64_t data;
            memcpy(&ident, e + 0x00, 8); memcpy(&filt, e + 0x08, 2);
            memcpy(&fl, e + 0x0a, 2);    memcpy(&udata, e + 0x10, 8);
            memcpy(&fflags, e + 0x18, 4); memcpy(&data, e + 0x20, 8);
            fprintf(stderr,
                    "ocerz: REARM[%d] filt=%d ident=%#llx flags=%#x fflags=%#x data=%lld udata=%#llx\n",
                    i, filt, (unsigned long long)ident, fl, fflags,
                    (long long)data, (unsigned long long)udata);
        }
    }
}

static void ocerz_hostwq_workloop_cb(uint64_t *workloop_id, void **events, int *nevents)
{
    if (ENV_SET("OCERZ_ULOCKLOG") || ENV_SET("OCERZ_KEVID"))
        fprintf(stderr,
                "ocerz: HOSTWQ-WORKLOOP wlid=%#llx\n",
                (unsigned long long)(workloop_id ? *workloop_id : 0));
    g_hostwq_tl_events  = events;
    g_hostwq_tl_nevents = nevents;

    g_hostwq_tl_evcap   = OCERZ_WQ_KEVENT_LIST_LEN;

    if (OCERZ_ENV_ON("OCERZ_SPINLOG")) {
        static _Atomic unsigned long long g_disp;
        unsigned long long d = ++g_disp;
        if ((d % 5000ull) == 0) {
            uint64_t wlid = workloop_id ? *workloop_id : 0;
            int ne = nevents ? *nevents : 0;
            const unsigned char *ev = events ? (const unsigned char *)*events : NULL;
            int16_t f0 = 0; uint64_t id0 = 0, dt0 = 0; uint32_t ff0 = 0;
            if (ev && ne > 0) {
                memcpy(&id0, ev + 0x00, 8); memcpy(&f0, ev + 0x08, 2);
                memcpy(&ff0, ev + 0x0c, 4); memcpy(&dt0, ev + 0x20, 8);
            }
            fprintf(stderr, "ocerz: SPINLOG disp=%llu wlid=%#llx dq=%#llx nev=%d ev0{filt=%d fflags=%#x id=%#llx data=%#llx}\n",
                    d, (unsigned long long)wlid,
                    (unsigned long long)(wlid ? ocerz_ld(wlid + 0x38, 8) : 0), ne,
                    f0, ff0, (unsigned long long)id0, (unsigned long long)dt0);
        }
    }
    ocerz_hostwq_bridge(OCERZ_WQ_FLAG_WORKLOOP | OCERZ_WQ_FLAG_KEVENT,
                        workloop_id ? *workloop_id : 0,
                        events ? *events : NULL, nevents ? *nevents : 0);
    if (g_hostwq_tl_nevents) {
        if (nevents) *nevents = 0;
        g_hostwq_tl_events = NULL;
        g_hostwq_tl_nevents = NULL;
    }
}

static void ocerz_hostwq_register(OcerzVM *vm)
{
    static int done;
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    if (!done) {
        ocerz_jit_thread_appears(vm);
        done = 1;
        g_hostwq_vm = vm;
        int rc = _pthread_workqueue_init_with_workloop(
            ocerz_hostwq_queue_cb, ocerz_hostwq_kevent_cb, ocerz_hostwq_workloop_cb, 0, 0);
        if (rc == 0)
            ocerz_unstick_start();
        if (getenv("OCERZ_HOSTWQ_LOG"))
            fprintf(stderr, "ocerz: HOSTWQ registered rc=%d\n", rc);
    }
    pthread_mutex_unlock(&m);
}

static int sys_kevent_id(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    if (ocerz_hostwq_on()) {
        ocerz_hostwq_register(vm);

        uint64_t fa[8];
        memcpy(fa, a, sizeof fa);
        fa[6] = ocerz_ld(cpu->gpr[OCERZ_RSP] + 8, 8);
        fa[7] = ocerz_ld(cpu->gpr[OCERZ_RSP] + 16, 8);
        if (ENV_SET("OCERZ_WSIG") && a[1] && (int)a[2] > 0) {
            int nc = (int)a[2]; if (nc > 8) nc = 8;
            for (int i = 0; i < nc; i++) {
                uint64_t k = a[1] + (uint64_t)i * OCERZ_KEVENT_QOS_S;
                int16_t filt = (int16_t)ocerz_ld(k + 0x08, 2);
                if (filt != -8 && filt != -7) continue;
                fprintf(stderr,
                        "ocerz: KEVREG[%d] filt=%d flags=%#llx fflags=%#llx ident=%#llx udata=%#llx ext0=%#llx ext1=%#llx (ext0 g=%d)\n",
                        i, filt, (unsigned long long)ocerz_ld(k + 0x0a, 2),
                        (unsigned long long)ocerz_ld(k + 0x18, 4),
                        (unsigned long long)ocerz_ld(k + 0x00, 8),
                        (unsigned long long)ocerz_ld(k + 0x10, 8),
                        (unsigned long long)ocerz_ld(k + 0x28, 8),
                        (unsigned long long)ocerz_ld(k + 0x30, 8),
                        ocerz_addr_committed(ocerz_ld(k + 0x28, 8)));
            }
        }
        if (fa[1]) fa[1] = (uint64_t)(uintptr_t)ocerz_g2h(fa[1]);
        if (fa[3]) fa[3] = (uint64_t)(uintptr_t)ocerz_g2h(fa[3]);
        if (fa[5]) fa[5] = (uint64_t)(uintptr_t)ocerz_g2h(fa[5]);
        if (fa[6]) fa[6] = (uint64_t)(uintptr_t)ocerz_g2h(fa[6]);
        uint64_t ret2 = 0;
        int err = 0;

        int kid_log = ENV_SET("OCERZ_ULOCKLOG");
        int chg0f = 0; unsigned chg0fl = 0; uint64_t chg0id = 0;
        if (kid_log && a[1] && (int)a[2] > 0) {
            chg0f  = (int)(int16_t)ocerz_ld(a[1] + 0x08, 2);
            chg0fl = (unsigned)(uint16_t)ocerz_ld(a[1] + 0x0a, 2);
            chg0id = ocerz_ld(a[1] + 0x00, 8);
        }
        if (ENV_SET("OCERZ_KEVLOG") && (int)a[2] == 0 && (int64_t)a[4] > 0)
            fprintf(stderr,
                    "ocerz: KEVIDWAIT-ENTER[%d] cpu#%u id=%#llx nev=%lld flags=%#llx caller=%#llx\n",
                    (int)getpid(), cpu->cpu_number, (unsigned long long)a[0],
                    (long long)a[4], (unsigned long long)fa[7],
                    (unsigned long long)ocerz_ld(cpu->gpr[OCERZ_RSP], 8));
        cpu->block_since_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        uint64_t r = ocerz_host_syscall(375, fa, &ret2, &err);
        cpu->block_since_ns = 0;
        if (kid_log)
            fprintf(stderr, "ocerz: KEVID[%d] cpu#%u id=%#llx nchg=%lld nev=%lld flags=%#llx chg0{id=%#llx filt=%d fl=%#x} -> r=%lld err=%d\n",
                    (int)getpid(), cpu->cpu_number, (unsigned long long)a[0],
                    (long long)a[2], (long long)a[4], (unsigned long long)fa[7],
                    (unsigned long long)chg0id, chg0f, chg0fl, (long long)r, err);
        if (ENV_SET("OCERZ_DQDUMP") && chg0f == -17)
            wl_dqdump("ARM", a[0], cpu->cpu_number, 0);

        if (!err && (int64_t)r > 0 && a[3]) {
            int got = (int)r;
            if (got > 64) got = 64;
            for (int i = 0; i < got; i++) {
                uint64_t ev = a[3] + (uint64_t)i * OCERZ_KEVENT_QOS_S;
                if ((int16_t)ocerz_ld(ev + 0x08, 2) != -8) continue;
                uint64_t hb = ocerz_ld(ev + 0x28, 8);
                uint64_t s = ocerz_ld(ev + 0x30, 8);
                uint64_t gb = ocerz_bridge_mach_msg(hb, s);
                if (gb)
                    ocerz_st(ev + 0x28, 8, gb);
                else if (hb)
                    ocerz_st(ev + 0x28, 8, 0);
            }
            ocerz_shadow_scan("kevid", r, a[3],
                              (uint64_t)got * OCERZ_KEVENT_QOS_S);
        }
        if (err)
            ret_err(cpu, r);
        else
            ret_ok(cpu, r);
        return OCERZ_STEP_OK;
    }
    if (getenv("OCERZ_KEVENT_WORKER")) {
        uint64_t changelist = a[1];
        int nchanges = (int)a[2];
        if (nchanges > 0 && changelist != 0 &&
            __atomic_load_n(&g_wq_running, __ATOMIC_SEQ_CST) == 0 &&
            wl_try_acquire(a[0])) {
            if (ocerz_spawn_workloop_worker(vm, cpu, a[0], changelist, nchanges) != 0)
                wl_release(a[0]);
        }
    }
    if (OCERZ_ENV_ON("OCERZ_MACHMSG")) {
        int filt0 = a[1] && (int)a[2] > 0
                  ? (int)(int16_t)ocerz_ld(a[1] + 0x08, 2) : 0;
        uint64_t id0 = a[1] && (int)a[2] > 0 ? ocerz_ld(a[1], 8) : 0;
        fprintf(stderr,
                "ocerz: KEVID-STUB[%d] wl=%#llx nchg=%lld nev=%lld filt0=%d ident0=%#llx (dropped)\n",
                (int)getpid(), (unsigned long long)a[0], (long long)a[2],
                (long long)a[4], filt0, (unsigned long long)id0);
    }
    ret_ok(cpu, 0);
    return OCERZ_STEP_OK;
}

static int sys_kevent_qos(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{

    uint64_t kq_flags = ocerz_ld(cpu->gpr[OCERZ_RSP] + 16, 8);
    if (getenv("OCERZ_MGRPROBE") && (kq_flags & 0x20ull)) {

        int nch = (int)a[2]; uint64_t cl = a[1];
        fprintf(stderr, "ocerz: KQWORKQ[%d] flags=%#llx nchg=%d nev=%lld",
                (int)getpid(), (unsigned long long)kq_flags, nch, (long long)a[4]);
        for (int i = 0; i < nch && i < 4 && cl; i++) {
            uint64_t k = cl + (uint64_t)i * OCERZ_KEVENT_QOS_S;
            fprintf(stderr, " [%d]{id=%#llx filt=%d fl=%#llx qos=%#llx fflags=%#llx}", i,
                    (unsigned long long)ocerz_ld(k + 0x00, 8), (int)(int16_t)ocerz_ld(k + 0x08, 2),
                    (unsigned long long)(uint16_t)ocerz_ld(k + 0x0a, 2),
                    (unsigned long long)(uint32_t)ocerz_ld(k + 0x0c, 4),
                    (unsigned long long)(uint32_t)ocerz_ld(k + 0x18, 4));
        }
        fprintf(stderr, "\n");
    }

    static int fwd_workq = -1;
    if (fwd_workq < 0) fwd_workq = getenv("OCERZ_NO_FWD_WORKQ") ? 0 : 1;
    if (ocerz_hostwq_on() && (!(kq_flags & 0x20ull) || fwd_workq)) {
        ocerz_hostwq_register(vm);
        uint64_t fa[8];
        memcpy(fa, a, sizeof fa);
        fa[6] = ocerz_ld(cpu->gpr[OCERZ_RSP] + 8, 8);
        fa[7] = kq_flags;
        if (fa[1]) fa[1] = (uint64_t)(uintptr_t)ocerz_g2h(fa[1]);
        if (fa[3]) fa[3] = (uint64_t)(uintptr_t)ocerz_g2h(fa[3]);
        if (fa[5]) fa[5] = (uint64_t)(uintptr_t)ocerz_g2h(fa[5]);
        if (fa[6]) fa[6] = (uint64_t)(uintptr_t)ocerz_g2h(fa[6]);
        uint64_t ret2 = 0;
        int err = 0;
        cpu->block_since_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        uint64_t r = ocerz_host_syscall(374, fa, &ret2, &err);
        cpu->block_since_ns = 0;
        if (!err && (int64_t)r > 0 && a[3]) {
            int got = (int)r;
            if (got > 64) got = 64;
            for (int i = 0; i < got; i++) {
                uint64_t ev = a[3] + (uint64_t)i * OCERZ_KEVENT_QOS_S;
                if ((int16_t)ocerz_ld(ev + 0x08, 2) != -8) continue;
                uint64_t hb = ocerz_ld(ev + 0x28, 8);
                uint64_t s = ocerz_ld(ev + 0x30, 8);
                uint64_t gb = ocerz_bridge_mach_msg(hb, s);
                if (gb)
                    ocerz_st(ev + 0x28, 8, gb);
                else if (hb)
                    ocerz_st(ev + 0x28, 8, 0);
            }
            ocerz_shadow_scan("kevqos", r, a[3],
                              (uint64_t)got * OCERZ_KEVENT_QOS_S);
        }
        if (err)
            ret_err(cpu, r);
        else
            ret_ok(cpu, r);
        return OCERZ_STEP_OK;
    }
    ret_ok(cpu, 0);
    return OCERZ_STEP_OK;
}

static int sys_bsdthread_create(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    if (getenv("OCERZ_HOSTMASKLOG")) {
        sigset_t cm_; unsigned cv_ = 0;
        if (pthread_sigmask(SIG_BLOCK, NULL, &cm_) == 0)
            for (int sg_ = 1; sg_ < 32; sg_++) if (sigismember(&cm_, sg_)) cv_ |= 1u << sg_;
        if (cv_) fprintf(stderr, "ocerz: HOSTMASK-CREATOR[%d] cpu#%u creating a thread with %#x blocked rip=%#llx\n",
                         (int)getpid(), cpu->cpu_number, cv_, (unsigned long long)cpu->rip);
    }
    uint64_t func = a[0], funarg = a[1], stack = a[2], pth = a[3], flags = a[4];
    uint64_t pthread_start = __atomic_load_n(&g_pthread_start, __ATOMIC_ACQUIRE);
    if (!pthread_start) {
        ret_err(cpu, OCERZ_ENOTSUP_V);
        return OCERZ_STEP_OK;
    }
    (void)func;
    (void)funarg;
    ocerz_jit_thread_appears(vm);
    struct ocerz_worker *w = (struct ocerz_worker *)calloc(1, sizeof *w);
    if (!w) {
        ret_err(cpu, OCERZ_ENOMEM_V);
        return OCERZ_STEP_OK;
    }
    w->vm = vm;
    w->cpu = *cpu;
    cpu_fresh_thread_state(&w->cpu);
    w->cpu.ras_top = 0;
    memset(w->cpu.ras, 0, sizeof w->cpu.ras);
    w->cpu.terminated = 0;
    w->cpu.cpu_number = ocerz_next_cpu_number();
    w->cpu.rip = pthread_start;
    w->cpu.gpr[OCERZ_RSP] = stack;
    w->cpu.gpr[OCERZ_RDI] = pth;
    w->cpu.gpr[OCERZ_RSI] = 0;
    w->cpu.gpr[OCERZ_RDX] = func;
    w->cpu.gpr[OCERZ_RCX] = funarg;
    w->cpu.gpr[OCERZ_R8] = stack;
    w->cpu.gpr[OCERZ_R9] = flags | 0x10000000ull;
    w->cpu.gs_base = pth + 0xe0;
    {
        static int tl = -1;
        if (tl < 0) tl = getenv("OCERZ_TERMLOG") ? 1 : 0;
        if (tl)
            fprintf(stderr, "ocerz: TCREATE[%d] cpu#%u stack=%#llx pth=%#llx gs=%#llx\n",
                    (int)getpid(), w->cpu.cpu_number, (unsigned long long)stack,
                    (unsigned long long)pth, (unsigned long long)w->cpu.gs_base);
    }

    w->cpu.sig_altstack_sp = 0;
    w->cpu.sig_altstack_size = 0;
    w->cpu.sig_pending = 0;
    w->cpu.sig_stop_n = 0;
    w->cpu.sig_on_stack = 0;
    w->cpu.sig_last_fault = 0;
    w->cpu.sig_repeat = 0;
    if (getenv("OCERZ_SIGTRACE") || getenv("OCERZ_THREADLOG"))
        fprintf(stderr,
                "ocerz: THREADCREATE start=%#llx func=%#llx arg=%#llx "
                "pth=%#llx comm(pth)=%d stack=%#llx flags=%#llx icount=%#llx\n",
                (unsigned long long)pthread_start, (unsigned long long)func,
                (unsigned long long)funarg,
                (unsigned long long)pth, ocerz_addr_committed(pth),
                (unsigned long long)stack, (unsigned long long)flags,
                (unsigned long long)vm->insn_count);
    ocerz_st(pth + 0xe0, 8, pth);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16ull * 1024 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    struct ocerz_worker_pub pub;
    pthread_mutex_init(&pub.m, NULL);
    pthread_cond_init(&pub.c, NULL);
    pub.published = 0;
    w->pub = &pub;
    pthread_t th;
    int rc = pthread_create(&th, &attr, ocerz_worker_entry, w);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        free(w);
        ret_err(cpu, OCERZ_ENOMEM_V);
        return OCERZ_STEP_OK;
    }
    pthread_mutex_lock(&pub.m);
    while (!pub.published)
        pthread_cond_wait(&pub.c, &pub.m);
    pthread_mutex_unlock(&pub.m);
    pthread_mutex_destroy(&pub.m);
    pthread_cond_destroy(&pub.c);
    ocerz_unstick_start();
    ret_ok(cpu, pth);
    return OCERZ_STEP_OK;
}

#define OCERZ_UL_UNFAIR_LOCK             0x00000002ull
#define OCERZ_ULF_WAKE_ALL               0x00000100ull
#define OCERZ_ULF_WAKE_ALLOW_NON_OWNER   0x00000400ull

static int ocerz_bsdthread_sema_is_port(uint64_t value)
{
    return value == (uint64_t)(uint32_t)value && (value & 3u) == 3u;
}

void ocerz_pe_stack_dump(OcerzCPU *cpu, const char *tag)
{
    uint64_t tsd = cpu->gs_base;
    if (!tsd) return;
    uint64_t teb = ocerz_ld(tsd + 0x30, 8);
    if (teb < 0x10000 || teb > 0x7fffffffffffull || (teb & 0xfff))
        teb = cpu->wine_teb_base;
    if (teb < 0x10000 || teb > 0x7fffffffffffull || (teb & 0xfff)) return;
    if (ocerz_ld(teb + 0x30, 8) != teb) return;
    uint64_t wtid = ocerz_ld(teb + 0x48, 8);
    uint64_t sbase = ocerz_ld(teb + 8, 8);
    uint64_t sf = ocerz_ld(teb + 0x378, 8);
    char line[4096]; int pos = 0;
#define PEOUT(...) do { if (pos < (int)sizeof(line) - 1) pos += snprintf(line + pos, sizeof(line) - (size_t)pos, __VA_ARGS__); } while (0)
    PEOUT("ocerz: %s[%d] cpu#%u wtid=%#llx", tag, (int)getpid(),
          cpu->cpu_number, (unsigned long long)wtid);
    if (!sf) { PEOUT(" no-syscall-frame\n"); fputs(line, stderr); return; }
    uint64_t rsp = ocerz_ld(sf + 0x88, 8), rip = ocerz_ld(sf + 0x70, 8);
    uint64_t rcx = ocerz_ld(sf + 0x10, 8), rdx = ocerz_ld(sf + 0x18, 8);
    uint32_t sid = (uint32_t)ocerz_ld(sf + 0xb0, 4);
    struct { uint64_t base, size; char name[24]; } mods[160];
    int nmods = 0;
    uint64_t peb = ocerz_ld(teb + 0x60, 8), ldr = peb ? ocerz_ld(peb + 0x18, 8) : 0;
    if (ldr) {
        uint64_t head = ldr + 0x10, e = ocerz_ld(head, 8);
        while (e && e != head && nmods < 160) {
            mods[nmods].base = ocerz_ld(e + 0x30, 8);
            mods[nmods].size = ocerz_ld(e + 0x40, 8) & 0xffffffffull;
            unsigned len = (unsigned)ocerz_ld(e + 0x58, 2) / 2;
            uint64_t buf = ocerz_ld(e + 0x60, 8);
            unsigned k = 0;
            for (; k < len && k < sizeof(mods[0].name) - 1 && buf; k++) {
                uint32_t c = (uint32_t)ocerz_ld(buf + 2 * k, 2);
                mods[nmods].name[k] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
            }
            mods[nmods].name[k] = 0;
            nmods++;
            e = ocerz_ld(e, 8);
        }
    }
    PEOUT(" sid=%#x rcx=%#llx rdx=%#llx rsp=%#llx", sid, (unsigned long long)rcx,
          (unsigned long long)rdx, (unsigned long long)rsp);
    int hits = 0;
    for (int i = -1; i < 400 && hits < 48; i++) {
        uint64_t w = i < 0 ? rip : 0;
        if (i >= 0) {
            uint64_t at = rsp + 8 * (uint64_t)i;
            if (sbase && at >= sbase) break;
            w = ocerz_ld(at, 8);
        }
        for (int m = 0; m < nmods; m++) {
            if (w >= mods[m].base && w < mods[m].base + mods[m].size) {
                PEOUT(" %s%s+%#llx", i < 0 ? "rip=" : "", mods[m].name,
                      (unsigned long long)(w - mods[m].base));
                hits++;
                break;
            }
        }
    }
    PEOUT("\n");
#undef PEOUT
    fputs(line, stderr);
}

static void exitlog_pe_stack(OcerzCPU *cpu)
{
    ocerz_pe_stack_dump(cpu, "THREADEXIT-PE");
}

static int sys_bsdthread_terminate(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    if (getenv("OCERZ_EXITLOG")) {
        fprintf(stderr,
                "ocerz: THREADEXIT[%d] cpu#%u rip=%#llx free=%#llx+%#llx kport=%#llx sema=%#llx gs=%#llx quit=%u/%u usr1=%u/%u bt:",
                (int)getpid(), cpu->cpu_number, (unsigned long long)cpu->rip,
                (unsigned long long)a[0], (unsigned long long)a[1],
                (unsigned long long)a[2], (unsigned long long)a[3], (unsigned long long)cpu->gs_base,
                cpu->sig_host_rcvd[SIGQUIT], cpu->sig_delivered[SIGQUIT],
                cpu->sig_host_rcvd[SIGUSR1], cpu->sig_delivered[SIGUSR1]);
        uint64_t fp = cpu->gpr[OCERZ_RBP];
        for (int d = 0; d < 8 && fp > 0x1000; d++) {
            fprintf(stderr, " %#llx", (unsigned long long)ocerz_ld(fp + 8, 8));
            uint64_t nf = ocerz_ld(fp, 8);
            if (nf <= fp)
                break;
            fp = nf;
        }
        fprintf(stderr, "\n");
        exitlog_pe_stack(cpu);
    }
    {
        static int tl = -1;
        if (tl < 0) tl = getenv("OCERZ_TERMLOG") ? 1 : 0;
        if (tl)
            fprintf(stderr, "ocerz: TERM[%d] cpu#%u freeaddr=%#llx freesize=%#llx kport=%#llx sema=%#llx\n",
                    (int)getpid(), cpu->cpu_number,
                    (unsigned long long)a[0], (unsigned long long)a[1],
                    (unsigned long long)a[2], (unsigned long long)a[3]);
    }
    uint64_t sema_or_ulock = a[3];
    if (sema_or_ulock != 0 && ocerz_bsdthread_sema_is_port(sema_or_ulock)) {
        semaphore_signal((semaphore_t)(uint32_t)sema_or_ulock);
    } else if (sema_or_ulock != 0) {
        ocerz_st(sema_or_ulock, 4, (uint32_t)a[2] & ~3u);
        uint64_t wa[8] = {
            OCERZ_UL_UNFAIR_LOCK | OCERZ_ULF_WAKE_ALL |
                OCERZ_ULF_WAKE_ALLOW_NON_OWNER,
            (uint64_t)(uintptr_t)ocerz_g2h(sema_or_ulock),
            0, 0, 0, 0, 0, 0
        };
        int err = 0;
        ocerz_host_syscall(516, wa, NULL, &err);
    }
    if (a[0] != 0 && a[1] != 0 && a[0] + a[1] > a[0]) {
        invalidate_guest_mapping(vm, a[0], a[1]);
        ocerz_unmap(a[0], a[1]);
    }
    cpu->terminated = 1;
    ret_ok(cpu, 0);
    return OCERZ_STEP_OK;
}

static void guest_sigact_store_user(uint64_t oact, const GuestSigact *sa)
{
    ocerz_st(oact + 0, 8, sa->handler);
    ocerz_st(oact + 8, 4, (uint32_t)sa->mask);
    ocerz_st(oact + 12, 4, sa->flags);
}

static void guest_sigact_install(int sig, uint64_t handler, uint64_t tramp, uint32_t mask,
                                 uint32_t flags)
{
    guest_sigact[sig].handler = handler;
    guest_sigact[sig].tramp = tramp;
    guest_sigact[sig].mask = mask;
    guest_sigact[sig].flags = flags;
    ocerz_vm_mirror_host_signal(sig, handler == 0 ? 0 : handler == 1 ? 1 : 2);
}

static int guest_sig_catchable(int sig)
{
    return sig > 0 && sig < OCERZ_NSIG && guest_sigact[sig].handler > 1 &&
           guest_sigact[sig].tramp != 0;
}

static int sys_sigaction(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    int sig = (int)a[0];
    uint64_t act = a[1];
    uint64_t oact = a[2];
    if (oact != 0 && sig >= 0 && sig < OCERZ_NSIG)
        guest_sigact_store_user(oact, &guest_sigact[sig]);
    if (act != 0 && sig >= 0 && sig < OCERZ_NSIG) {
        uint64_t handler = ocerz_ld(act, 8);
        uint64_t tramp = ocerz_ld(act + 8, 8);
        uint32_t mask = (uint32_t)ocerz_ld(act + 16, 4);
        uint32_t flags = (uint32_t)ocerz_ld(act + 20, 4);
        guest_sigact_install(sig, handler, tramp, mask, flags);
    }
    ret_ok(cpu, 0);
    return OCERZ_STEP_OK;
}

#define GUEST_SELFSIG_HOST 0
#define GUEST_SELFSIG_PENDING 1
#define GUEST_SELFSIG_DELIVERED 2

static int guest_selfkill_routed(void)
{
    static int route = -1;
    if (route < 0) route = getenv("OCERZ_NO_GUEST_SELFKILL") ? 0 : 1;
    return route;
}

static void guest_abort_note(OcerzCPU *cpu)
{
    fprintf(stderr, "ocerz: GUEST-ABORT[%d] cpu#%u rip=%#llx bt:",
            (int)getpid(), cpu->cpu_number, (unsigned long long)cpu->rip);
    uint64_t fp = cpu->gpr[OCERZ_RBP];
    for (int d = 0; d < 10 && fp > 0x1000 && ocerz_addr_readable(fp + 8); d++) {
        fprintf(stderr, " %#llx", (unsigned long long)ocerz_ld(fp + 8, 8));
        uint64_t nf = ocerz_ld(fp, 8);
        if (nf <= fp) break;
        fp = nf;
    }
    fprintf(stderr, "\n");
    fflush(stderr);
}

static int guest_self_signal(OcerzCPU *cpu, int signo, int defer)
{
    uint64_t bit = 1ull << (signo - 1);
    if ((cpu->sig_mask & bit) || (defer && guest_sig_catchable(signo))) {
        __atomic_or_fetch(&cpu->sig_pending, bit, __ATOMIC_SEQ_CST);
        return GUEST_SELFSIG_PENDING;
    }
    if (!defer && ocerz_signal_deliver(cpu, signo, 0, 0, 0))
        return GUEST_SELFSIG_DELIVERED;
    int fatal = (signo == 4 || signo == 5 || signo == 6 || signo == 8 ||
                 signo == 10 || signo == 11 || signo == 3 || signo == 7);
    if (fatal) {
        { extern void ocerz_peek_dump(const char *); ocerz_peek_dump("guest-abort"); }
        fprintf(stderr, "ocerz: guest self-signal %llu rip=%#llx bt:",
                (unsigned long long)signo, (unsigned long long)cpu->rip);
        uint64_t fp = cpu->gpr[OCERZ_RBP];
        for (int d = 0; d < 16 && fp > 0x1000 && ocerz_addr_readable(fp + 8); d++) {
            fprintf(stderr, " %#llx", (unsigned long long)ocerz_ld(fp + 8, 8));
            uint64_t nf = ocerz_ld(fp, 8);
            if (nf <= fp)
                break;
            fp = nf;
        }
        fprintf(stderr, "\n");
        fprintf(stderr, "ocerz: guest self-signal %llu, no handler; exiting %d\n",
                (unsigned long long)signo, 128 + signo);
        fflush(stderr);
        _exit(128 + signo);
    }
    return GUEST_SELFSIG_HOST;
}

static int sys_pthread_kill(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8]);

int ocerz_guest_thread_port_kill(struct OcerzVM *vm, OcerzCPU *cpu, uint64_t port, int sig, int *err)
{
    uint64_t a[8] = { port, (uint64_t)(uint32_t)sig, 0, 0, 0, 0, 0, 0 };
    uint64_t saved_rax = cpu->gpr[OCERZ_RAX], saved_flags = cpu->rflags;
    sys_pthread_kill(vm, cpu, a);
    *err = (cpu->rflags & 1) ? (int)cpu->gpr[OCERZ_RAX] : 0;
    cpu->gpr[OCERZ_RAX] = saved_rax;
    cpu->rflags = saved_flags;
    return *err ? -1 : 0;
}

static int sys_pthread_kill(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    uint64_t signo = a[1];

    if (getenv("OCERZ_PTKILL")) {
        uint64_t selfport = ocerz_host_mach_trap(27, a);
        fprintf(stderr, "ocerz: PTKILL[%d] target=%#llx signo=%llu self=%#llx cross=%d handler=%#llx\n",
                (int)getpid(), (unsigned long long)a[0], (unsigned long long)signo,
                (unsigned long long)selfport, (a[0] && a[0] != selfport) ? 1 : 0,
                (unsigned long long)(signo < OCERZ_NSIG ? guest_sigact[signo].handler : 0));
    }
    (void)vm; (void)signo;
    if (signo == 6)
        guest_abort_note(cpu);

    {
        int route = guest_selfkill_routed();
        mach_port_t self = mach_thread_self();
        int is_self = (a[0] == 0 || a[0] == (uint64_t)self);
        if (self) mach_port_deallocate(mach_task_self(), self);
        if (route && is_self && signo > 0 && signo < OCERZ_NSIG) {
            ret_ok(cpu, 0);
            int how = guest_self_signal(cpu, (int)signo, 0);
            if (how == GUEST_SELFSIG_PENDING || how == GUEST_SELFSIG_DELIVERED)
                return OCERZ_STEP_OK;
        }
    }

    int err = 0;
    uint64_t r = ocerz_host_syscall(328, a, NULL, &err);
    if (err)
        ret_err(cpu, r);
    else
        ret_ok(cpu, r);
    return OCERZ_STEP_OK;
}

static void sigmask_trace_addr(uint64_t a)
{
    uint64_t base = 0;
    const char *n = ocerz_dyld_name_for_addr(a, &base);
    const char *leaf = n ? strrchr(n, '/') : NULL;
    if (n)
        fprintf(stderr, " %s+%#llx", leaf ? leaf + 1 : n, (unsigned long long)(a - base));
    else
        fprintf(stderr, " %#llx", (unsigned long long)a);
}

static void sigmask_trace(OcerzCPU *cpu, const char *how, uint64_t old, uint64_t now)
{
    static int on = -1;
    if (on < 0)
        on = getenv("OCERZ_SIGMASKLOG") ? 1 : 0;
    if (!on || old == now || __builtin_popcountll(now & 0xffffffffull) < 16)
        return;
    fprintf(stderr, "ocerz: SIGMASK[%d] cpu#%u tid=%#llx %s %#llx -> %#llx at", (int)getpid(), cpu->cpu_number,
            (unsigned long long)cpu->host_tid, how, (unsigned long long)old, (unsigned long long)now);
    sigmask_trace_addr(cpu->rip);
    uint64_t sp = cpu->gpr[OCERZ_RSP], fp = cpu->gpr[OCERZ_RBP];
    if (ocerz_addr_readable(sp) && ocerz_addr_readable(sp + 7)) {
        fprintf(stderr, " ret:");
        sigmask_trace_addr(ocerz_ld(sp, 8));
    }
    fprintf(stderr, " chain:");
    for (int d = 0; d < 12 && fp > 0x1000 && !(fp & 7) && ocerz_addr_readable(fp + 15); d++) {
        sigmask_trace_addr(ocerz_ld(fp + 8, 8));
        uint64_t nf = ocerz_ld(fp, 8);
        if (nf <= fp)
            break;
        fp = nf;
    }
    fprintf(stderr, "\n");
    ocerz_pe_stack_dump(cpu, "SIGMASK-PE");
}

static void guest_sigmask_apply(OcerzCPU *cpu, int how, uint64_t set, uint64_t oset)
{
    uint64_t before = cpu->sig_mask;
    if (oset != 0)
        ocerz_st(oset, 4, (uint32_t)cpu->sig_mask);
    if (set != 0) {
        uint32_t v = (uint32_t)ocerz_ld(set, 4);
        if (how == 1)
            cpu->sig_mask |= v;
        else if (how == 2)
            cpu->sig_mask &= ~(uint64_t)v;
        else
            cpu->sig_mask = v;
    }
    sigmask_trace(cpu, how == 1 ? "BLOCK" : how == 2 ? "UNBLOCK" : "SETMASK", before, cpu->sig_mask);
}

static int sys_sigprocmask(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    guest_sigmask_apply(cpu, (int)a[0], a[1], a[2]);
    ret_ok(cpu, 0);
    return OCERZ_STEP_OK;
}

static uint32_t guest_altstack_flags(const OcerzCPU *cpu)
{
    return (cpu->sig_on_stack ? 0x0001u : 0u) |
           (cpu->sig_altstack_sp == 0 && cpu->sig_altstack_size == 0 ? 0x0004u : 0u);
}

static int guest_sigaltstack_apply(OcerzCPU *cpu, uint64_t ss, uint64_t oss)
{
    if (oss != 0) {
        ocerz_st(oss + 0, 8, cpu->sig_altstack_sp);
        ocerz_st(oss + 8, 8, cpu->sig_altstack_size);
        ocerz_st(oss + 16, 4, guest_altstack_flags(cpu));
    }
    if (ss != 0) {
        uint32_t flags = (uint32_t)ocerz_ld(ss + 16, 4);
        if (flags & 0x0004u) {
            cpu->sig_altstack_sp = 0;
            cpu->sig_altstack_size = 0;
        } else {
            if (ocerz_ld(ss + 8, 8) < DARWIN_MINSIGSTKSZ)
                return ENOMEM;
            cpu->sig_altstack_sp = ocerz_ld(ss + 0, 8);
            cpu->sig_altstack_size = ocerz_ld(ss + 8, 8);

            if (cpu->sig_altstack_sp && cpu->sig_altstack_size)
                ocerz_protect(cpu->sig_altstack_sp, cpu->sig_altstack_size,
                              3 );
        }
    }
    return 0;
}

static int sys_sigaltstack(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    int err = guest_sigaltstack_apply(cpu, a[0], a[1]);
    if (err)
        ret_err(cpu, (uint64_t)err);
    else
        ret_ok(cpu, 0);
    return OCERZ_STEP_OK;
}

#define OCERZ_MCTX_SIZE 1032u
#define OCERZ_MCTX_FULL_SIZE 1064u
#define OCERZ_MCTX_FP_OFF 184u
#define OCERZ_MCTX_FULL_FP_OFF 216u
#define OCERZ_MCTX_FULL_DS_OFF 184u
#define OCERZ_FP_MXCSR_OFF 32u
#define OCERZ_FP_XMM_OFF 168u
#define OCERZ_FP_YMMH_OFF 588u
#define OCERZ_REDZONE 128u
#define OCERZ_SEL_USER_CS64 0x2bu
#define OCERZ_SEL_USER_DS64 0x23u
#define OCERZ_UCTX_SIZE 768u
#define OCERZ_SIGINFO_SIZE 104u
#define OCERZ_UCTX_SEGBASE_COOKIE 0x4f4345525a534547ull
#define OCERZ_UC_SET_ALT_STACK 0x40000000u
#define OCERZ_UC_RESET_ALT_STACK 0x80000000u

__thread int g_ocerz_deliver_src;

int ocerz_signal_deliver(OcerzCPU *cpu, int sig, uint64_t fault_addr, int si_code,
                         uint32_t err)
{
    if (cpu->mode32 && m32_active)   /* an i386 program's handler, its frame i386's (m32_libsystem.c) */
        return m32_signal_fault(cpu, sig, fault_addr, si_code, err);
    if (!guest_sig_catchable(sig))
        return 0;
    GuestSigact *sa = &guest_sigact[sig];
    {
        int src = g_ocerz_deliver_src;
        g_ocerz_deliver_src = 0;
        if (ENV_SET("OCERZ_WSIG") && cpu->sig_altstack_sp == 0 &&
            !ocerz_gs_is_teb_band(cpu->gs_base))
            fprintf(stderr,
                    "ocerz: WSIG sig=%d src=%d faddr=%#llx code=%d gs=%#llx rsp=%#llx rip=%#llx handler=%#llx wteb=%#llx\n",
                    sig, src, (unsigned long long)fault_addr, si_code,
                    (unsigned long long)cpu->gs_base,
                    (unsigned long long)cpu->gpr[OCERZ_RSP], (unsigned long long)cpu->rip,
                    (unsigned long long)sa->handler, (unsigned long long)cpu->wine_teb_base);
    }

    uint64_t asp = cpu->sig_altstack_sp, asz = cpu->sig_altstack_size;
    int sp_on_alt = asp && (cpu->gpr[OCERZ_RSP] - asp < asz);
    int old_on_stack = cpu->sig_on_stack;
    int use_alt = (sa->flags & DARWIN_SA_ONSTACK) && asp && !old_on_stack;
    if (ENV_SET("OCERZ_SIGTRACE"))
        fprintf(stderr,
                "ocerz:   altstk sig=%d flags=%#x ONSTACK=%d altsp=%#llx altsz=%#llx on_stack=%d sp_on_alt=%d -> use_alt=%d\n",
                sig, sa->flags, (sa->flags & DARWIN_SA_ONSTACK) ? 1 : 0,
                (unsigned long long)cpu->sig_altstack_sp,
                (unsigned long long)cpu->sig_altstack_size, cpu->sig_on_stack,
                sp_on_alt, use_alt);
    int full = ocerz_ldt_installed();
    uint32_t mcsize = full ? OCERZ_MCTX_FULL_SIZE : OCERZ_MCTX_SIZE;
    uint64_t fpoff = full ? OCERZ_MCTX_FULL_FP_OFF : OCERZ_MCTX_FP_OFF;

    uint64_t top = (use_alt ? (cpu->sig_altstack_sp + cpu->sig_altstack_size)
                            : cpu->gpr[OCERZ_RSP]) - OCERZ_REDZONE;
    uint64_t mc = (top - mcsize) & ~15ull;
    uint64_t uc = (mc - OCERZ_UCTX_SIZE) & ~15ull;
    uint64_t si = (uc - OCERZ_SIGINFO_SIZE) & ~15ull;
    uint64_t newsp = si - 8;

    memset(ocerz_g2h(mc), 0, mcsize);
    memset(ocerz_g2h(uc), 0, OCERZ_UCTX_SIZE);
    memset(ocerz_g2h(si), 0, OCERZ_SIGINFO_SIZE);

    int trapno = (sig == SIGSEGV || sig == SIGBUS) ? 14
               : (sig == SIGILL ? 6
               : (sig == OCERZ_SIGTRAP ? 3 : 0));
    ocerz_st(mc + 0, 4, (uint32_t)trapno);
    ocerz_st(mc + 4, 4, err);
    ocerz_st(mc + 8, 8, fault_addr);
    ocerz_st(mc + 16, 8, cpu->gpr[OCERZ_RAX]);
    ocerz_st(mc + 24, 8, cpu->gpr[OCERZ_RBX]);
    ocerz_st(mc + 32, 8, cpu->gpr[OCERZ_RCX]);
    ocerz_st(mc + 40, 8, cpu->gpr[OCERZ_RDX]);
    ocerz_st(mc + 48, 8, cpu->gpr[OCERZ_RDI]);
    ocerz_st(mc + 56, 8, cpu->gpr[OCERZ_RSI]);
    ocerz_st(mc + 64, 8, cpu->gpr[OCERZ_RBP]);
    ocerz_st(mc + 72, 8, cpu->gpr[OCERZ_RSP]);
    ocerz_st(mc + 80, 8, cpu->gpr[OCERZ_R8]);
    ocerz_st(mc + 88, 8, cpu->gpr[OCERZ_R9]);
    ocerz_st(mc + 96, 8, cpu->gpr[OCERZ_R10]);
    ocerz_st(mc + 104, 8, cpu->gpr[OCERZ_R11]);
    ocerz_st(mc + 112, 8, cpu->gpr[OCERZ_R12]);
    ocerz_st(mc + 120, 8, cpu->gpr[OCERZ_R13]);
    ocerz_st(mc + 128, 8, cpu->gpr[OCERZ_R14]);
    ocerz_st(mc + 136, 8, cpu->gpr[OCERZ_R15]);
    ocerz_st(mc + 144, 8, cpu->rip);
    /* A block can leave its flags as a record (cc_op) for the block after it, as a side exit does with the compare
       its jcc tested, and a signal delivered between two blocks finds them there.  The frame takes them as rflags:
       the handler's own blocks replace the record, and sigreturn gives back only the frame. */
    ocerz_flags_materialize(cpu);
    ocerz_st(mc + 152, 8, cpu->rflags);
    ocerz_st(mc + 160, 8, cpu->cs_sel);
    if (full) {
        ocerz_st(mc + OCERZ_MCTX_FULL_DS_OFF + 0, 8, OCERZ_SEL_USER_DS64);
        ocerz_st(mc + OCERZ_MCTX_FULL_DS_OFF + 8, 8, OCERZ_SEL_USER_DS64);
        ocerz_st(mc + OCERZ_MCTX_FULL_DS_OFF + 16, 8, OCERZ_SEL_USER_DS64);
        ocerz_st(mc + OCERZ_MCTX_FULL_DS_OFF + 24, 8, cpu->gs_base);
    }
    ocerz_st(mc + fpoff + OCERZ_FP_MXCSR_OFF, 4, cpu->mxcsr);
    for (int i = 0; i < 16; i++)
        ocerz_st128(mc + fpoff + OCERZ_FP_XMM_OFF + (uint64_t)i * 16, cpu->xmm[i]);
    for (int i = 0; i < 16; i++)
        ocerz_st128(mc + fpoff + OCERZ_FP_YMMH_OFF + (uint64_t)i * 16, cpu->ymmh[i]);

    uint64_t old_mask = cpu->sig_mask;
    ocerz_st(uc + 0, 4, old_on_stack ? 1u : 0u);
    ocerz_st(uc + 4, 4, (uint32_t)old_mask);
    ocerz_st(uc + 8, 8, cpu->sig_altstack_sp);
    ocerz_st(uc + 16, 8, cpu->sig_altstack_size);
    ocerz_st(uc + 24, 4, cpu->sig_on_stack ? 1u : 0u);
    ocerz_st(uc + 40, 8, mcsize);
    ocerz_st(uc + 48, 8, mc);
    ocerz_st(uc + 56, 8, cpu->gs_base);
    ocerz_st(uc + 64, 8, cpu->fs_base);
    ocerz_st(uc + 72, 8, OCERZ_UCTX_SEGBASE_COOKIE);

    ocerz_st(si + 0, 4, (uint32_t)sig);
    ocerz_st(si + 8, 4, (uint32_t)si_code);
    ocerz_st(si + 24, 8, fault_addr);

    cpu->gpr[OCERZ_RDI] = sa->handler;
    cpu->gpr[OCERZ_RDX] = (uint32_t)sig;
    cpu->gpr[OCERZ_RCX] = si;
    cpu->gpr[OCERZ_R8] = uc;
    cpu->gpr[OCERZ_R9] = uc;
    cpu->gpr[OCERZ_RSP] = newsp;
    cpu->rip = sa->tramp;
    cpu->mode32 = 0;
    cpu->cs_sel = OCERZ_SEL_USER_CS64;
    cpu->seg_sel[OCERZ_SREG_CS] = OCERZ_SEL_USER_CS64;
    if (use_alt)
        cpu->sig_on_stack = 1;
    cpu->sig_mask = old_mask | sa->mask;
    if (!(sa->flags & DARWIN_SA_NODEFER) && sig > 0)
        cpu->sig_mask |= 1ull << (sig - 1);
    sigmask_trace(cpu, sig == 30 ? "DELIVER-USR1" : "DELIVER", old_mask, cpu->sig_mask);
    return 1;
}

typedef __typeof__(((OcerzCPU *)0)->sysring[0]) SysRingEntry;
static SysRingEntry *g_bigring;
static uint32_t g_bigring_n, g_bigring_mask;
static void ocerz_bigring_push(OcerzCPU *cpu, const SysRingEntry *e);

static int deliver_async_signals(OcerzVM *vm, OcerzCPU *cpu, uint32_t taken)
{
    if (taken >> 1)
        __atomic_or_fetch(&cpu->sig_pending, (uint64_t)(taken >> 1), __ATOMIC_SEQ_CST);

    int n = 0;
    while (__atomic_load_n(&cpu->sig_pending, __ATOMIC_SEQ_CST) & ~cpu->sig_mask) {
        int s = __builtin_ctzll(__atomic_load_n(&cpu->sig_pending, __ATOMIC_SEQ_CST) & ~cpu->sig_mask) + 1;
        __atomic_and_fetch(&cpu->sig_pending, ~(1ull << (s - 1)), __ATOMIC_SEQ_CST);
        g_ocerz_deliver_src = 1;
        if (OCERZ_ENV_ON("OCERZ_ASIGLOG"))
            fprintf(stderr,
                    "ocerz: ASYNCSIG[%d] cpu#%u sig=%d rip=%#llx ic=%#llx\n",
                    (int)getpid(), cpu->cpu_number, s,
                    (unsigned long long)cpu->rip,
                    (unsigned long long)(vm ? vm->insn_count : 0));
        {
            __typeof__(cpu->sysring[0]) *e = &cpu->sysring[cpu->sysring_n++ % 24];
            e->t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            e->num = -s;
            e->a0 = cpu->rip;
            e->a1 = cpu->sig_mask;
            e->a2 = cpu->in_sighandler;
            e->ret = e->peek = e->peek2 = e->peek3 = e->peek4 = 0;
            ocerz_bigring_push(cpu, e);
        }
        if (ocerz_signal_deliver(cpu, s, 0, 0, 0)) {
            n++;
            cpu->sig_delivered[s]++;
            cpu->in_sighandler++;
            if (OCERZ_ENV_ON("OCERZ_SIGCTXLOG"))
                fprintf(stderr, "ocerz: SIGENTER[%d] cpu#%u sig=%d depth=%u handler-rip=%#llx rsp=%#llx\n",
                        (int)getpid(), cpu->cpu_number, s, cpu->in_sighandler,
                        (unsigned long long)cpu->rip, (unsigned long long)cpu->gpr[OCERZ_RSP]);
        }
    }
    return n;
}

static int guest_signal_ready(OcerzCPU *cpu)
{
    return (ocerz_peek_pending_async_sig() & async_accept(cpu->sig_mask)) ||
           (__atomic_load_n(&cpu->sig_pending, __ATOMIC_SEQ_CST) & ~cpu->sig_mask);
}

int ocerz_signal_before_syscall(OcerzCPU *cpu, uint64_t insn_rip)
{
    if (!guest_signal_ready(cpu))
        return 0;
    uint64_t resume = cpu->rip;
    cpu->rip = insn_rip;
    if (deliver_async_signals(cpu->vm, cpu, ocerz_take_pending_async_sig_mask(async_accept(cpu->sig_mask))))
        return 1;
    cpu->rip = resume;
    return 0;
}

static int sys_sigreturn(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    uint64_t uc = a[0];
    if ((uint32_t)a[1] == OCERZ_UC_SET_ALT_STACK || (uint32_t)a[1] == OCERZ_UC_RESET_ALT_STACK) {
        cpu->sig_on_stack = (uint32_t)a[1] == OCERZ_UC_SET_ALT_STACK;
        ret_ok(cpu, 0);
        return OCERZ_STEP_OK;
    }
    if (!uc) {
        ret_err(cpu, EINVAL);
        return OCERZ_STEP_OK;
    }
    uint64_t mc = ocerz_ld(uc + 48, 8);
    if (!mc) {
        ret_err(cpu, EINVAL);
        return OCERZ_STEP_OK;
    }
    if (cpu->in_sighandler) cpu->in_sighandler--;
    if (OCERZ_ENV_ON("OCERZ_SIGCTXLOG"))
        fprintf(stderr, "ocerz: SIGRET[%d] cpu#%u depth=%u -> rip=%#llx rsp=%#llx mask=%#x\n",
                (int)getpid(), cpu->cpu_number, cpu->in_sighandler,
                (unsigned long long)ocerz_ld(mc + 144, 8), (unsigned long long)ocerz_ld(mc + 72, 8),
                (unsigned)ocerz_ld(uc + 4, 4));
    uint64_t mcsize = ocerz_ld(uc + 40, 8);
    int full = mcsize >= OCERZ_MCTX_FULL_SIZE;
    uint64_t fpoff = full ? OCERZ_MCTX_FULL_FP_OFF : OCERZ_MCTX_FP_OFF;
    cpu->gpr[OCERZ_RAX] = ocerz_ld(mc + 16, 8);
    cpu->gpr[OCERZ_RBX] = ocerz_ld(mc + 24, 8);
    cpu->gpr[OCERZ_RCX] = ocerz_ld(mc + 32, 8);
    cpu->gpr[OCERZ_RDX] = ocerz_ld(mc + 40, 8);
    cpu->gpr[OCERZ_RDI] = ocerz_ld(mc + 48, 8);
    cpu->gpr[OCERZ_RSI] = ocerz_ld(mc + 56, 8);
    cpu->gpr[OCERZ_RBP] = ocerz_ld(mc + 64, 8);
    cpu->gpr[OCERZ_RSP] = ocerz_ld(mc + 72, 8);
    cpu->gpr[OCERZ_R8] = ocerz_ld(mc + 80, 8);
    cpu->gpr[OCERZ_R9] = ocerz_ld(mc + 88, 8);
    cpu->gpr[OCERZ_R10] = ocerz_ld(mc + 96, 8);
    cpu->gpr[OCERZ_R11] = ocerz_ld(mc + 104, 8);
    cpu->gpr[OCERZ_R12] = ocerz_ld(mc + 112, 8);
    cpu->gpr[OCERZ_R13] = ocerz_ld(mc + 120, 8);
    cpu->gpr[OCERZ_R14] = ocerz_ld(mc + 128, 8);
    cpu->gpr[OCERZ_R15] = ocerz_ld(mc + 136, 8);
    cpu->rip = ocerz_ld(mc + 144, 8);
    cpu->rflags = ocerz_ld(mc + 152, 8) | 0x2;
    for (int i = 0; i < 16; i++)
        cpu->xmm[i] = ocerz_ld128(mc + fpoff + OCERZ_FP_XMM_OFF + (uint64_t)i * 16);
    if (mcsize >= OCERZ_MCTX_SIZE) {
        for (int i = 0; i < 16; i++)
            cpu->ymmh[i] = ocerz_ld128(mc + fpoff + OCERZ_FP_YMMH_OFF + (uint64_t)i * 16);
        cpu->ymmh_all_zero = 0;
    }
    cpu->mxcsr = (uint32_t)ocerz_ld(mc + fpoff + OCERZ_FP_MXCSR_OFF, 4);
    ocerz_apply_mxcsr_round(cpu->mxcsr);
    {
        uint64_t before = cpu->sig_mask;
        cpu->sig_mask = (uint32_t)ocerz_ld(uc + 4, 4);
        sigmask_trace(cpu, "SIGRETURN", before, cpu->sig_mask);
    }

    {
        uint32_t cs = (uint32_t)ocerz_ld(mc + 160, 8);
        if (cs) {
            cpu->cs_sel = (uint16_t)cs;
            cpu->seg_sel[OCERZ_SREG_CS] = (uint16_t)cs;
            cpu->mode32 = (uint8_t)(!ocerz_ldt_is_long(cs) && ocerz_ldt_is_big(cs));
            if (cpu->mode32)
                cpu->rip = (uint32_t)cpu->rip;
        }
    }

    int restore_segbases =
        ocerz_ld(uc + 72, 8) == OCERZ_UCTX_SEGBASE_COOKIE;
    if (restore_segbases) {
        cpu->fs_base = ocerz_ld(uc + 64, 8);
        ocerz_st(uc + 72, 8, 0);
    }
    if (getenv("OCERZ_GSTRACE"))
        fprintf(stderr,
                "ocerz: GS sigreturn[%d] cpu#%u gs %#llx rip=%#llx%s\n",
                (int)getpid(), cpu->cpu_number,
                (unsigned long long)cpu->gs_base,
                (unsigned long long)cpu->rip,
                restore_segbases ? " (restored)" : " (unchanged)");
    cpu->sig_on_stack = (uint32_t)ocerz_ld(uc + 0, 4) != 0;
    return OCERZ_STEP_OK;
}

static const uint8_t native_sigtramp_code[] = {
    0x55, 0x48, 0x89, 0xe5, 0x48, 0x83, 0xe4, 0xf0, 0x48, 0x89, 0xf8, 0x4c,
    0x89, 0xc3, 0x4d, 0x89, 0xcc, 0x89, 0xd7, 0x48, 0x89, 0xce, 0x4c, 0x89,
    0xc2, 0xff, 0xd0, 0x48, 0x89, 0xdf, 0xbe, 0x1e, 0x00, 0x00, 0x00, 0x4c,
    0x89, 0xe2, 0xb8, 0xb8, 0x00, 0x00, 0x02, 0x0f, 0x05, 0x0f, 0x0b
};

static uint64_t g_native_sigtramp;
static pthread_mutex_t g_native_sigtramp_lock = PTHREAD_MUTEX_INITIALIZER;

uint64_t ocerz_native_sigtramp(struct OcerzVM *vm)
{
    (void)vm;
    uint64_t tramp = __atomic_load_n(&g_native_sigtramp, __ATOMIC_ACQUIRE);
    if (tramp)
        return tramp;
    pthread_mutex_lock(&g_native_sigtramp_lock);
    tramp = __atomic_load_n(&g_native_sigtramp, __ATOMIC_ACQUIRE);
    if (!tramp) {
        uint64_t page = ocerz_map_anywhere(OCERZ_GUEST_PAGE_SIZE, PROT_READ | PROT_WRITE);
        if (page) {
            memset(ocerz_g2h(page), 0xcc, OCERZ_GUEST_PAGE_SIZE);
            memcpy(ocerz_g2h(page), native_sigtramp_code, sizeof native_sigtramp_code);
            if (ocerz_protect(page, OCERZ_GUEST_PAGE_SIZE, PROT_READ | PROT_EXEC) == OCERZ_OK) {
                tramp = page;
                __atomic_store_n(&g_native_sigtramp, tramp, __ATOMIC_RELEASE);
            } else {
                ocerz_unmap(page, OCERZ_GUEST_PAGE_SIZE);
            }
        }
        if (!tramp)
            fprintf(stderr,
                    "ocerz: syscall: no read-only guest page could be set up for the native"
                    " signal trampoline, so no signal handler can be installed\n");
    }
    pthread_mutex_unlock(&g_native_sigtramp_lock);
    return tramp;
}

static int native_sig_settable(int sig)
{
    return sig > 0 && sig < DARWIN_NSIG && sig != SIGKILL && sig != SIGSTOP;
}

static int native_sigaction(OcerzVM *vm, int sig, const GuestSigact *nsa, uint64_t oact,
                            uint64_t *old_handler)
{
    uint64_t tramp = 0;
    if (nsa && !(tramp = ocerz_native_sigtramp(vm)))
        return ENOMEM;
    if (oact != 0)
        guest_sigact_store_user(oact, &guest_sigact[sig]);
    if (old_handler)
        *old_handler = guest_sigact[sig].handler;
    if (nsa)
        guest_sigact_install(sig, nsa->handler, tramp, (uint32_t)nsa->mask, nsa->flags);
    return 0;
}

int ocerz_guest_sigaction_user(struct OcerzVM *vm, OcerzCPU *cpu, int sig, uint64_t act,
                               uint64_t oact)
{
    if (!native_sig_settable(sig))
        return EINVAL;
    GuestSigact nsa = { .handler = 0, .tramp = 0, .mask = 0, .flags = 0 };
    if (act != 0) {
        nsa.handler = ocerz_ld(act, 8);
        nsa.mask = (uint32_t)ocerz_ld(act + 8, 4);
        nsa.flags = (uint32_t)ocerz_ld(act + 12, 4);
    }
    return native_sigaction(vm, sig, act != 0 ? &nsa : NULL, oact, NULL);
}

int ocerz_guest_signal(struct OcerzVM *vm, OcerzCPU *cpu, int sig, uint64_t handler,
                       uint64_t *old_handler)
{
    if (!native_sig_settable(sig))
        return EINVAL;
    GuestSigact nsa = { .handler = handler, .tramp = 0, .mask = 0, .flags = DARWIN_SA_RESTART };
    return native_sigaction(vm, sig, &nsa, 0, old_handler);
}

int ocerz_guest_sigprocmask(struct OcerzVM *vm, OcerzCPU *cpu, int how, uint64_t set,
                            uint64_t oset)
{
    guest_sigmask_apply(cpu, how, set, oset);
    return 0;
}

int ocerz_guest_sigaltstack(struct OcerzVM *vm, OcerzCPU *cpu, uint64_t ss, uint64_t oss)
{
    return guest_sigaltstack_apply(cpu, ss, oss);
}

uint32_t ocerz_guest_altstack_flags(const OcerzCPU *cpu)
{
    return guest_altstack_flags(cpu);
}

void ocerz_guest_set_onstack(OcerzCPU *cpu, int on)
{
    cpu->sig_on_stack = on != 0;
}

static int native_kill_host(mach_port_t port, int sig)
{
    uint64_t a[8] = { port, (uint64_t)sig, 0, 0, 0, 0, 0, 0 };
    int err = 0;
    uint64_t r = ocerz_host_syscall(328, a, NULL, &err);
    return err ? (int)r : 0;
}

int ocerz_guest_raise(struct OcerzVM *vm, OcerzCPU *cpu, int sig)
{
    if (sig < 0 || sig >= DARWIN_NSIG)
        return EINVAL;
    if (sig == 0)
        return 0;
    if (sig == 6)
        guest_abort_note(cpu);
    if (guest_selfkill_routed() && guest_self_signal(cpu, sig, 1) != GUEST_SELFSIG_HOST)
        return 0;
    return native_kill_host(pthread_mach_thread_np(pthread_self()), sig);
}

/* kill aimed at this process: a signal the guest catches or blocks is taken as
   raise takes it, and one that reaches the host, ignored or left to its default
   action, is sent to the process as the guest asked rather than to the calling
   thread, because only a process-directed signal is seen by a kqueue
   EVFILT_SIGNAL, which is what a dispatch signal source watches */
int ocerz_guest_kill_self(struct OcerzVM *vm, OcerzCPU *cpu, int sig)
{
    if (sig < 0 || sig >= DARWIN_NSIG)
        return EINVAL;
    if (sig == 0)
        return 0;
    if (sig == 6)
        guest_abort_note(cpu);
    if (guest_selfkill_routed() && guest_self_signal(cpu, sig, 1) != GUEST_SELFSIG_HOST)
        return 0;
    return kill(getpid(), sig) == 0 ? 0 : errno;
}

int ocerz_guest_pthread_kill(struct OcerzVM *vm, OcerzCPU *cpu, uint64_t thread, int sig)
{
    if (sig < 0 || sig > DARWIN_NSIG)
        return EINVAL;
    pthread_t target = (pthread_t)(uintptr_t)thread;
    if (target != NULL && pthread_equal(target, pthread_self()))
        return ocerz_guest_raise(vm, cpu, sig);
    mach_port_t port = target != NULL ? pthread_mach_thread_np(target) : MACH_PORT_NULL;
    uint64_t gpr[16], rip, rflags;
    if (port == MACH_PORT_NULL || ocerz_vm_thread_regs(port, gpr, &rip, &rflags) != 0)
        return ESRCH;
    if (sig == DARWIN_NSIG)
        return EINVAL;
    if (sig == 0)
        return 0;
    if (sig == 6)
        guest_abort_note(cpu);
    return native_kill_host(port, sig);
}

int ocerz_guest_deliver_pending(struct OcerzVM *vm, OcerzCPU *cpu)
{
    if (!guest_signal_ready(cpu))
        return 0;
    return deliver_async_signals(vm, cpu, ocerz_take_pending_async_sig_mask(async_accept(cpu->sig_mask))) > 0;
}

static int sys_sigpending(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    uint64_t set = a[0];
    if (set != 0)
        ocerz_st(set, 4, (uint32_t)cpu->sig_pending);
    ret_ok(cpu, 0);
    return OCERZ_STEP_OK;
}

static void disarm_guest_buffer(OcerzCPU *cpu, uint64_t gaddr, uint64_t len)
{
    if (!gaddr || !len || !ocerz_mem_armed_any())
        return;
    uint64_t pages[64];
    int n;
    while ((n = ocerz_mem_disarm_range(gaddr, gaddr + len, pages, 64)) > 0) {
        for (int i = 0; i < n; i++)
            ocerz_jit_invalidate_range(cpu->vm, pages[i], OCERZ_HOST_PAGE_SIZE);
        if (ENV_SET("OCERZ_CACHEPATCHLOG"))
            fprintf(stderr, "ocerz: ARMBUF[%d] gaddr=%#llx len=%#llx pages=%d rip=%#llx\n", (int)getpid(),
                    (unsigned long long)gaddr, (unsigned long long)len, n, (unsigned long long)cpu->rip);
        if (n < 64) break;
    }
}
static void disarm_guest_iov(OcerzCPU *cpu, uint64_t giov, uint64_t cnt)
{
    if (!giov || !ocerz_mem_armed_any())
        return;
    if (cnt > 1024) cnt = 1024;
    for (uint64_t k = 0; k < cnt; k++) {
        if (!ocerz_addr_readable(giov + k * 16 + 15)) break;
        disarm_guest_buffer(cpu, ocerz_ld(giov + k * 16, 8), ocerz_ld(giov + k * 16 + 8, 8));
    }
}

static int efault_disarm_retry(OcerzCPU *cpu, int num)
{
    uint64_t pages[64];
    int n, any = 0;
    while ((n = ocerz_mem_disarm_all(pages, 64)) > 0) {
        for (int i = 0; i < n; i++)
            ocerz_jit_invalidate_range(cpu->vm, pages[i], OCERZ_HOST_PAGE_SIZE);
        any = 1;
    }
    if (any && ENV_SET("OCERZ_CACHEPATCHLOG"))
        fprintf(stderr, "ocerz: ARMRETRY[%d] num=%d rip=%#llx\n", (int)getpid(), num,
                (unsigned long long)cpu->rip);
    return any;
}

static int unstick_kickable(int num)
{
    return (num >= 297 && num <= 309) || num == 312 ||
           num == 334 || num == 423 ||
           num == 363 || num == 369 || num == 374 || num == 375 ||
           num == 368 ||
           num == 515 || num == 544;
}

static uint64_t semwait_kick_retry(OcerzCPU *cpu, int num, uint64_t a[8], uint64_t *ret2, int *err, uint64_t t0)
{
    uint64_t r = EINTR;
    int64_t total = (int64_t)a[4] * 1000000000LL + (int64_t)(int32_t)a[5];
    while (*err && r == EINTR && !(cpu->sig_pending & ~cpu->sig_mask) && !ocerz_peek_pending_async_sig() &&
           !__atomic_load_n(&cpu->suspend_count, __ATOMIC_ACQUIRE) && !cpu->interrupt && !cpu->vm->exited) {
        if (a[3]) {
            int64_t left = total - (int64_t)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
            if (left <= 0)
                return ETIMEDOUT;
            a[4] = (uint64_t)(left / 1000000000LL);
            a[5] = (uint64_t)(left % 1000000000LL);
        }
        cpu->block_since_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        r = ocerz_host_syscall(num, a, ret2, err);
    }
    return r;
}

static int forward_with_scratch(OcerzCPU *cpu, int num, uint64_t a[8], int dual_ret)
{
    int err = 0;
    uint64_t ret2 = 0;
    cpu->block_nokick = 1;
    cpu->block_since_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t r = ocerz_host_syscall(num, a, &ret2, &err);
    if (err && r == EFAULT && efault_disarm_retry(cpu, num))
        r = ocerz_host_syscall(num, a, &ret2, &err);
    cpu->block_since_ns = 0;
    cpu->block_nokick = 0;
    if (err) {
        ret_err(cpu, r);
    } else if (dual_ret) {
        ret_ok2(cpu, r, ret2);
    } else {
        ret_ok(cpu, r);
    }
    return err ? (int)r : 0;
}

static int sys_iov(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8], int num)
{
    (void)vm;
    uint64_t giov = a[1];
    uint64_t cnt = a[2];
    if (cnt > OCERZ_IOV_MAX)
        cnt = OCERZ_IOV_MAX;
    struct ocerz_iovec scratch[OCERZ_IOV_MAX];
    if (cnt)
        memcpy(scratch, ocerz_g2h(giov), (size_t)cnt * sizeof scratch[0]);
    for (uint64_t i = 0; i < cnt; i++)
        if (scratch[i].iov_base)
            scratch[i].iov_base = (uint64_t)(uintptr_t)ocerz_g2h(scratch[i].iov_base);
    uint64_t fa[8] = { a[0], (uint64_t)(uintptr_t)scratch, a[2], 0, 0, 0, 0, 0 };
    forward_with_scratch(cpu, num, fa, 0);
    return OCERZ_STEP_OK;
}

static int sys_preadv_pwritev(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8], int num)
{
    (void)vm;
    uint64_t giov = a[1], cnt = a[2];
    if (cnt > OCERZ_IOV_MAX)
        cnt = OCERZ_IOV_MAX;
    struct ocerz_iovec scratch[OCERZ_IOV_MAX];
    if (cnt)
        memcpy(scratch, ocerz_g2h(giov), (size_t)cnt * sizeof scratch[0]);
    for (uint64_t i = 0; i < cnt; i++)
        if (scratch[i].iov_base)
            scratch[i].iov_base = (uint64_t)(uintptr_t)ocerz_g2h(scratch[i].iov_base);
    uint64_t fa[8] = { a[0], (uint64_t)(uintptr_t)scratch, a[2], a[3], 0, 0, 0, 0 };
    forward_with_scratch(cpu, num, fa, 0);
    return OCERZ_STEP_OK;
}
static int sys_preadv(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8]) { return sys_preadv_pwritev(vm, cpu, a, 540); }
static int sys_pwritev(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8]) { return sys_preadv_pwritev(vm, cpu, a, 541); }
static int sys_preadv_nc(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8]) { return sys_preadv_pwritev(vm, cpu, a, 542); }
static int sys_pwritev_nc(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8]) { return sys_preadv_pwritev(vm, cpu, a, 543); }

/* Threads waiting in sigsuspend, pause or sigwait, and the signals each will
   take: a signal the process sends itself goes to one of them, as the kernel
   gives a process-directed signal to a thread waiting for it. */
#define GUEST_WAITERS 64
static struct {
    OcerzCPU *cpu;
    uint64_t accept;
} g_guest_waiters[GUEST_WAITERS];
static pthread_mutex_t g_guest_waiters_lock = PTHREAD_MUTEX_INITIALIZER;

static void guest_waiter(OcerzCPU *cpu, uint64_t accept)
{
    pthread_mutex_lock(&g_guest_waiters_lock);
    int free_at = -1;
    for (int k = 0; k < GUEST_WAITERS; k++) {
        if (g_guest_waiters[k].cpu == cpu) {
            g_guest_waiters[k].accept = accept;
            if (!accept)
                g_guest_waiters[k].cpu = NULL;
            pthread_mutex_unlock(&g_guest_waiters_lock);
            return;
        }
        if (free_at < 0 && !g_guest_waiters[k].cpu)
            free_at = k;
    }
    if (accept && free_at >= 0) {
        g_guest_waiters[free_at].cpu = cpu;
        g_guest_waiters[free_at].accept = accept;
    }
    pthread_mutex_unlock(&g_guest_waiters_lock);
}

int ocerz_guest_post_to_waiter(int sig)
{
    if (sig <= 0 || sig > 64)
        return 0;
    uint64_t bit = 1ull << (sig - 1);
    int posted = 0;
    pthread_mutex_lock(&g_guest_waiters_lock);
    for (int k = 0; k < GUEST_WAITERS && !posted; k++) {
        if (g_guest_waiters[k].cpu && (g_guest_waiters[k].accept & bit)) {
            __atomic_or_fetch(&g_guest_waiters[k].cpu->sig_pending, bit, __ATOMIC_SEQ_CST);
            posted = 1;
        }
    }
    pthread_mutex_unlock(&g_guest_waiters_lock);
    return posted;
}

static int guest_suspend_wait(OcerzVM *vm, OcerzCPU *cpu, uint64_t suspend)
{
    uint64_t saved = cpu->sig_mask;
    guest_waiter(cpu, ~suspend & 0xffffffffull);
    cpu->sig_mask = suspend;
    cpu->block_nokick = 1;
    cpu->block_since_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    int caught = 0;
    for (;;) {
        __atomic_or_fetch(&cpu->sig_pending,
                          (uint64_t)(ocerz_take_pending_async_sig_mask(async_accept(suspend)) >> 1),
                          __ATOMIC_SEQ_CST);
        uint64_t ready = __atomic_load_n(&cpu->sig_pending, __ATOMIC_SEQ_CST) & ~suspend;
        if (ready) {
            caught = __builtin_ctzll(ready) + 1;
            break;
        }
        if (__atomic_load_n(&vm->exited, __ATOMIC_ACQUIRE) || cpu->interrupt)
            break;
        struct timespec ts = { 0, 2 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    guest_waiter(cpu, 0);
    cpu->block_since_ns = 0;
    cpu->block_nokick = 0;
    cpu->sig_mask = saved;
    if (caught)
        __atomic_and_fetch(&cpu->sig_pending, ~(1ull << (caught - 1)), __ATOMIC_SEQ_CST);
    return caught;
}

int ocerz_guest_sigsuspend(struct OcerzVM *vm, OcerzCPU *cpu, uint64_t mask)
{
    return guest_suspend_wait(vm, cpu, mask == UINT64_MAX ? cpu->sig_mask : (uint32_t)mask);
}

void ocerz_guest_deliver_now(OcerzCPU *cpu, int sig)
{
    g_ocerz_deliver_src = 1;
    ocerz_signal_deliver(cpu, sig, 0, 0, 0);
}

uint32_t ocerz_guest_sigpending(OcerzCPU *cpu)
{
    return (uint32_t)__atomic_load_n(&cpu->sig_pending, __ATOMIC_SEQ_CST);
}

int ocerz_guest_sigwait(struct OcerzVM *vm, OcerzCPU *cpu, uint32_t want)
{
    guest_waiter(cpu, want);
    cpu->block_nokick = 1;
    cpu->block_since_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    int got = 0;
    for (;;) {
        __atomic_or_fetch(&cpu->sig_pending,
                          (uint64_t)(ocerz_take_pending_async_sig_mask(want << 1) >> 1), __ATOMIC_SEQ_CST);
        uint32_t hit = (uint32_t)__atomic_load_n(&cpu->sig_pending, __ATOMIC_SEQ_CST) & want;
        if (hit) {
            got = __builtin_ctz(hit) + 1;
            __atomic_and_fetch(&cpu->sig_pending, ~(1ull << (got - 1)), __ATOMIC_SEQ_CST);
            break;
        }
        if (__atomic_load_n(&vm->exited, __ATOMIC_ACQUIRE) || cpu->interrupt)
            break;
        struct timespec ts = { 0, 2 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    guest_waiter(cpu, 0);
    cpu->block_since_ns = 0;
    cpu->block_nokick = 0;
    return got;
}

static int sys_sigsuspend(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    uint64_t saved = cpu->sig_mask;
    uint64_t suspend = (uint32_t)a[0];
    cpu->sig_mask = suspend;
    cpu->block_nokick = 1;
    cpu->block_since_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    int caught = 0;
    for (;;) {
        __atomic_or_fetch(&cpu->sig_pending,
                          (uint64_t)(ocerz_take_pending_async_sig_mask(async_accept(suspend)) >> 1),
                          __ATOMIC_SEQ_CST);
        uint64_t ready = __atomic_load_n(&cpu->sig_pending, __ATOMIC_SEQ_CST) & ~suspend;
        if (ready) {
            caught = __builtin_ctzll(ready) + 1;
            break;
        }
        if (__atomic_load_n(&vm->exited, __ATOMIC_ACQUIRE) || cpu->interrupt)
            break;
        struct timespec ts = { 0, 2 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    cpu->block_since_ns = 0;
    cpu->block_nokick = 0;
    cpu->sig_mask = saved;
    ret_err(cpu, 4);
    if (caught) {
        __atomic_and_fetch(&cpu->sig_pending, ~(1ull << (caught - 1)), __ATOMIC_SEQ_CST);
        g_ocerz_deliver_src = 1;
        ocerz_signal_deliver(cpu, caught, 0, 0, 0);
    }
    return OCERZ_STEP_OK;
}

static int sys_sigwait(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    uint64_t setp = a[0], sigp = a[1];
    uint32_t want = setp ? (uint32_t)ocerz_ld(setp, 4) : 0;
    cpu->block_nokick = 1;
    cpu->block_since_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    int got = 0;
    for (;;) {
        __atomic_or_fetch(&cpu->sig_pending,
                          (uint64_t)(ocerz_take_pending_async_sig_mask(want << 1) >> 1), __ATOMIC_SEQ_CST);
        uint32_t hit = (uint32_t)__atomic_load_n(&cpu->sig_pending, __ATOMIC_SEQ_CST) & want;
        if (hit) {
            got = __builtin_ctz(hit) + 1;
            __atomic_and_fetch(&cpu->sig_pending, ~(1ull << (got - 1)), __ATOMIC_SEQ_CST);
            break;
        }
        if (__atomic_load_n(&vm->exited, __ATOMIC_ACQUIRE) || cpu->interrupt)
            break;
        struct timespec ts = { 0, 2 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    cpu->block_since_ns = 0;
    cpu->block_nokick = 0;
    if (!got) {
        ret_err(cpu, 4);
        return OCERZ_STEP_OK;
    }
    if (sigp)
        ocerz_st(sigp, 4, (uint32_t)got);
    ret_ok(cpu, 0);
    return OCERZ_STEP_OK;
}

static int sys_identity_only(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8], int num, uint8_t mask)
{
    (void)vm;
    if (ocerz_guest_base != 0) {
        ret_err(cpu, ENOSYS);
        return OCERZ_STEP_OK;
    }
    uint64_t fa[8];
    memcpy(fa, a, sizeof fa);
    for (int i = 0; i < 8; i++)
        if ((mask & (1u << i)) && fa[i] != 0)
            fa[i] = (uint64_t)(uintptr_t)ocerz_g2h(fa[i]);
    forward_with_scratch(cpu, num, fa, 0);
    return OCERZ_STEP_OK;
}
static int sys_connectx(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8]) { return sys_identity_only(vm, cpu, a, 447, 0x00); }
static int sys_sendfile(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8]) { return sys_identity_only(vm, cpu, a, 337, 0x18); }
static int sys_recvmsg_x(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8]) { return sys_identity_only(vm, cpu, a, 480, 0x02); }
static int sys_sendmsg_x(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8]) { return sys_identity_only(vm, cpu, a, 481, 0x02); }

static int sys_semctl(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    int cmd = (int)a[2];
    int is_ptr = (cmd == 1 || cmd == 2 ||
                  cmd == 6 || cmd == 9 );
    uint64_t fa[8] = { a[0], a[1], a[2],
                       (is_ptr && a[3]) ? (uint64_t)(uintptr_t)ocerz_g2h(a[3]) : a[3],
                       0, 0, 0, 0 };
    forward_with_scratch(cpu, 254, fa, 0);
    return OCERZ_STEP_OK;
}

#define OCERZ_SHM_ATTACH_MAX 64

static struct {
    uint64_t gaddr;
    uint64_t size;
    void *host;
} g_shm_attach[OCERZ_SHM_ATTACH_MAX];
static pthread_mutex_t g_shm_lock = PTHREAD_MUTEX_INITIALIZER;

static int shm_slot_reserve(void)
{
    pthread_mutex_lock(&g_shm_lock);
    for (int i = 0; i < OCERZ_SHM_ATTACH_MAX; i++) {
        if (!g_shm_attach[i].host && !g_shm_attach[i].size) {
            g_shm_attach[i].size = 1;
            pthread_mutex_unlock(&g_shm_lock);
            return i;
        }
    }
    pthread_mutex_unlock(&g_shm_lock);
    return -1;
}

static void shm_slot_release(int slot)
{
    pthread_mutex_lock(&g_shm_lock);
    g_shm_attach[slot].gaddr = 0;
    g_shm_attach[slot].size = 0;
    g_shm_attach[slot].host = NULL;
    pthread_mutex_unlock(&g_shm_lock);
}

static int sys_shmat(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    int shmid = (int)a[0];
    uint64_t want = a[1];
    int flags = (int)a[2];

    struct shmid_ds ds;
    memset(&ds, 0, sizeof ds);
    if (shmctl(shmid, IPC_STAT, &ds) != 0) {
        ret_err(cpu, (uint64_t)errno);
        return OCERZ_STEP_OK;
    }
    uint64_t size = ((uint64_t)ds.shm_segsz + OCERZ_HOST_PAGE_SIZE - 1) &
                    ~(OCERZ_HOST_PAGE_SIZE - 1);
    if (size == 0) {
        ret_err(cpu, (uint64_t)EINVAL);
        return OCERZ_STEP_OK;
    }
    if (want) {
        if (flags & SHM_RND)
            want &= ~(OCERZ_HOST_PAGE_SIZE - 1);
        if (want & (OCERZ_HOST_PAGE_SIZE - 1)) {
            ret_err(cpu, (uint64_t)EINVAL);
            return OCERZ_STEP_OK;
        }
    }

    int slot = shm_slot_reserve();
    if (slot < 0) {
        ret_err(cpu, (uint64_t)EMFILE);
        return OCERZ_STEP_OK;
    }
    void *host = shmat(shmid, NULL, flags & SHM_RDONLY);
    if (host == (void *)-1) {
        int e = errno;
        shm_slot_release(slot);
        ret_err(cpu, (uint64_t)e);
        return OCERZ_STEP_OK;
    }

    int prot = (flags & SHM_RDONLY) ? PROT_READ : (PROT_READ | PROT_WRITE);
    uint64_t gaddr;
    if (want) {
        invalidate_guest_mapping(vm, want, size);
        if (ocerz_map_claim_region(want, size, prot) != OCERZ_OK) {
            shmdt(host);
            shm_slot_release(slot);
            ret_err(cpu, (uint64_t)ENOMEM);
            return OCERZ_STEP_OK;
        }
        gaddr = want;
    } else {
        gaddr = ocerz_map_donate(size);
        if (!gaddr) {
            shmdt(host);
            shm_slot_release(slot);
            ret_err(cpu, (uint64_t)ENOMEM);
            return OCERZ_STEP_OK;
        }
        invalidate_guest_mapping(vm, gaddr, size);
    }

    mach_vm_address_t host_dst = (mach_vm_address_t)(uintptr_t)ocerz_g2h(gaddr);
    mach_vm_address_t dst = host_dst;
    vm_prot_t curp = 0, maxp = 0;
    ocerz_jit_require_ordered(vm);
    kern_return_t kr = mach_vm_remap(mach_task_self(), &dst, size, 0,
                                     VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                     mach_task_self(),
                                     (mach_vm_address_t)(uintptr_t)host, FALSE,
                                     &curp, &maxp, VM_INHERIT_SHARE);
    if (kr != KERN_SUCCESS || dst != host_dst) {
        ocerz_unmap(gaddr, size);
        shmdt(host);
        shm_slot_release(slot);
        ret_err(cpu, (uint64_t)ENOMEM);
        return OCERZ_STEP_OK;
    }
    if (prot == PROT_READ)
        ocerz_protect(gaddr, size, PROT_READ);

    pthread_mutex_lock(&g_shm_lock);
    g_shm_attach[slot].gaddr = gaddr;
    g_shm_attach[slot].size = size;
    g_shm_attach[slot].host = host;
    pthread_mutex_unlock(&g_shm_lock);

    if (vm->strace)
        fprintf(stderr, "ocerz: shmat id=%d size=%#llx host=%p -> guest=%#llx\n",
                shmid, (unsigned long long)size, host,
                (unsigned long long)gaddr);
    ret_ok(cpu, gaddr);
    return OCERZ_STEP_OK;
}

static int sys_shmdt(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    uint64_t gaddr = a[0];
    void *host = NULL;
    uint64_t size = 0;
    pthread_mutex_lock(&g_shm_lock);
    for (int i = 0; i < OCERZ_SHM_ATTACH_MAX; i++) {
        if (g_shm_attach[i].host && g_shm_attach[i].gaddr == gaddr) {
            host = g_shm_attach[i].host;
            size = g_shm_attach[i].size;
            g_shm_attach[i].gaddr = 0;
            g_shm_attach[i].size = 0;
            g_shm_attach[i].host = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&g_shm_lock);
    if (!host) {
        ret_err(cpu, (uint64_t)EINVAL);
        return OCERZ_STEP_OK;
    }
    invalidate_guest_mapping(vm, gaddr, size);
    ocerz_unmap(gaddr, size);
    shmdt(host);
    ret_ok(cpu, 0);
    return OCERZ_STEP_OK;
}

static int sys_readv(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    return sys_iov(vm, cpu, a, 120);
}

static int sys_writev(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    return sys_iov(vm, cpu, a, 121);
}

static int sys_msg(OcerzCPU *cpu, uint64_t a[8], int num, int is_send)
{
    uint64_t gmsg = a[1];
    if (!gmsg) {
        ret_err(cpu, EFAULT);
        return OCERZ_STEP_OK;
    }
    int iovlen = (int)(int32_t)ocerz_ld(gmsg + 24, 4);
    if (iovlen < 0)
        iovlen = 0;
    if (iovlen > OCERZ_IOV_MAX)
        iovlen = OCERZ_IOV_MAX;
    uint64_t giov = ocerz_ld(gmsg + 16, 8);
    struct ocerz_iovec iovs[OCERZ_IOV_MAX];
    for (int i = 0; i < iovlen; i++) {
        uint64_t base = ocerz_ld(giov + (uint64_t)i * 16, 8);
        uint64_t len = ocerz_ld(giov + (uint64_t)i * 16 + 8, 8);
        iovs[i].iov_base = base ? (uint64_t)(uintptr_t)ocerz_g2h(base) : 0;
        iovs[i].iov_len = len;
    }
    uint64_t gname = ocerz_ld(gmsg + 0, 8);
    uint64_t gctrl = ocerz_ld(gmsg + 32, 8);
    struct msghdr h;
    memset(&h, 0, sizeof h);
    h.msg_name = gname ? ocerz_g2h(gname) : NULL;
    h.msg_namelen = (socklen_t)ocerz_ld(gmsg + 8, 4);
    h.msg_iov = (struct iovec *)iovs;
    h.msg_iovlen = iovlen;
    h.msg_control = gctrl ? ocerz_g2h(gctrl) : NULL;
    h.msg_controllen = (socklen_t)ocerz_ld(gmsg + 40, 4);
    h.msg_flags = (int)(int32_t)ocerz_ld(gmsg + 44, 4);

    uint64_t fa[8] = { a[0], (uint64_t)(uintptr_t)&h, a[2], 0, 0, 0, 0, 0 };
    int err = 0;
    uint64_t ret2 = 0;
    cpu->block_nokick = 1;
    cpu->block_since_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t r = ocerz_host_syscall(num, fa, &ret2, &err);
    cpu->block_since_ns = 0;
    cpu->block_nokick = 0;
    if (err) {
        ret_err(cpu, r);
        return OCERZ_STEP_OK;
    }
    if (!is_send) {
        ocerz_st(gmsg + 8, 4, h.msg_namelen);
        ocerz_st(gmsg + 40, 4, h.msg_controllen);
        ocerz_st(gmsg + 44, 4, (uint32_t)h.msg_flags);
    }
    {
        static int mlog = -1;
        if (mlog < 0) mlog = getenv("OCERZ_MSGLOG") ? 1 : 0;
        if (mlog) {
            int cfd = -1, ctype = 0;
            if (h.msg_control && h.msg_controllen >= 16) {
                ctype = (int)ocerz_ld(gctrl + 8, 4);
                cfd = (int)ocerz_ld(gctrl + 12, 4);
            }
            unsigned data0 = 0;
            if (iovlen > 0 && iovs[0].iov_base && r >= 4)
                data0 = *(const unsigned *)(uintptr_t)iovs[0].iov_base;
            fprintf(stderr, "ocerz: %s[%d] cpu#%u fd=%d ret=%lld ctrl=%u cmsgtype=%d cmsgfd=%d data0=%#x\n",
                    is_send ? "SENDMSG" : "RECVMSG", (int)getpid(), cpu->cpu_number,
                    (int)a[0], (long long)r, (unsigned)h.msg_controllen, ctype, cfd, data0);
        }
    }
    ret_ok(cpu, r);
    return OCERZ_STEP_OK;
}

static int sys_recvmsg(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    return sys_msg(cpu, a, 27, 0);
}

static int sys_sendmsg(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    return sys_msg(cpu, a, 28, 1);
}

static int sys_recvmsg_nocancel(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    return sys_msg(cpu, a, 401, 0);
}

static int sys_sendmsg_nocancel(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    return sys_msg(cpu, a, 402, 1);
}

static int sys_ioctl(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    uint64_t arg = a[2];
    uint64_t fa[8] = { a[0], a[1], arg ? (uint64_t)(uintptr_t)ocerz_g2h(arg) : 0, 0, 0, 0, 0, 0 };
    forward_with_scratch(cpu, 54, fa, 0);
    return OCERZ_STEP_OK;
}

static int sys_fcntl(OcerzVM *vm, OcerzCPU *cpu, uint64_t a[8])
{
    (void)vm;
    int cmd = (int)a[1];
    uint64_t fa[8] = { a[0], a[1], a[2], 0, 0, 0, 0, 0 };
    if (ocerz_fcntl_ptr_cmd(cmd) && a[2] != 0)
        fa[2] = (uint64_t)(uintptr_t)ocerz_g2h(a[2]);
    forward_with_scratch(cpu, 92, fa, 0);
    return OCERZ_STEP_OK;
}

static const ocerz_bsd_entry bsd_table[OCERZ_BSD_MAX] = {
    [1]   = { "exit",        1, 0x00, 0, sys_exit },
    [2]   = { "fork",        0, 0x00, 0, sys_fork },
    [3]   = { "read",        3, 0x02, 0, NULL },
    [4]   = { "write",       3, 0x02, 0, NULL },
    [5]   = { "open",        3, 0x01, 0, NULL },
    [6]   = { "close",       1, 0x00, 0, NULL },
    [7]   = { "wait4",       4, 0x0a, 0, NULL },
    [10]  = { "unlink",      1, 0x01, 0, NULL },
    [12]  = { "chdir",       1, 0x01, 0, NULL },
    [13]  = { "fchdir",      1, 0x00, 0, NULL },
    [15]  = { "chmod",       3, 0x01, 0, NULL },
    [16]  = { "chown",       3, 0x01, 0, NULL },
    [20]  = { "getpid",      0, 0x00, 0, NULL },
    [23]  = { "setuid",      1, 0x00, 0, NULL },
    [24]  = { "getuid",      0, 0x00, 0, NULL },
    [25]  = { "geteuid",     0, 0x00, 0, NULL },
    [26]  = { "ptrace",      4, 0x00, 0, sys_unsupported },
    [27]  = { "recvmsg",     3, 0x00, 0, sys_recvmsg },
    [28]  = { "sendmsg",     3, 0x00, 0, sys_sendmsg },
    [29]  = { "recvfrom",    6, 0x32, 0, NULL },
    [30]  = { "accept",      3, 0x06, 0, NULL },
    [31]  = { "getpeername", 3, 0x06, 0, NULL },
    [32]  = { "getsockname", 3, 0x06, 0, NULL },
    [33]  = { "access",      2, 0x01, 0, NULL },
    [34]  = { "chflags",     2, 0x01, 0, NULL },
    [35]  = { "fchflags",    2, 0x00, 0, NULL },
    [36]  = { "sync",        0, 0x00, 0, NULL },
    [37]  = { "kill",        2, 0x00, 0, NULL },
    [39]  = { "getppid",     0, 0x00, 0, NULL },
    [41]  = { "dup",         1, 0x00, 0, NULL },
    [42]  = { "pipe",        0, 0x00, 1, NULL },
    [43]  = { "getegid",     0, 0x00, 0, NULL },
    [46]  = { "sigaction",   3, 0x06, 0, sys_sigaction },
    [47]  = { "getgid",      0, 0x00, 0, NULL },
    [48]  = { "sigprocmask", 3, 0x06, 0, sys_sigprocmask },
    [49]  = { "getlogin",    2, 0x01, 0, NULL },
    [50]  = { "setlogin",    1, 0x01, 0, NULL },
    [52]  = { "sigpending",  1, 0x01, 0, sys_sigpending },
    [53]  = { "sigaltstack", 2, 0x03, 0, sys_sigaltstack },
    [184] = { "sigreturn",   2, 0x00, 0, sys_sigreturn },
    [54]  = { "ioctl",       3, 0x04, 0, sys_ioctl },
    [57]  = { "symlink",     2, 0x03, 0, NULL },
    [58]  = { "readlink",    3, 0x03, 0, NULL },
    [59]  = { "execve",      3, 0x00, 0, sys_execve },
    [60]  = { "umask",       1, 0x00, 0, NULL },
    [65]  = { "msync",       3, 0x01, 0, NULL },
    [73]  = { "munmap",      2, 0x00, 0, sys_munmap },
    [74]  = { "mprotect",    3, 0x00, 0, sys_mprotect },
    [75]  = { "madvise",     3, 0x00, 0, sys_madvise },
    [79]  = { "getgroups",   2, 0x02, 0, NULL },
    [80]  = { "setgroups",   2, 0x02, 0, NULL },
    [81]  = { "getpgrp",     0, 0x00, 0, NULL },
    [82]  = { "setpgid",     2, 0x00, 0, NULL },
    [89]  = { "getdtablesize", 0, 0x00, 0, NULL },
    [90]  = { "dup2",        2, 0x00, 0, NULL },
    [92]  = { "fcntl",       3, 0x00, 0, sys_fcntl },
    [93]  = { "select",      5, 0x1e, 0, NULL },
    [95]  = { "fsync",       1, 0x00, 0, NULL },
    [96]  = { "setpriority", 3, 0x00, 0, NULL },
    [97]  = { "socket",      3, 0x00, 0, NULL },
    [98]  = { "connect",     3, 0x02, 0, NULL },
    [100] = { "getpriority", 2, 0x00, 0, NULL },
    [104] = { "bind",        3, 0x02, 0, NULL },
    [105] = { "setsockopt",  5, 0x08, 0, NULL },
    [106] = { "listen",      2, 0x00, 0, NULL },
    [116] = { "gettimeofday",3, 0x07, 0, sys_gettimeofday },
    [117] = { "getrusage",   2, 0x02, 0, NULL },
    [118] = { "getsockopt",  5, 0x18, 0, NULL },
    [120] = { "readv",       3, 0x00, 0, sys_readv },
    [121] = { "writev",      3, 0x00, 0, sys_writev },
    [123] = { "fchown",      3, 0x00, 0, NULL },
    [124] = { "fchmod",      2, 0x00, 0, NULL },
    [128] = { "rename",      2, 0x03, 0, NULL },
    [139] = { "futimes",     2, 0x02, 0, NULL },
    [133] = { "sendto",      6, 0x12, 0, NULL },
    [134] = { "shutdown",    2, 0x00, 0, NULL },
    [135] = { "socketpair",  4, 0x08, 0, NULL },
    [136] = { "mkdir",       2, 0x01, 0, NULL },
    [137] = { "rmdir",       1, 0x01, 0, NULL },
    [138] = { "utimes",      2, 0x03, 0, NULL },
    [140] = { "adjtime",     2, 0x03, 0, NULL },
    [142] = { "gethostuuid", 2, 0x03, 0, NULL },
    [147] = { "setsid",      0, 0x00, 0, NULL },
    [151] = { "getpgid",     1, 0x00, 0, NULL },
    [153] = { "pread",       4, 0x02, 0, NULL },
    [154] = { "pwrite",      4, 0x02, 0, NULL },
    [169] = { "csops",       4, 0x04, 0, NULL },
    [170] = { "csops_audittoken", 5, 0x14, 0, NULL },
    [180] = { "kdebug_trace", 5, 0x00, 0, NULL },
    [191] = { "pathconf",    2, 0x01, 0, NULL },
    [192] = { "fpathconf",   2, 0x00, 0, NULL },
    [194] = { "getrlimit",   2, 0x02, 0, NULL },
    [195] = { "setrlimit",   2, 0x02, 0, NULL },
    [197] = { "mmap",        6, 0x00, 0, sys_mmap },
    [199] = { "lseek",       3, 0x00, 0, NULL },
    [200] = { "truncate",    2, 0x01, 0, NULL },
    [201] = { "ftruncate",   2, 0x00, 0, NULL },
    [202] = { "sysctl",      6, 0x1d, 0, sys_sysctl },
    [216] = { "open_dprotected_np", 5, 0x01, 0, NULL },
    [220] = { "getattrlist", 5, 0x07, 0, NULL },
    [228] = { "fgetattrlist", 5, 0x06, 0, NULL },
    [229] = { "fsetattrlist", 5, 0x06, 0, NULL },
    [230] = { "poll",        3, 0x01, 0, NULL },
    [234] = { "getxattr",    6, 0x07, 0, NULL },
    [466] = { "faccessat",   4, 0x02, 0, NULL },
    [476] = { "getattrlistat", 6, 0x0e, 0, NULL },
    [235] = { "fgetxattr",   6, 0x06, 0, NULL },
    [236] = { "setxattr",    6, 0x07, 0, NULL },
    [237] = { "fsetxattr",   6, 0x06, 0, NULL },
    [238] = { "removexattr", 3, 0x03, 0, NULL },
    [239] = { "fremovexattr",3, 0x02, 0, NULL },
    [240] = { "listxattr",   4, 0x03, 0, NULL },
    [241] = { "flistxattr",  4, 0x02, 0, NULL },
    [244] = { "posix_spawn", 5, 0x00, 0, sys_posix_spawn },
    [266] = { "shm_open",    3, 0x01, 0, NULL },
    [267] = { "shm_unlink",  1, 0x01, 0, NULL },
    [268] = { "sem_open",    4, 0x01, 0, NULL },
    [269] = { "sem_close",   1, 0x00, 0, NULL },
    [270] = { "sem_unlink",  1, 0x01, 0, NULL },
    [271] = { "sem_wait",    1, 0x00, 0, NULL },
    [272] = { "sem_trywait", 1, 0x00, 0, NULL },
    [273] = { "sem_post",    1, 0x00, 0, NULL },
    [274] = { "sysctlbyname",6, 0x1d, 0, sys_sysctlbyname },
    [381] = { "__mac_syscall", 3, 0x05, 0, sys_mac_syscall },
    [483] = { "csrctl", 3, 0x02, 0, NULL },
    [441] = { "guarded_open_np", 5, 0x03, 0, NULL },
    [442] = { "guarded_close_np", 2, 0x02, 0, NULL },
    [443] = { "guarded_kqueue_np", 2, 0x01, 0, NULL },
    [444] = { "change_fdguard_np", 6, 0x2a, 0, NULL },
    [484] = { "guarded_open_dprotected_np", 7, 0x03, 0, NULL },
    [486] = { "guarded_pwrite_np", 5, 0x06, 0, NULL },
    [131] = { "flock", 2, 0x00, 0, NULL },
    [501] = { "necp_open", 1, 0x00, 0, NULL },
    [502] = { "necp_client_action", 6, 0x14, 0, NULL },

    [494] = { "persona", 5, 0x1c, 0, NULL },
    [524] = { "setattrlistat", 6, 0x0e, 0, NULL },
    [521] = { "abort_with_payload", 6, 0x04, 0, sys_abort_payload },
    [283] = { "fchmod_extended", 5, 0x10, 0, NULL },
    [286] = { "gettid",      2, 0x03, 0, NULL },
    [294] = { "shared_region_check_np", 1, 0x01, 0, sys_shared_region_check_np },
    [322] = { "iopolicysys", 2, 0x02, 0, NULL },
    [327] = { "issetugid",   0, 0x00, 0, NULL },
    [336] = { "proc_info",   6, 0x10, 0, NULL },
    [338] = { "stat64",      2, 0x03, 0, NULL },
    [339] = { "fstat64",     2, 0x02, 0, NULL },
    [340] = { "lstat64",     2, 0x03, 0, NULL },
    [341] = { "stat64_extended",  4, 0x0f, 0, NULL },
    [342] = { "lstat64_extended", 4, 0x0f, 0, NULL },
    [343] = { "fstat64_extended", 4, 0x0e, 0, NULL },
    [344] = { "getdirentries64", 4, 0x0a, 0, NULL },
    [345] = { "statfs64",    2, 0x03, 0, NULL },
    [346] = { "fstatfs64",   2, 0x02, 0, NULL },
    [347] = { "getfsstat64", 3, 0x01, 0, NULL },
    [350] = { "audit",        2, 0x01, 0, NULL },
    [351] = { "auditon",      3, 0x02, 0, NULL },
    [353] = { "getauid",      1, 0x01, 0, NULL },
    [357] = { "getaudit_addr", 2, 0x01, 0, NULL },
    [358] = { "setaudit_addr", 2, 0x01, 0, NULL },
    [359] = { "auditctl",     1, 0x01, 0, NULL },
    [360] = { "bsdthread_create", 5, 0x00, 0, sys_bsdthread_create },
    [361] = { "bsdthread_terminate", 4, 0x00, 0, sys_bsdthread_terminate },
    [362] = { "kqueue",      0, 0x00, 0, NULL },
    [363] = { "kevent",      6, 0x2a, 0, NULL },
    [366] = { "bsdthread_register", 7, 0x00, 0, sys_bsdthread_register },
    [367] = { "workq_open",  0, 0x00, 0, sys_workq_stub },
    [368] = { "workq_kernreturn", 4, 0x00, 0, sys_workq_kernreturn },
    [372] = { "thread_selfid", 0, 0x00, 0, NULL },
    [328] = { "__pthread_kill", 2, 0x00, 0, sys_pthread_kill },
    [329] = { "__pthread_sigmask", 3, 0x06, 0, sys_sigprocmask },
    [331] = { "__disable_threadsignal", 1, 0x00, 0, sys_workq_stub },

    [332] = { "__pthread_markcancel", 1, 0x00, 0, sys_workq_stub },
    [333] = { "__pthread_canceled", 1, 0x00, 0, NULL },
    [334] = { "__semwait_signal", 6, 0x00, 0, NULL },
    [374] = { "kevent_qos",  8, 0x00, 0, sys_kevent_qos },
    [375] = { "kevent_id",   6, 0x00, 0, sys_kevent_id },
    [406] = { "fcntl_nocancel", 3, 0x00, 0, sys_fcntl },
    [409] = { "connect_nocancel", 3, 0x02, 0, NULL },
    [478] = { "bsdthread_ctl", 4, 0x00, 0, sys_bsdthread_ctl },
    [515] = { "ulock_wait",  4, 0x02, 0, NULL },
    [516] = { "ulock_wake",  3, 0x02, 0, NULL },
    [544] = { "ulock_wait2", 5, 0x02, 0, NULL },
    [301] = { "psynch_mutexwait", 5, 0x01, 0, NULL },
    [302] = { "psynch_mutexdrop", 5, 0x01, 0, NULL },
    [303] = { "psynch_cvbroad",   7, 0x11, 0, NULL },
    [304] = { "psynch_cvsignal",  7, 0x11, 0, NULL },
    [305] = { "psynch_cvwait",    8, 0x09, 0, NULL },
    [297] = { "psynch_rw_longrdlock", 5, 0x01, 0, NULL },
    [298] = { "psynch_rw_yieldwrlock", 5, 0x01, 0, NULL },
    [299] = { "psynch_rw_downgrade", 5, 0x01, 0, NULL },
    [300] = { "psynch_rw_upgrade", 5, 0x01, 0, NULL },
    [306] = { "psynch_rw_rdlock",  5, 0x01, 0, NULL },
    [307] = { "psynch_rw_wrlock",  5, 0x01, 0, NULL },
    [308] = { "psynch_rw_unlock",  5, 0x01, 0, NULL },
    [309] = { "psynch_rw_unlock2", 5, 0x01, 0, NULL },
    [310] = { "getsid",       1, 0x00, 0, NULL },
    [312] = { "psynch_cvclrprepost", 7, 0x01, 0, NULL },
    [313] = { "aio_fsync",    2, 0x02, 0, NULL },
    [529] = { "os_fault_with_payload", 6, 0x14, 0, NULL },
    [394] = { "pselect",        6, 0x3e, 0, NULL },
    [530] = { "kqueue_workloop_ctl", 4, 0x04, 0, NULL },
    [395] = { "pselect_nocancel", 6, 0x3e, 0, NULL },
    [396] = { "read_nocancel",  3, 0x02, 0, NULL },
    [397] = { "write_nocancel", 3, 0x02, 0, NULL },
    [398] = { "open_nocancel",  3, 0x01, 0, NULL },
    [399] = { "close_nocancel", 1, 0x00, 0, NULL },
    [401] = { "recvmsg_nocancel", 3, 0x00, 0, sys_recvmsg_nocancel },
    [402] = { "sendmsg_nocancel", 3, 0x00, 0, sys_sendmsg_nocancel },
    [403] = { "recvfrom_nocancel", 6, 0x32, 0, NULL },
    [404] = { "accept_nocancel", 3, 0x06, 0, NULL },
    [407] = { "select_nocancel", 5, 0x1e, 0, NULL },
    [413] = { "sendto_nocancel", 6, 0x12, 0, NULL },
    [414] = { "pread_nocancel", 4, 0x02, 0, NULL },
    [415] = { "pwrite_nocancel",4, 0x02, 0, NULL },
    [411] = { "readv_nocancel", 3, 0x00, 0, sys_readv },
    [412] = { "writev_nocancel",3, 0x00, 0, sys_writev },
    [417] = { "poll_nocancel", 3, 0x01, 0, NULL },
    [420] = { "sem_wait_nocancel", 1, 0x00, 0, NULL },
    [423] = { "__semwait_signal_nocancel", 6, 0x00, 0, NULL },
    [427] = { "fsgetpath",   4, 0x05, 0, NULL },
    [428] = { "audit_session_self", 0, 0x00, 0, NULL },
    [430] = { "fileport_makeport", 2, 0x02, 0, NULL },
    [431] = { "fileport_makefd", 1, 0x00, 0, NULL },
    [83]  = { "setitimer", 3, 0x06, 0, NULL },
    [86]  = { "getitimer", 2, 0x02, 0, NULL },
    [539] = { "task_read_for_pid", 3, 0x04, 0, NULL },
    [538] = { "task_inspect_for_pid", 3, 0x04, 0, NULL },
    [188] = { "stat",        2, 0x03, 0, NULL },
    [189] = { "fstat",       2, 0x02, 0, NULL },
    [190] = { "lstat",       2, 0x03, 0, NULL },
    [157] = { "statfs",      2, 0x03, 0, NULL },
    [158] = { "fstatfs",     2, 0x02, 0, NULL },
    [18]  = { "getfsstat",   3, 0x01, 0, NULL },
    [196] = { "getdirentries", 4, 0x0a, 0, NULL },
    [469] = { "fstatat",     4, 0x06, 0, NULL },
    [9]   = { "link",        2, 0x03, 0, NULL },
    [14]  = { "mknod",       3, 0x01, 0, NULL },
    [61]  = { "chroot",      1, 0x01, 0, NULL },
    [364] = { "lchown",      3, 0x01, 0, NULL },
    [471] = { "linkat",      5, 0x0a, 0, NULL },
    [474] = { "symlinkat",   3, 0x05, 0, NULL },
    [553] = { "mkfifoat",    3, 0x02, 0, NULL },
    [554] = { "mknodat",     4, 0x02, 0, NULL },
    [187] = { "fdatasync",   1, 0x00, 0, NULL },
    [400] = { "wait4_nocancel",   4, 0x0a, 0, NULL },
    [405] = { "msync_nocancel",   3, 0x01, 0, NULL },
    [408] = { "fsync_nocancel",   1, 0x00, 0, NULL },
    [173] = { "waitid",      4, 0x04, 0, NULL },
    [416] = { "waitid_nocancel", 4, 0x04, 0, NULL },
    [540] = { "preadv",      4, 0x00, 0, sys_preadv },
    [541] = { "pwritev",     4, 0x00, 0, sys_pwritev },
    [542] = { "preadv_nocancel",  4, 0x00, 0, sys_preadv_nc },
    [543] = { "pwritev_nocancel", 4, 0x00, 0, sys_pwritev_nc },
    [203] = { "mlock",       2, 0x01, 0, NULL },
    [204] = { "munlock",     2, 0x01, 0, NULL },
    [324] = { "mlockall",    1, 0x00, 0, NULL },
    [325] = { "munlockall",  1, 0x00, 0, NULL },
    [78]  = { "mincore",     3, 0x05, 0, NULL },
    [250] = { "minherit",    3, 0x01, 0, NULL },
    [534] = { "memorystatus_available_memory", 2, 0x00, 0, NULL },
    [126] = { "setreuid",    2, 0x00, 0, NULL },
    [127] = { "setregid",    2, 0x00, 0, NULL },
    [181] = { "setgid",      1, 0x00, 0, NULL },
    [182] = { "setegid",     1, 0x00, 0, NULL },
    [183] = { "seteuid",     1, 0x00, 0, NULL },
    [285] = { "settid",      2, 0x00, 0, NULL },
    [66]  = { "vfork",       0, 0x00, 0, sys_fork },
    [148] = { "pipe2",       2, 0x01, 0, NULL },
    [149] = { "dup3",        3, 0x00, 0, NULL },
    [369] = { "kevent64",    7, 0x4a, 0, NULL },
    [111] = { "sigsuspend",  1, 0x00, 0, sys_sigsuspend },
    [410] = { "sigsuspend_nocancel", 1, 0x00, 0, sys_sigsuspend },
    [330] = { "__sigwait",   2, 0x00, 0, sys_sigwait },
    [422] = { "__sigwait_nocancel", 2, 0x00, 0, sys_sigwait },
    [255] = { "semget",      3, 0x00, 0, NULL },
    [256] = { "semop",       3, 0x02, 0, NULL },
    [254] = { "semctl",      4, 0x00, 0, sys_semctl },
    [265] = { "shmget",      3, 0x00, 0, NULL },
    [262] = { "shmat",       3, 0x00, 0, sys_shmat },
    [264] = { "shmdt",       1, 0x00, 0, sys_shmdt },
    [263] = { "shmctl",      3, 0x04, 0, NULL },
    [259] = { "msgget",      2, 0x00, 0, NULL },
    [258] = { "msgctl",      3, 0x04, 0, NULL },
    [260] = { "msgsnd",      4, 0x02, 0, NULL },
    [261] = { "msgrcv",      5, 0x02, 0, NULL },
    [132] = { "mkfifo",      2, 0x01, 0, NULL },
    [221] = { "setattrlist", 5, 0x07, 0, NULL },
    [245] = { "ffsctl",      4, 0x04, 0, NULL },
    [165] = { "quotactl",    4, 0x09, 0, NULL },
    [447] = { "connectx",    7, 0x00, 0, sys_connectx },
    [448] = { "disconnectx", 3, 0x00, 0, NULL },
    [337] = { "sendfile",    6, 0x00, 0, sys_sendfile },
    [480] = { "recvmsg_x",   4, 0x00, 0, sys_recvmsg_x },
    [481] = { "sendmsg_x",   4, 0x00, 0, sys_sendmsg_x },
    [461] = { "getattrlistbulk", 5, 0x06, 0, NULL },
    [463] = { "openat",      4, 0x02, 0, NULL },
    [464] = { "openat_nocancel", 4, 0x02, 0, NULL },
    [470] = { "fstatat64",   4, 0x06, 0, NULL },
    [472] = { "unlinkat",    3, 0x02, 0, NULL },
    [473] = { "readlinkat",  4, 0x06, 0, NULL },
    [475] = { "mkdirat",     3, 0x02, 0, NULL },
    [500] = { "getentropy",  2, 0x01, 0, NULL },
    [56]  = { "revoke",      1, 0x01, 0, NULL },
    [178] = { "kdebug_trace_string", 3, 0x04, 0, NULL },
    [179] = { "kdebug_trace64", 5, 0x00, 0, NULL },
    [186] = { "thread_selfcounts", 3, 0x02, 0, NULL },
    [217] = { "fsgetpath_ext", 5, 0x05, 0, NULL },
    [218] = { "openat_dprotected_np", 7, 0x02, 0, NULL },
    [222] = { "getdirentriesattr", 8, 0x76, 0, NULL },
    [223] = { "exchangedata", 3, 0x03, 0, NULL },
    [226] = { "delete",      1, 0x01, 0, NULL },
    [227] = { "copyfile",    4, 0x03, 0, NULL },
    [242] = { "fsctl",       4, 0x05, 0, NULL },
    [277] = { "open_extended", 6, 0x21, 0, NULL },
    [278] = { "umask_extended", 2, 0x02, 0, NULL },
    [279] = { "stat_extended", 4, 0x0f, 0, NULL },
    [280] = { "lstat_extended", 4, 0x0f, 0, NULL },
    [281] = { "fstat_extended", 4, 0x0e, 0, NULL },
    [282] = { "chmod_extended", 5, 0x11, 0, NULL },
    [284] = { "access_extended", 4, 0x05, 0, NULL },
    [288] = { "getsgroups",  2, 0x03, 0, NULL },
    [290] = { "getwgroups",  2, 0x03, 0, NULL },
    [291] = { "mkfifo_extended", 5, 0x11, 0, NULL },
    [292] = { "mkdir_extended", 5, 0x11, 0, NULL },
    [314] = { "aio_return",  1, 0x01, 0, NULL },
    [315] = { "aio_suspend", 3, 0x05, 0, NULL },
    [316] = { "aio_cancel",  2, 0x02, 0, NULL },
    [317] = { "aio_error",   1, 0x01, 0, NULL },
    [318] = { "aio_read",    1, 0x01, 0, NULL },
    [319] = { "aio_write",   1, 0x01, 0, NULL },
    [320] = { "lio_listio",  4, 0x0a, 0, NULL },
    [323] = { "process_policy", 7, 0x10, 0, NULL },
    [348] = { "pthread_chdir", 1, 0x01, 0, NULL },
    [349] = { "pthread_fchdir", 1, 0x00, 0, NULL },
    [382] = { "mac_get_file", 2, 0x03, 0, NULL },
    [384] = { "mac_get_link", 2, 0x03, 0, NULL },
    [386] = { "mac_get_proc", 1, 0x01, 0, NULL },
    [388] = { "mac_get_fd",  2, 0x02, 0, NULL },
    [390] = { "mac_get_pid", 2, 0x02, 0, NULL },
    [418] = { "msgsnd_nocancel", 4, 0x02, 0, NULL },
    [419] = { "msgrcv_nocancel", 5, 0x02, 0, NULL },
    [421] = { "aio_suspend_nocancel", 3, 0x05, 0, NULL },
    [425] = { "mac_get_mount", 2, 0x03, 0, NULL },
    [426] = { "mac_getfsstat", 5, 0x05, 0, NULL },
    [429] = { "audit_session_join", 1, 0x00, 0, NULL },
    [432] = { "audit_session_port", 2, 0x02, 0, NULL },
    [440] = { "memorystatus_control", 5, 0x08, 0, NULL },
    [446] = { "proc_rlimit_control", 3, 0x04, 0, NULL },
    [450] = { "socket_delegate", 4, 0x00, 0, NULL },
    [453] = { "memorystatus_get_level", 1, 0x01, 0, NULL },
    [459] = { "coalition_info", 4, 0x0e, 0, NULL },
    [460] = { "necp_match_policy", 3, 0x05, 0, NULL },
    [462] = { "clonefileat", 5, 0x0a, 0, NULL },
    [465] = { "renameat",    4, 0x0a, 0, NULL },
    [467] = { "fchmodat",    4, 0x02, 0, NULL },
    [468] = { "fchownat",    5, 0x02, 0, NULL },
    [479] = { "openbyid_np", 3, 0x03, 0, NULL },
    [482] = { "thread_selfusage", 0, 0x00, 0, NULL },
    [485] = { "guarded_write_np", 4, 0x06, 0, NULL },
    [487] = { "guarded_writev_np", 4, 0x06, 0, NULL },
    [488] = { "renameatx_np", 5, 0x0a, 0, NULL },
    [490] = { "netagent_trigger", 2, 0x01, 0, NULL },
    [496] = { "mach_eventlink_signal", 2, 0x00, 0, NULL },
    [497] = { "mach_eventlink_wait_until", 5, 0x00, 0, NULL },
    [498] = { "mach_eventlink_signal_wait_until", 6, 0x00, 0, NULL },
    [499] = { "work_interval_ctl", 4, 0x04, 0, NULL },
    [517] = { "fclonefileat", 4, 0x04, 0, NULL },
    [522] = { "necp_session_open", 1, 0x00, 0, NULL },
    [523] = { "necp_session_action", 6, 0x14, 0, NULL },
    [525] = { "net_qos_guideline", 2, 0x01, 0, NULL },
    [527] = { "ntp_adjtime", 1, 0x01, 0, NULL },
    [528] = { "ntp_gettime", 1, 0x01, 0, NULL },
    [531] = { "mach_bridge_remote_time", 1, 0x00, 0, NULL },
    [533] = { "log_data",    4, 0x04, 0, NULL },
    [545] = { "proc_info_extended_id", 8, 0x40, 0, NULL },
    [551] = { "freadlink",   3, 0x02, 0, NULL },
};

static void ocerz_sysfail_note(OcerzCPU *cpu, int num, int eno, const uint64_t *orig)
{
    static int flog = -1;
    if (flog < 0) {
        const char *e = getenv("OCERZ_SYSFAIL");
        flog = e ? atoi(e) : 0;
        if (e && flog == 0) flog = 1;
    }
    if (!flog || !eno)
        return;
    if (num == 333)
        return;
    int interesting = (eno == ENOMEM || eno == EFAULT) ||
                      (flog >= 2 &&
                       eno != EINTR && eno != EAGAIN && eno != ENOENT &&
                       eno != EEXIST && eno != EINPROGRESS && eno != ETIMEDOUT &&
                       eno != ENOTCONN && eno != EISDIR && eno != ESRCH);
    if (!interesting)
        return;
    fprintf(stderr,
            "ocerz: SYSFAIL[%d] num=%d(%s) errno=%d a0=%#llx a1=%#llx a2=%#llx a3=%#llx rip=%#llx\n",
            (int)getpid(), num,
            (num > 0 && num < OCERZ_BSD_MAX && bsd_table[num].name)
                ? bsd_table[num].name : "?",
            eno, (unsigned long long)orig[0], (unsigned long long)orig[1],
            (unsigned long long)orig[2], (unsigned long long)orig[3],
            (unsigned long long)cpu->rip);
}

static void strace_bsd(OcerzVM *vm, const ocerz_bsd_entry *e, int num,
                       const uint64_t orig[8], OcerzCPU *cpu)
{
    if (!vm->strace)
        return;
    fprintf(stderr, "ocerz: [t%d] syscall %s(", cpu->cpu_number, e && e->name ? e->name : "?");
    int n = e ? e->nargs : 6;
    if (n > 6)
        n = 6;
    for (int i = 0; i < n; i++)
        fprintf(stderr, "%s%#llx", i ? ", " : "", (unsigned long long)orig[i]);
    if (cpu->rflags & OCERZ_CF)
        fprintf(stderr, ") = -1 %s\n", errno_name((int)cpu->gpr[OCERZ_RAX]));
    else if (n < 3 && orig[2] != 0)
        fprintf(stderr, ") = %#llx [rdx_in=%#llx]\n", (unsigned long long)cpu->gpr[OCERZ_RAX], (unsigned long long)orig[2]);
    else
        fprintf(stderr, ") = %#llx\n", (unsigned long long)cpu->gpr[OCERZ_RAX]);
    if (e && e->name && (strcmp(e->name, "open") == 0 || strcmp(e->name, "access") == 0)) {
        char pbuf[128];
        for (int i = 0; i < 127; i++) {
            char c = (char)ocerz_ld(orig[0] + (uint64_t)i, 1);
            pbuf[i] = c;
            if (!c) break;
            pbuf[i + 1] = 0;
        }
        fprintf(stderr, "ocerz:    path[%#llx] = \"%s\"\n", (unsigned long long)orig[0], pbuf);
    }
    (void)num;
}

static void set_comm_field(uint64_t g, size_t cap, const char *name)
{
    char *d = (char *)ocerz_g2h(g);
    size_t n = strlen(name);
    memset(d, 0, cap);
    memcpy(d, name, n < cap ? n : cap);
}

static void proc_info_self_fixup(int num, const uint64_t orig[8])
{
    const char *path = ocerz_dyld_main_path();
    uint64_t buf = num == 545 ? orig[6] : orig[4];
    uint64_t size = (uint32_t)(num == 545 ? orig[7] : orig[5]);
    if (!path || (int32_t)orig[0] != 2 || (int32_t)orig[1] != getpid() || !buf)
        return;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    switch ((uint32_t)orig[2]) {
    case 11: {
        size_t n = strlen(path) + 1;
        if (n <= size)
            memcpy(ocerz_g2h(buf), path, n);
        break;
    }
    case 2:
    case 3:
        if (size >= 136) {
            set_comm_field(buf + 48, 16, base);
            set_comm_field(buf + 64, 32, base);
        }
        break;
    case 13:
        if (size >= 64)
            set_comm_field(buf + 16, 16, base);
        break;
    default:
        break;
    }
}

static int dispatch_bsd_at(OcerzVM *vm, OcerzCPU *cpu, int num, uint64_t stack_skip);

static int dispatch_bsd(OcerzVM *vm, OcerzCPU *cpu, int num)
{
    return dispatch_bsd_at(vm, cpu, num, 0);
}

static int dispatch_bsd_at(OcerzVM *vm, OcerzCPU *cpu, int num, uint64_t stack_skip)
{
    if (num == 0) {
        /* The number of an indirect call is its first argument, and a number carrying another class than BSD's is
         * not a BSD call.  Rosetta answers a class of its own this way (7): Apple's libd3dshared, which Wine builds
         * with the Game Porting Toolkit load, registers every region of 32-bit Windows code with call 9 of it.
         * Stripped of its class that call is link, with the region's two ends for paths, and its neighbours are
         * unlink and chmod.  ocerz is not Rosetta and has none of these calls, so the answer is the kernel's for a
         * number it does not know. */
        uint32_t whole = (uint32_t)cpu->gpr[OCERZ_RDI];
        uint32_t named_class = whole >> 24;
        if (named_class != 0 && named_class != 2) {
            static uint8_t said[256];
            if (vm->strace || (named_class != 7 && !said[named_class])) {
                said[named_class] = 1;
                fprintf(stderr, "ocerz: indirect system call %#x has class %u, which is not BSD's%s -> ENOSYS rip=%#llx"
                        " rsi=%#llx rdx=%#llx\n", whole, named_class, named_class == 7 ? " but Rosetta's own" : "",
                        (unsigned long long)cpu->rip, (unsigned long long)cpu->gpr[OCERZ_RSI],
                        (unsigned long long)cpu->gpr[OCERZ_RDX]);
            }
            ret_err(cpu, ENOSYS);
            return OCERZ_STEP_OK;
        }
        int real = (int)(whole & 0xffffff);
        uint64_t r9_save = cpu->gpr[OCERZ_R9];
        cpu->gpr[OCERZ_RDI] = cpu->gpr[OCERZ_RSI];
        cpu->gpr[OCERZ_RSI] = cpu->gpr[OCERZ_RDX];
        cpu->gpr[OCERZ_RDX] = cpu->gpr[OCERZ_R10];
        cpu->gpr[OCERZ_R10] = cpu->gpr[OCERZ_R8];
        cpu->gpr[OCERZ_R8] = r9_save;
        cpu->gpr[OCERZ_R9] = ocerz_ld(cpu->gpr[OCERZ_RSP] + stack_skip + 8, 8);
        return dispatch_bsd_at(vm, cpu, real, stack_skip + 8);
    }

    const ocerz_bsd_entry *e = NULL;
    if (num >= 0 && num < OCERZ_BSD_MAX && bsd_table[num].name)
        e = &bsd_table[num];

    if (!e) {

        if (!getenv("OCERZ_STRICT_SYSCALL")) {
            static uint8_t probed[OCERZ_BSD_MAX];
            if (num >= 0 && num < OCERZ_BSD_MAX && !probed[num]) {
                probed[num] = 1;
                fprintf(stderr, "ocerz: unimplemented BSD syscall num=%d -> ENOSYS rip=%#llx rdi=%#llx rsi=%#llx rdx=%#llx r10=%#llx\n",
                        num, (unsigned long long)cpu->rip,
                        (unsigned long long)cpu->gpr[OCERZ_RDI], (unsigned long long)cpu->gpr[OCERZ_RSI],
                        (unsigned long long)cpu->gpr[OCERZ_RDX], (unsigned long long)cpu->gpr[OCERZ_R10]);
            }
            ret_err(cpu, ENOSYS);
            return OCERZ_STEP_OK;
        }
        OCERZ_FATAL("unknown BSD syscall: class=2 num=%d (no table entry) rip=%#llx rdi=%#llx rsi=%#llx rdx=%#llx r10=%#llx ret=%#llx\n", num,
                    (unsigned long long)cpu->rip, (unsigned long long)cpu->gpr[OCERZ_RDI],
                    (unsigned long long)cpu->gpr[OCERZ_RSI], (unsigned long long)cpu->gpr[OCERZ_RDX],
                    (unsigned long long)cpu->gpr[OCERZ_R10],
                    (unsigned long long)ocerz_ld(cpu->gpr[OCERZ_RSP], 8));
        return OCERZ_STEP_FATAL;
    }

    uint64_t a[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    a[0] = cpu->gpr[OCERZ_RDI];
    a[1] = cpu->gpr[OCERZ_RSI];
    a[2] = cpu->gpr[OCERZ_RDX];
    a[3] = cpu->gpr[OCERZ_R10];
    a[4] = cpu->gpr[OCERZ_R8];
    a[5] = cpu->gpr[OCERZ_R9];
    if (e->nargs > 6) {
        uint64_t rsp = cpu->gpr[OCERZ_RSP];
        for (int i = 6; i < e->nargs && i < 8; i++)
            a[i] = ocerz_ld(rsp + stack_skip + 8 * (uint64_t)(i - 6 + 1), 8);
    }

    uint64_t orig[8];
    memcpy(orig, a, sizeof orig);
    {
        static int fdlog = -1;
        if (fdlog < 0) {
            fdlog = getenv("OCERZ_FDOPLOG") ? 1 : 0;
            const char *fx = getenv("OCERZ_FDOPLOG_EXE");
            if (fdlog && fx && *fx) {
                extern char ocerz_cmdline_summary[];
                if (!ocerz_cmdline_summary[0]) fdlog = -1;
                else fdlog = strstr(ocerz_cmdline_summary, fx) != NULL;
            }
        }
        if (fdlog && (num == 6 || num == 442 || num == 90 || num == 41 || num == 135 || num == 399))
            fprintf(stderr, "ocerz: FD[%d] cpu#%u %s fd=%d a1=%#llx rip=%#llx\n", (int)getpid(), cpu->cpu_number,
                    num==6?"close":num==442?"guarded_close":num==90?"dup2":num==41?"dup":num==135?"socketpair":"close_nocancel",
                    (int)orig[0], (unsigned long long)orig[1], (unsigned long long)cpu->rip);
    }

    if (ocerz_mem_armed_any()) {
        switch (num) {
        case 3: case 396:
        case 153: case 414:
        case 29: case 403:
            disarm_guest_buffer(cpu, orig[1], orig[2]);
            break;
        case 120: case 411:
            disarm_guest_iov(cpu, orig[1], orig[2]);
            break;
        case 27: case 401:
            if (ocerz_addr_readable(orig[1] + 31))
                disarm_guest_iov(cpu, ocerz_ld(orig[1] + 16, 8), (uint32_t)ocerz_ld(orig[1] + 24, 4));
            break;
        default:
            break;
        }
    }

    {
        static int scpu = -2;
        if (scpu == -2) {
            const char *e2 = getenv("OCERZ_STRACE_CPU");
            scpu = e2 ? atoi(e2) : -1;
        }
        if ((int)cpu->cpu_number == scpu)
            fprintf(stderr, "ocerz: SC[%d] cpu#%u bsd %s(%d) a0=%#llx a1=%#llx a2=%#llx rip=%#llx gs=%#llx gs18=%#llx ic=%#llx\n",
                    (int)getpid(), cpu->cpu_number, e->name ? e->name : "?", num,
                    (unsigned long long)a[0], (unsigned long long)a[1],
                    (unsigned long long)a[2], (unsigned long long)cpu->rip,
                    (unsigned long long)cpu->gs_base,
                    (unsigned long long)(ocerz_addr_readable(cpu->gs_base + 0x18)
                                         ? ocerz_ld(cpu->gs_base + 0x18, 8) : 0),
                    (unsigned long long)vm->insn_count);
    }

    {
        static int wrlog = -1;
        if (wrlog < 0) {
            wrlog = getenv("OCERZ_MSGLOG") ? 1 : 0;
            const char *fx = getenv("OCERZ_MSGLOG_EXE");
            if (wrlog && fx && *fx) {
                extern char ocerz_cmdline_summary[];
                wrlog = strstr(ocerz_cmdline_summary, fx) != NULL;
            }
        }
        if (wrlog && (num == 3 || num == 4 || num == 396 || num == 397) && a[2] == 64 && a[1]) {
            unsigned rq = (unsigned)ocerz_ld(a[1], 4);
            fprintf(stderr, "ocerz: %s64[%d] cpu#%u fd=%d req=%#x ic=%#llx",
                    (num == 4 || num == 397) ? "WR" : "RD", (int)getpid(),
                    cpu->cpu_number, (int)a[0], rq,
                    (unsigned long long)vm->insn_count);
            if ((num == 4 || num == 397) && rq == 8)
                fprintf(stderr, " handle=%#x exit_code=%#x",
                        (unsigned)ocerz_ld(a[1] + 12, 4), (unsigned)ocerz_ld(a[1] + 16, 4));
            fputc('\n', stderr);
        }
    }
    if (e->intercept) {
        int r = e->intercept(vm, cpu, a);
        if (r == OCERZ_STEP_FATAL) {
            OCERZ_FATAL("not yet supported: class=2 num=%d name=%s\n", num, e->name);
            return OCERZ_STEP_FATAL;
        }
        if (r == OCERZ_STEP_OK && (cpu->rflags & OCERZ_CF))
            ocerz_sysfail_note(cpu, num, (int)cpu->gpr[OCERZ_RAX], orig);
        strace_bsd(vm, e, num, orig, cpu);
        return r;
    }

    for (int i = 0; i < 8; i++) {
        if ((e->ptr_mask & (1u << i)) && a[i] != 0)
            a[i] = (uint64_t)(uintptr_t)ocerz_g2h(a[i]);
    }

    int err = 0;
    uint64_t ret2 = 0;

    static int ulocklog = -1;
    if (ulocklog < 0)
        ulocklog = getenv("OCERZ_ULOCKLOG") ? 1 : 0;
    if ((num == 515 || num == 516 || num == 544) && ulocklog) {
        uint64_t myport = cpu->gs_base ? ocerz_ld(cpu->gs_base + 0x18, 4) : 0;
        extern mach_port_t mach_thread_self(void);
        mach_port_t hs = mach_thread_self();
        fprintf(stderr, "ocerz: ULOCK[%d] cpu#%u %s op=%#llx addr=%#llx val=%#llx gs18=%#llx hostself=%#x %s caller=%#llx\n",
                (int)getpid(), cpu->cpu_number, e->name,
                (unsigned long long)orig[0], (unsigned long long)orig[1],
                (unsigned long long)orig[2], (unsigned long long)myport, hs,
                (myport == (uint64_t)hs) ? "MATCH" : "MISMATCH",
                (unsigned long long)cpu->rip);
    }

    if ((num == 363 || num == 369) && ENV_SET("OCERZ_KEVLOG") &&
        orig[2] == 0 && orig[4] == 1)
        fprintf(stderr, "ocerz: KEVWAIT-ENTER[%d] num=%d kq=%lld(=fd %d) nev=%lld timeout=%#llx caller=%#llx\n",
                (int)getpid(), num, (long long)orig[0], (int)orig[0], (long long)orig[4],
                (unsigned long long)orig[5], (unsigned long long)cpu->rip);
    static int blocklog = -1;
    if (blocklog < 0) {
        blocklog = getenv("OCERZ_BLOCKLOG") != NULL ? 1 : 0;
        const char *fx = getenv("OCERZ_BLOCKLOG_EXE");
        if (fx && *fx) {
            extern char ocerz_cmdline_summary[];
            blocklog = strstr(ocerz_cmdline_summary, fx) != NULL;
        }
    }
    static uint64_t blockseq;
    uint64_t bseq = 0;
    int btrack = blocklog &&
        (num == 3 || num == 27 || num == 29 || num == 93 || num == 133 ||
         num == 230 || num == 231 || num == 301 || num == 305 ||
         num == 334 || num == 368 || num == 478 || num == 516);
    if (btrack) {
        bseq = __atomic_add_fetch(&blockseq, 1, __ATOMIC_RELAXED);
        fprintf(stderr,
                "ocerz: BLK-IN[%d] seq=%llu cpu#%u num=%d a0=%#llx a1=%#llx a2=%#llx rip=%#llx ret0=%#llx bt:",
                (int)getpid(), (unsigned long long)bseq, cpu->cpu_number, num,
                (unsigned long long)orig[0], (unsigned long long)orig[1],
                (unsigned long long)orig[2], (unsigned long long)cpu->rip,
                (unsigned long long)ocerz_ld(cpu->gpr[OCERZ_RSP], 8));
        uint64_t bfp = cpu->gpr[OCERZ_RBP];
        for (int d = 0; d < 8 && bfp > 0x1000; d++) {
            fprintf(stderr, " %#llx", (unsigned long long)ocerz_ld(bfp + 8, 8));
            uint64_t nf = ocerz_ld(bfp, 8);
            if (nf <= bfp)
                break;
            bfp = nf;
        }
        fprintf(stderr, "\n");
    }
    {
        static int socklog = -1;
        if (socklog < 0) {
            socklog = getenv("OCERZ_SOCKLOG") ? 1 : 0;
            const char *fx = getenv("OCERZ_SOCKLOG_EXE");
            if (socklog && fx && *fx) {
                extern char ocerz_cmdline_summary[];
                socklog = strstr(ocerz_cmdline_summary, fx) != NULL;
            }
        }
        if (socklog && (num == 97 || num == 98 || num == 104 || num == 105 || num == 30 || num == 106)) {
            char ab[160]; ab[0] = 0;
            if ((num == 98 || num == 104) && a[1] && ocerz_addr_readable(a[1] + 1)) {
                uint8_t fam = (uint8_t)ocerz_ld(a[1] + 1, 1);
                if (fam == 2 && ocerz_addr_readable(a[1] + 7)) {
                    uint16_t port = (uint16_t)((ocerz_ld(a[1]+2,1)<<8)|ocerz_ld(a[1]+3,1));
                    uint32_t ip = (uint32_t)ocerz_ld(a[1]+4,4);
                    snprintf(ab, sizeof ab, " AF_INET %u.%u.%u.%u:%u", ip&0xff,(ip>>8)&0xff,(ip>>16)&0xff,(ip>>24)&0xff, port);
                } else if (fam == 30 && ocerz_addr_readable(a[1] + 7)) {
                    uint16_t port = (uint16_t)((ocerz_ld(a[1]+2,1)<<8)|ocerz_ld(a[1]+3,1));
                    snprintf(ab, sizeof ab, " AF_INET6 [..]:%u", port);
                } else if (fam == 1) {
                    snprintf(ab, sizeof ab, " AF_UNIX");
                } else snprintf(ab, sizeof ab, " fam=%u", fam);
            }
            const char *nm = num==97?"socket":num==98?"connect":num==104?"bind":num==105?"setsockopt":num==30?"accept":"listen";
            fprintf(stderr, "ocerz: SOCK[%d] %s fd=%d a1=%#llx a2=%#llx%s len=%#llx\n",
                    (int)getpid(), nm, (int)a[0], (unsigned long long)a[1], (unsigned long long)a[2], ab, (unsigned long long)a[2]);
        }
    }
    static int reqlog = -1;
    if (reqlog < 0) reqlog = getenv("OCERZ_REQLOG") != NULL ? 1 : 0;
    int rtrack = reqlog && (num == 4 || num == 121) &&
        (orig[2] == 8 || orig[2] == 16 || orig[2] == 64 || orig[2] == 80 ||
         num == 121);
    cpu->block_nokick = !unstick_kickable(num);
    cpu->block_since_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    cpu->block_what = num;
    uint64_t t0blk = cpu->block_since_ns;
    uint64_t r = ocerz_host_syscall(num, a, &ret2, &err);
    if (err && r == EFAULT && efault_disarm_retry(cpu, num))
        r = ocerz_host_syscall(num, a, &ret2, &err);
    if ((num == 334 || num == 423) && err && r == EINTR && a[2])
        r = semwait_kick_retry(cpu, num, a, &ret2, &err, t0blk);
    cpu->block_since_ns = 0;
    cpu->block_nokick = 0;
    {
        static int socklog = -1;
        if (socklog < 0) {
            socklog = getenv("OCERZ_SOCKLOG") ? 1 : 0;
            const char *fx = getenv("OCERZ_SOCKLOG_EXE");
            if (socklog && fx && *fx) {
                extern char ocerz_cmdline_summary[];
                socklog = strstr(ocerz_cmdline_summary, fx) != NULL;
            }
        }
        {
            static int fdlog2 = -1;
            if (fdlog2 < 0) {
                fdlog2 = getenv("OCERZ_FDOPLOG") ? 1 : 0;
                const char *fx = getenv("OCERZ_FDOPLOG_EXE");
                if (fdlog2 && fx && *fx) {
                    extern char ocerz_cmdline_summary[];
                    if (!ocerz_cmdline_summary[0]) fdlog2 = -1;
                    else fdlog2 = strstr(ocerz_cmdline_summary, fx) != NULL;
                }
            }
            if (fdlog2 > 0 && !err && num == 135 && orig[3] && ocerz_addr_readable(orig[3] + 7))
                fprintf(stderr, "ocerz: FD[%d] cpu#%u socketpair -> %d %d rip=%#llx\n", (int)getpid(), cpu->cpu_number,
                        (int)ocerz_ld(orig[3], 4), (int)ocerz_ld(orig[3] + 4, 4), (unsigned long long)cpu->rip);
            if (fdlog2 > 0 && !err && num == 3 && orig[2] == 16 && r == 16 && ocerz_addr_readable(orig[1] + 15) &&
                ocerz_ld(orig[1], 8) == 0)
                fprintf(stderr, "ocerz: FD[%d] cpu#%u WAKEUP0 fd=%d signaled=%#llx rip=%#llx\n", (int)getpid(), cpu->cpu_number,
                        (int)orig[0], (unsigned long long)ocerz_ld(orig[1] + 8, 8), (unsigned long long)cpu->rip);
            if (fdlog2 > 0 && !err && (num == 41 || num == 90 || num == 42))
                fprintf(stderr, "ocerz: FD[%d] cpu#%u %s -> %d rip=%#llx\n", (int)getpid(), cpu->cpu_number,
                        num == 41 ? "dup" : num == 90 ? "dup2" : "pipe", (int)r, (unsigned long long)cpu->rip);
        }
        if (socklog && (num == 97 || num == 98 || num == 104 || num == 105 || num == 30 || num == 106))
            fprintf(stderr, "ocerz: SOCK[%d]  -> %s ret=%#llx err=%d\n", (int)getpid(),
                    num==97?"socket":num==98?"connect":num==104?"bind":num==105?"setsockopt":num==30?"accept":"listen",
                    (unsigned long long)r, err ? (int)r : 0);
    }

    ocerz_sysfail_note(cpu, num, err ? (int)r : 0, orig);
    if (!err && (num == 336 || num == 545))
        proc_info_self_fixup(num, orig);

    {
        static int robust = -1;
        if (robust < 0) robust = getenv("OCERZ_NO_ROBUST_ULOCK") ? 0 : 1;
        int is_wait = (num == 515 || num == 544);
        int unfair = (orig[0] & 0xff) == 2;
        int ownerdead = (err && (int)r == 105) || (err == 0 && (int64_t)r == -105);
        if (robust && is_wait && unfair && ownerdead && a[1]) {
            uint32_t *w = (uint32_t *)(uintptr_t)a[1];
            uint32_t expect = (uint32_t)orig[2], zero = 0;
            __atomic_compare_exchange_n(w, &expect, zero, 0,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED);
            static int rlog = -1;
            if (rlog < 0) rlog = getenv("OCERZ_ULOCKLOG") ? 1 : 0;
            if (rlog)
                fprintf(stderr, "ocerz: ROBUST-ULOCK[%d] broke dead-owner lock addr=%#llx owner=%#llx\n",
                        (int)getpid(), (unsigned long long)orig[1], (unsigned long long)orig[2]);
            err = 0;
            r = (uint64_t)(int64_t)-4;
        }
    }
    {
        static int ulog = -1;
        if (ulog < 0) ulog = getenv("OCERZ_ULOCKLOG") ? 1 : 0;
        if (ulog && (num == 515 || num == 544)) {
            int64_t sr = (int64_t)r;
            int neg = sr < 0 && sr > -4096;
            if (err || neg) {
                extern mach_port_t mach_thread_self(void);
                mach_port_t self = mach_thread_self();
                fprintf(stderr, "ocerz: ULOCKW[%d] num=%d op=%#llx addr=%#llx owner=%#llx r=%lld err=%d hostself=%#x rip=%#llx\n",
                        (int)getpid(), num, (unsigned long long)orig[0],
                        (unsigned long long)orig[1], (unsigned long long)orig[2],
                        (long long)sr, err, self, (unsigned long long)cpu->rip);
            }
        }
    }
    {
        static const char *olog = (const char *)-1;
        if (olog == (const char *)-1) olog = getenv("OCERZ_OPENLOG");
        if (olog && (num == 5 || num == 398 || num == 463)) {
            uint64_t pp = (num == 463) ? a[1] : a[0];
            const char *path = (const char *)(uintptr_t)pp;
            if (path && (!*olog || strstr(path, olog)))
                fprintf(stderr, "ocerz: OPEN[%d] %s -> r=%llu err=%d\n",
                        (int)getpid(), path, (unsigned long long)r, err);
        }
        static int nlog = -1;
        if (nlog < 0) nlog = getenv("OCERZ_NETLOG") ? 1 : 0;
        if (nlog && num == 363 && a[1] && (int64_t)a[2] > 0) {
            struct kevc { uint64_t ident; int16_t filter; uint16_t flags;
                          uint32_t fflags; int64_t data; uint64_t udata; };
            const struct kevc *cl = (const struct kevc *)(uintptr_t)a[1];
            for (int64_t i = 0; i < (int64_t)a[2] && i < 8; i++)
                fprintf(stderr, "ocerz: KEVCH[%d] ident=%llu filter=%d flags=%#x\n",
                        (int)getpid(), (unsigned long long)cl[i].ident,
                        (int)cl[i].filter, cl[i].flags);
        }
        if (nlog && num == 363 && (int64_t)r > 0 && a[3]) {
            struct kev { uint64_t ident; int16_t filter; uint16_t flags;
                         uint32_t fflags; int64_t data; uint64_t udata; };
            const struct kev *ev = (const struct kev *)(uintptr_t)a[3];
            fprintf(stderr, "ocerz: KEV[%d] n=%llu ident=%llu filter=%d flags=%#x fflags=%#x data=%lld\n",
                    (int)getpid(), (unsigned long long)r,
                    (unsigned long long)ev->ident, (int)ev->filter,
                    ev->flags, ev->fflags, (long long)ev->data);
        }
        if (nlog && (num == 97 || num == 98 || num == 104 || num == 106 ||
                     num == 30 || num == 133 || num == 29 || num == 361 ||
                     num == 362 || num == 363 || num == 403 || num == 404 ||
                     num == 413))
            fprintf(stderr, "ocerz: NET[%d] num=%d(%s) a0=%#llx a1=%#llx a2=%#llx -> r=%llu err=%d\n",
                    (int)getpid(), num,
                    (num < OCERZ_BSD_MAX && bsd_table[num].name) ? bsd_table[num].name : "?",
                    (unsigned long long)a[0], (unsigned long long)a[1],
                    (unsigned long long)a[2], (unsigned long long)r, err);
    }
    {
        static int slog = -1;
        if (slog < 0) slog = getenv("OCERZ_SLOWBSD") ? 1 : 0;
        if (slog) {
            uint64_t el = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0blk;
            if (el > 1500000000ull)
                fprintf(stderr, "ocerz: SLOWBSD[%d] cpu#%u num=%d(%s) %llums -> r=%llu err=%d\n",
                        (int)getpid(), cpu->cpu_number, num,
                        (num < OCERZ_BSD_MAX && bsd_table[num].name) ? bsd_table[num].name : "?",
                        (unsigned long long)(el / 1000000), (unsigned long long)r, err);
        }
    }
    {
        static long plog = -2;
        if (plog == -2) { const char *e = getenv("OCERZ_PREADLOG"); plog = e ? strtol(e, NULL, 0) : -1; }
        if (plog >= 0 && (num == 153 || num == 3) && orig[2] == (uint64_t)plog) {
            const unsigned char *b = ocerz_addr_readable(orig[1]) ? (const unsigned char *)ocerz_g2h(orig[1]) : NULL;
            fprintf(stderr, "ocerz: PREAD[%d] cpu#%u num=%d fd=%d off=%#llx len=%llu -> r=%lld err=%d bytes=%02x%02x%02x%02x%02x%02x%02x%02x %.16s\n",
                    (int)getpid(), cpu->cpu_number, num, (int)orig[0], (unsigned long long)orig[3], (unsigned long long)orig[2],
                    (long long)r, err ? (int)r : 0, b?b[0]:0, b?b[1]:0, b?b[2]:0, b?b[3]:0, b?b[4]:0, b?b[5]:0, b?b[6]:0, b?b[7]:0, b ? (const char *)b : "");
        }
        {
            pagetrap_init();
            if (g_pagetrap_hi && num == 197 && !err && !(orig[3] & MAP_FIXED) && (uint64_t)r < g_pagetrap_hi && g_pagetrap_lo < (uint64_t)r + orig[1]) {
                char d[160];
                snprintf(d, sizeof d, " mmap-placed addr=%#llx len=%#llx prot=%#llx flags=%#llx fd=%lld -> %#llx",
                         (unsigned long long)orig[0], (unsigned long long)orig[1], (unsigned long long)orig[2],
                         (unsigned long long)orig[3], (long long)orig[4], (unsigned long long)r);
                pe_scan_print(cpu, "PAGETRAP", d);
            }
        }
        static long fdlog = -2;
        if (fdlog == -2) { const char *e = getenv("OCERZ_FDLOG"); fdlog = e ? strtol(e, NULL, 0) : -1; }
        if (fdlog >= 0 && (num == 3 || num == 4 || num == 153 || num == 154 || num == 189 || num == 339 || num == 199 || num == 95 || num == 6) &&
            (int64_t)orig[0] >= fdlog && (int64_t)orig[0] < 4096) {
            long long sz = -1;
            if ((num == 189 || num == 339) && !err && ocerz_addr_readable(orig[1] + 104)) sz = (long long)ocerz_ld(orig[1] + 96, 8);
            fprintf(stderr, "ocerz: FDLOG[%d] cpu#%u %s fd=%d a1=%#llx a2=%#llx a3=%#llx -> r=%lld err=%d%s%lld\n",
                    (int)getpid(), cpu->cpu_number,
                    num == 3 ? "read" : num == 4 ? "write" : num == 153 ? "pread" : num == 154 ? "pwrite" : num == 189 ? "fstat" : num == 339 ? "fstat64" : num == 199 ? "lseek" : num == 95 ? "fsync" : "close",
                    (int)orig[0], (unsigned long long)orig[1], (unsigned long long)orig[2], (unsigned long long)orig[3],
                    (long long)r, err ? (int)r : 0, sz >= 0 ? " st_size=" : "", sz >= 0 ? sz : 0);
        }
        static int klog = -1;
        if (klog < 0) klog = getenv("OCERZ_KICKLOG") ? 1 : 0;
        if (klog && err && r == 4)
            fprintf(stderr, "ocerz: KICKRET[%d] cpu#%u bsd %d -> EINTR rip=%#llx\n",
                    (int)getpid(), cpu->cpu_number, num, (unsigned long long)cpu->rip);
    }
    {
        static int rd1 = -1; static int rd1n;
        if (rd1 < 0) rd1 = getenv("OCERZ_MSGLOG") ? 1 : 0;
        if (rd1 && num == 3 && orig[2] == 1 && rd1n < 60) {
            rd1n++;
            fprintf(stderr, "ocerz: RD1[%d] cpu#%u fd=%d -> r=%lld err=%d\n",
                    (int)getpid(), cpu->cpu_number, (int)orig[0],
                    (long long)r, err ? (int)r : 0);
        }
        if (rd1 && num == 3 && orig[2] == 64 && orig[1] && r == 64) {
            fprintf(stderr, "ocerz: RPLY[%d] cpu#%u fd=%d err=%#x sz=%u w2=%#x w3=%#x\n",
                    (int)getpid(), cpu->cpu_number, (int)orig[0],
                    (unsigned)ocerz_ld(orig[1], 4), (unsigned)ocerz_ld(orig[1] + 4, 4),
                    (unsigned)ocerz_ld(orig[1] + 8, 4), (unsigned)ocerz_ld(orig[1] + 12, 4));
        }
    }
    if (rtrack)
        fprintf(stderr,
                "ocerz: REQW[%d] num=%d fd=%lld len=%lld first=%#x -> r=%lld err=%d rip=%#llx\n",
                (int)getpid(), num, (long long)orig[0], (long long)orig[2],
                num == 4 && orig[1] ? (uint32_t)ocerz_ld(orig[1], 4) : 0,
                (long long)r, err, (unsigned long long)cpu->rip);
    if (btrack)
        fprintf(stderr, "ocerz: BLK-OUT[%d] seq=%llu num=%d r=%lld err=%d\n",
                (int)getpid(), (unsigned long long)bseq, num, (long long)r, err);
    {
        static int plog = -1;
        if (plog < 0) plog = getenv("OCERZ_PIPELOG") ? 1 : 0;
        if (plog) {
            int isw = (num == 4 || num == 397) && orig[2] <= 8;
            int isr = (num == 3 || num == 396) && orig[2] <= 512;
            if (isw || isr) {
                struct stat pst;
                if (fstat((int)orig[0], &pst) == 0 && S_ISFIFO(pst.st_mode))
                    fprintf(stderr,
                            "ocerz: PIPE%s[%d] cpu#%u fd=%lld len=%lld -> r=%lld err=%d ic=%#llx\n",
                            isw ? "W" : "R", (int)getpid(), cpu->cpu_number,
                            (long long)orig[0], (long long)orig[2], (long long)r, err,
                            (unsigned long long)vm->insn_count);
            } else if (num == 363 && (int64_t)r != 0) {
                fprintf(stderr,
                        "ocerz: PIPEKEV[%d] cpu#%u kq=%lld -> r=%lld err=%d ic=%#llx\n",
                        (int)getpid(), cpu->cpu_number, (long long)orig[0],
                        (long long)r, err, (unsigned long long)vm->insn_count);
            }
        }
    }
    if ((num == 362 || num == 363 || num == 369) && ENV_SET("OCERZ_KEVLOG")) {
        static int kev_dumped = 0;
        if (!kev_dumped) { kev_dumped = 1; ocerz_dyld_dump_images(); }
        uint64_t rh[8]; unsigned rn = ocerz_vm_riphist(rh, 8);
        uint64_t cbase = 0; const char *cmod = NULL;
        for (unsigned i = 0; i < rn; i++) {
            const char *m = ocerz_dyld_name_for_addr(rh[i], &cbase);
            if (m) { cmod = m; break; }
        }
        int64_t ts0 = -1, ts1 = -1;
        if (num != 362 && orig[5]) { ts0 = (int64_t)ocerz_ld(orig[5], 8); ts1 = (int64_t)ocerz_ld(orig[5] + 8, 8); }
        (void)cmod; (void)cbase;
        static int kev_poll_seen = 0;
        if (num != 362 && orig[2] == 0 && orig[4] > 0) kev_poll_seen++;
        if (kev_poll_seen == 400 && num != 362) {
            uint64_t rh32[32]; unsigned rn32 = ocerz_vm_riphist(rh32, 32);
            fprintf(stderr, "ocerz: KEVSTACK[%d] kq=%lld late-poll frames:", (int)getpid(), (long long)orig[0]);
            for (unsigned i = 0; i < rn32; i++) fprintf(stderr, " %#llx", (unsigned long long)rh32[i]);
            fprintf(stderr, "\n");
        }
        fprintf(stderr, "ocerz: KEV[%d] %s kq=%lld nchanges=%lld nevents=%lld timeout=%lld.%09lld ret=%lld err=%d caller=%#llx\n",
                (int)getpid(), e->name, (long long)orig[0], (long long)orig[2], (long long)orig[4],
                (long long)ts0, (long long)ts1, (long long)r, err,
                (unsigned long long)(rn ? rh[0] : 0));
        if (num != 362 && orig[1] && orig[2]) {
            for (uint64_t i = 0; i < orig[2] && i < 4; i++) {
                uint64_t ke = orig[1] + i * 32;
                fprintf(stderr, "ocerz:   change ident=%#llx filter=%d flags=%#x fflags=%#x\n",
                        (unsigned long long)ocerz_ld(ke, 8), (int)(int16_t)ocerz_ld(ke + 8, 2),
                        (unsigned)(uint16_t)ocerz_ld(ke + 10, 2), (unsigned)(uint32_t)ocerz_ld(ke + 12, 4));
            }
        }
        if (num != 362 && orig[3] && !err && (int64_t)r > 0) {
            for (int64_t i = 0; i < (int64_t)r && i < 2; i++) {
                uint64_t ke = orig[3] + (uint64_t)i * 32;
                fprintf(stderr, "ocerz:   EVENT ident=%#llx filter=%d flags=%#x fflags=%#x data=%#llx udata=%#llx\n",
                        (unsigned long long)ocerz_ld(ke, 8), (int)(int16_t)ocerz_ld(ke + 8, 2),
                        (unsigned)(uint16_t)ocerz_ld(ke + 10, 2), (unsigned)(uint32_t)ocerz_ld(ke + 12, 4),
                        (unsigned long long)ocerz_ld(ke + 16, 8),
                        (unsigned long long)ocerz_ld(ke + 24, 8));
            }
            for (int64_t i = 0; i < (int64_t)r; i++) {
                uint64_t ke = orig[3] + (uint64_t)i * 32;
                uint16_t kfl = (uint16_t)ocerz_ld(ke + 10, 2);
                int16_t kfilt = (int16_t)ocerz_ld(ke + 8, 2);
                if (!(kfl & 0x8000) || kfilt != -1)
                    continue;
                int kfd = (int)ocerz_ld(ke, 8);
                int fl = fcntl(kfd, F_GETFL);
                int qn = -1;
                (void)ioctl(kfd, FIONREAD, &qn);
                struct stat kst;
                int st_ok = fstat(kfd, &kst);
                fprintf(stderr,
                        "ocerz: KEVGUARD[%d] EOF ident=%d udata=%#llx data=%#llx "
                        "getfl=%#x qread=%d mode=%#x ino=%llu\n",
                        (int)getpid(), kfd,
                        (unsigned long long)ocerz_ld(ke + 24, 8),
                        (unsigned long long)ocerz_ld(ke + 16, 8), fl, qn,
                        st_ok == 0 ? (unsigned)kst.st_mode : 0u,
                        st_ok == 0 ? (unsigned long long)kst.st_ino : 0ull);
            }
        }
    }
    if (err) {
        ret_err(cpu, r);
    } else if (e->dual_ret) {
        ret_ok2(cpu, r, ret2);
    } else {
        ret_ok(cpu, r);
    }
    strace_bsd(vm, e, num, orig, cpu);
    return OCERZ_STEP_OK;
}

static const char *mach_trap_name(int num)
{
    switch (num) {
    case 10: return "_kernelrpc_mach_vm_allocate_trap";
    case 11: return "_kernelrpc_mach_vm_purgable_control_trap";
    case 12: return "_kernelrpc_mach_vm_deallocate_trap";
    case 14: return "_kernelrpc_mach_vm_protect_trap";
    case 15: return "_kernelrpc_mach_vm_map_trap";
    case 16: return "_kernelrpc_mach_port_allocate_trap";
    case 18: return "_kernelrpc_mach_port_deallocate_trap";
    case 19: return "_kernelrpc_mach_port_mod_refs_trap";
    case 26: return "mach_reply_port";
    case 40: return "_kernelrpc_mach_port_get_attributes_trap";
    case 27: return "thread_self_trap";
    case 28: return "task_self_trap";
    case 29: return "host_self_trap";
    case 31: return "mach_msg_trap";
    case 33: return "semaphore_signal_trap";
    case 34: return "semaphore_signal_all_trap";
    case 36: return "semaphore_wait_trap";
    case 37: return "semaphore_wait_signal_trap";
    case 38: return "semaphore_timedwait_trap";
    case 43: return "mach_generate_activity_id";
    case 44: return "task_name_for_pid";
    case 45: return "task_for_pid";
    case 46: return "pid_for_task";
    case 47: return "mach_msg2_trap";
    case 50: return "thread_get_special_reply_port";
    case 76: return "_kernelrpc_mach_port_type_trap";
    case 77: return "_kernelrpc_mach_port_request_notification_trap";
    case 59: return "swtch_pri";
    case 60: return "swtch";
    case 61: return "thread_switch";
    case 89: return "mach_timebase_info_trap";
    case 90: return "mach_wait_until_trap";
    case 91: return "mk_timer_create_trap";
    case 92: return "mk_timer_destroy_trap";
    case 93: return "mk_timer_arm_trap";
    case 94: return "mk_timer_cancel_trap";
    case 95: return "mk_timer_arm_leeway_trap";
    default: return NULL;
    }
}

#define OCERZ_SC_UNIVERSE_MAX 16

struct ocerz_sc_universe {
    uint64_t uid_key;
    uint64_t address;
};

static struct ocerz_sc_universe g_sc_universes[OCERZ_SC_UNIVERSE_MAX];
static pthread_mutex_t g_sc_universes_lock = PTHREAD_MUTEX_INITIALIZER;

static void ocerz_sc_remember_universe(uint32_t uid, uint64_t address)
{
    uint64_t key = (uint64_t)uid + 1;
    pthread_mutex_lock(&g_sc_universes_lock);
    for (int i = 0; i < OCERZ_SC_UNIVERSE_MAX; i++) {
        if (g_sc_universes[i].uid_key == key) {
            g_sc_universes[i].address = address;
            pthread_mutex_unlock(&g_sc_universes_lock);
            return;
        }
    }
    for (int i = 0; i < OCERZ_SC_UNIVERSE_MAX; i++) {
        if (g_sc_universes[i].uid_key == 0) {
            g_sc_universes[i].address = address;
            g_sc_universes[i].uid_key = key;
            pthread_mutex_unlock(&g_sc_universes_lock);
            return;
        }
    }

    int slot = (int)(uid % OCERZ_SC_UNIVERSE_MAX);
    g_sc_universes[slot].uid_key = 0;
    g_sc_universes[slot].address = address;
    g_sc_universes[slot].uid_key = key;
    pthread_mutex_unlock(&g_sc_universes_lock);
}

static uint64_t ocerz_sc_find_universe(uint32_t uid)
{
    uint64_t key = (uint64_t)uid + 1;
    uint64_t address = 0;
    pthread_mutex_lock(&g_sc_universes_lock);
    for (int i = 0; i < OCERZ_SC_UNIVERSE_MAX; i++) {
        if (g_sc_universes[i].uid_key == key) {
            address = g_sc_universes[i].address;
            break;
        }
    }
    pthread_mutex_unlock(&g_sc_universes_lock);
    return address;
}

int ocerz_host_region_is_device(uint64_t addr, int *prot_out)
{
    mach_vm_address_t a = addr; mach_vm_size_t sz = 0;
    natural_t depth = 0;
    vm_region_submap_info_data_64_t info;
    mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
    if (mach_vm_region_recurse(mach_task_self(), &a, &sz, &depth,
                               (vm_region_recurse_info_t)&info, &cnt) != KERN_SUCCESS)
        return 0;
    if (a > addr || addr - a >= sz)
        return 0;
    if (prot_out) *prot_out = info.protection;
    int shared = info.share_mode == SM_SHARED || info.share_mode == SM_TRUESHARED ||
                 info.share_mode == SM_SHARED_ALIASED;
    int device = info.user_tag == VM_MEMORY_IOKIT || info.user_tag == 81 ||
                 info.user_tag == 70;
    return (shared || device) && (info.protection & VM_PROT_READ);
}

static int host_region_entry(uint64_t a, uint64_t *start, uint64_t *end, uint32_t *obj, int *prot)
{
    mach_vm_address_t addr = a;
    mach_vm_size_t size = 0;
    natural_t depth = 0;
    vm_region_submap_short_info_data_64_t info;
    mach_msg_type_number_t cnt = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
    if (mach_vm_region_recurse(mach_task_self(), &addr, &size, &depth, (vm_region_recurse_info_t)&info, &cnt) !=
            KERN_SUCCESS ||
        size == 0)
        return 0;
    *start = addr;
    *end = addr + size;
    *obj = info.object_id;
    *prot = info.protection;
    return 1;
}

enum { ALIAS_REG_MAX = 4096 };
static struct { uint64_t lo, hi; uint32_t obj; } g_alias_reg[ALIAS_REG_MAX];
static uint32_t g_alias_reg_n, g_alias_reg_next;
static pthread_mutex_t g_alias_reg_lock = PTHREAD_MUTEX_INITIALIZER;

static void alias_reg_add(uint64_t lo, uint64_t hi, uint32_t obj)
{
    pthread_mutex_lock(&g_alias_reg_lock);
    for (uint32_t i = 0; i < g_alias_reg_n;)
        if (g_alias_reg[i].lo >= lo && g_alias_reg[i].hi <= hi)
            g_alias_reg[i] = g_alias_reg[--g_alias_reg_n];
        else
            i++;
    uint32_t k = g_alias_reg_n < ALIAS_REG_MAX ? g_alias_reg_n++ : g_alias_reg_next++ % ALIAS_REG_MAX;
    g_alias_reg[k].lo = lo;
    g_alias_reg[k].hi = hi;
    g_alias_reg[k].obj = obj;
    pthread_mutex_unlock(&g_alias_reg_lock);
}

static int alias_reg_find(uint64_t g, uint32_t obj, int any_obj)
{
    int hit = 0;
    pthread_mutex_lock(&g_alias_reg_lock);
    for (uint32_t i = 0; i < g_alias_reg_n && !hit; i++)
        hit = g >= g_alias_reg[i].lo && g < g_alias_reg[i].hi && (any_obj || (obj && g_alias_reg[i].obj == obj));
    pthread_mutex_unlock(&g_alias_reg_lock);
    return hit;
}

struct alias_walk { uint64_t hs, he, rlo, rhi; uint32_t hobj, robj; };

static int alias_reg_entry(uint64_t g, uint32_t obj, struct alias_walk *w)
{
    int hit = 0;
    pthread_mutex_lock(&g_alias_reg_lock);
    for (uint32_t i = 0; i < g_alias_reg_n && !hit; i++)
        if ((hit = g >= g_alias_reg[i].lo && g < g_alias_reg[i].hi && (!obj || g_alias_reg[i].obj == obj))) {
            w->rlo = g_alias_reg[i].lo;
            w->rhi = g_alias_reg[i].hi;
            w->robj = g_alias_reg[i].obj;
        }
    pthread_mutex_unlock(&g_alias_reg_lock);
    return hit;
}

static int alias_page_ours_in(uint64_t hpage, struct alias_walk *w)
{
    uint64_t h = (uint64_t)(uintptr_t)ocerz_g2h(hpage);
    if ((hpage < w->rlo || hpage >= w->rhi) && !alias_reg_entry(hpage, 0, w))
        return 0;
    if (h < w->hs || h >= w->he) {
        uint64_t start, end;
        uint32_t obj;
        int prot;
        if (!host_region_entry(h, &start, &end, &obj, &prot) || start > h)
            return 0;
        w->hs = start;
        w->he = end;
        w->hobj = obj;
    }
    return w->hobj && (w->robj == w->hobj || alias_reg_entry(hpage, w->hobj, w));
}

static int alias_page_ours(uint64_t hpage)
{
    struct alias_walk w = { 0 };
    return alias_page_ours_in(hpage, &w);
}

static int alias_page_taken(uint64_t hpage, struct alias_walk *w)
{
    for (uint64_t p = hpage; p < hpage + OCERZ_HOST_PAGE_SIZE; p += OCERZ_GUEST_PAGE_SIZE)
        if (ocerz_addr_prot(p) > 0)
            return !alias_page_ours_in(hpage, w);
    return 0;
}

static int alias_raw_region(OcerzVM *vm, uint64_t pointer, int refresh);

static int alias_refresh_if_stale(OcerzVM *vm, uint64_t pointer)
{
    static int off = -1;
    if (off < 0)
        off = getenv("OCERZ_NO_ALIAS_REFRESH") ? 1 : 0;
    uint64_t delta = (uint64_t)(uintptr_t)ocerz_g2h(0);
    if (off || !delta || !alias_reg_find(pointer, 0, 1))
        return 0;
    uint64_t hs, he, ss, se;
    uint32_t hobj, sobj;
    int hprot, sprot;
    if (!host_region_entry(pointer, &hs, &he, &hobj, &hprot) || hs > pointer || !(hprot & VM_PROT_READ))
        return 0;
    uint64_t win = 0x10000000ull;
    uint64_t a = pointer - hs > win ? pointer - win : hs;
    uint64_t end = he - pointer > win ? pointer + win : he;
    for (int i = 0; i < 64 && a < end; i++) {
        if (!host_region_entry(a + delta, &ss, &se, &sobj, &sprot) || se <= delta)
            break;
        if (ss <= a + delta && sobj != hobj && alias_reg_find(a, sobj, 0)) {
            if (ENV_SET("OCERZ_MIGTRACE"))
                fprintf(stderr, "ocerz: ALIAS-STALE[%d] pointer=%#llx at %#llx alias shows object %#x, host %#x\n",
                        (int)getpid(), (unsigned long long)pointer, (unsigned long long)a, sobj, hobj);
            return alias_raw_region(vm, pointer, 1);
        }
        a = ss > a + delta ? ss - delta : se - delta;
    }
    return 0;
}

int ocerz_alias_raw_region(OcerzVM *vm, uint64_t pointer)
{
    return alias_raw_region(vm, pointer, 0);
}

static int alias_raw_region(OcerzVM *vm, uint64_t pointer, int refresh)
{
    if (!pointer)
        return -1;
    mach_vm_address_t raddr = pointer;
    mach_vm_size_t rsize = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t objname = MACH_PORT_NULL;
    kern_return_t kr =
        mach_vm_region(mach_task_self(), &raddr, &rsize,
                       VM_REGION_BASIC_INFO_64,
                       (vm_region_info_t)&info, &cnt, &objname);
    if (objname != MACH_PORT_NULL)
        mach_port_deallocate(mach_task_self(), objname);
    if (kr != KERN_SUCCESS || raddr > pointer ||
        pointer - raddr >= rsize || rsize == 0)
        return -1;

    if ((uint64_t)(uintptr_t)ocerz_g2h(raddr) == raddr)
        return 0;
    if (raddr >= OCERZ_LOW_LIMIT || rsize > OCERZ_LOW_LIMIT - raddr)
        return -1;
    if (!ENV_SET("OCERZ_NO_ALIAS_CLIP")) {
        uint64_t lo = pointer & ~(OCERZ_HOST_PAGE_SIZE - 1), hi = lo + OCERZ_HOST_PAGE_SIZE;
        uint64_t rlo = (uint64_t)raddr, rhi = (uint64_t)raddr + rsize;
        uint64_t win = 0x10000000ull;
        struct alias_walk w = { 0 };
        if (alias_page_taken(lo, &w)) {
            if (ENV_SET("OCERZ_MIGTRACE"))
                fprintf(stderr, "ocerz: ALIASCLIP[%d] pointer=%#llx page taken readable=%d\n", (int)getpid(),
                        (unsigned long long)pointer, ocerz_addr_readable(pointer));
            return ocerz_addr_readable(pointer) ? 0 : -1;
        }
        while (lo > rlo && pointer - (lo - OCERZ_HOST_PAGE_SIZE) <= win &&
               !alias_page_taken(lo - OCERZ_HOST_PAGE_SIZE, &w))
            lo -= OCERZ_HOST_PAGE_SIZE;
        while (hi < rhi && hi + OCERZ_HOST_PAGE_SIZE - pointer <= win && !alias_page_taken(hi, &w))
            hi += OCERZ_HOST_PAGE_SIZE;
        if (ENV_SET("OCERZ_MIGTRACE"))
            fprintf(stderr, "ocerz: ALIASCLIP[%d] pointer=%#llx region=%#llx+%#llx -> %#llx..%#llx\n",
                    (int)getpid(), (unsigned long long)pointer, (unsigned long long)rlo,
                    (unsigned long long)(rhi - rlo), (unsigned long long)(lo > rlo ? lo : rlo),
                    (unsigned long long)(hi < rhi ? hi : rhi));
        raddr = lo > rlo ? lo : rlo;
        rsize = (hi < rhi ? hi : rhi) - raddr;
    }
    uint64_t guest = (uint64_t)raddr;
    mach_vm_address_t host_dst =
        (mach_vm_address_t)(uintptr_t)ocerz_g2h(guest);
    if (!refresh && ocerz_addr_readable(guest) &&
        ocerz_addr_readable(guest + rsize - 1))
        return 0;
    invalidate_guest_mapping(vm, guest, rsize);
    int prot = info.protection & (PROT_READ | PROT_WRITE | PROT_EXEC);
    if (ocerz_map_fixed(guest, rsize, prot) != OCERZ_OK)
        return -1;

    mach_vm_address_t dst = host_dst;
    vm_prot_t curp = 0, maxp = 0;
    ocerz_jit_require_ordered(vm);
    kr = mach_vm_remap(mach_task_self(), &dst, rsize, 0,
                       VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                       mach_task_self(), raddr, FALSE,
                       &curp, &maxp, VM_INHERIT_DEFAULT);
    if (kr != KERN_SUCCESS || dst != host_dst) {
        ocerz_unmap(guest, rsize);
        return -1;
    }
    uint64_t ns, ne;
    uint32_t nobj;
    int nprot;
    if (host_region_entry(host_dst, &ns, &ne, &nobj, &nprot) && ns <= host_dst && nobj)
        alias_reg_add(guest, guest + rsize, nobj);
    ocerz_low_fill_host_holes();
    if (ENV_SET("OCERZ_MIGTRACE"))
        fprintf(stderr,
                "ocerz: SCALIAS pointer=%#llx raw=%#llx size=%#llx shadow=%#llx prot=%d/%d\n",
                (unsigned long long)pointer, (unsigned long long)raddr,
                (unsigned long long)rsize, (unsigned long long)host_dst,
                curp, maxp);
    return 0;
}

static int ocerz_alias_raw_contiguous(OcerzVM *vm, uint64_t pointer)
{
    mach_vm_address_t first = pointer;
    mach_vm_size_t first_size = 0;
    vm_region_basic_info_data_64_t first_info;
    mach_msg_type_number_t first_count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t first_object = MACH_PORT_NULL;
    kern_return_t kr =
        mach_vm_region(mach_task_self(), &first, &first_size,
                       VM_REGION_BASIC_INFO_64,
                       (vm_region_info_t)&first_info, &first_count,
                       &first_object);
    if (first_object != MACH_PORT_NULL)
        mach_port_deallocate(mach_task_self(), first_object);
    if (kr != KERN_SUCCESS || first > pointer ||
        pointer - first >= first_size)
        return -1;

    uint64_t pos = (uint64_t)first;
    uint64_t limit = pos + 0x4000000;
    for (int i = 0; i < 4096 && pos < limit; i++) {
        mach_vm_address_t region = pos;
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        kr = mach_vm_region(mach_task_self(), &region, &size,
                            VM_REGION_BASIC_INFO_64,
                            (vm_region_info_t)&info, &count, &object);
        if (object != MACH_PORT_NULL)
            mach_port_deallocate(mach_task_self(), object);
        if (kr != KERN_SUCCESS || region != pos || size == 0 ||
            size > limit - pos)
            break;
        if (ocerz_alias_raw_region(vm, pos) != 0)
            return -1;
        pos += size;
    }
    return ocerz_addr_readable(pointer) ? 0 : -1;
}

static void mig_vm_refuse_taken(uint64_t reply_buf, uint64_t size)
{
    static int off = -1;
    if (off < 0)
        off = getenv("OCERZ_NO_VMMAP_TAKEN") ? 1 : 0;
    uint64_t haddr = ocerz_ld(reply_buf + 0x24, 8);
    if (off || !ocerz_low_base || !size || haddr >= OCERZ_LOW_LIMIT ||
        size > OCERZ_LOW_LIMIT - haddr)
        return;
    for (uint64_t p = haddr & ~(OCERZ_GUEST_PAGE_SIZE - 1); p < haddr + size; p += OCERZ_GUEST_PAGE_SIZE)
        if (ocerz_addr_committed(p) == 1) {
            mach_vm_deallocate(mach_task_self(), haddr, size);
            ocerz_st(reply_buf + 0x20, 4, KERN_NO_SPACE);
            ocerz_st(reply_buf + 0x24, 8, 0);
            return;
        }
}

/*
 * Whether a host range about to be moved into the guest can be seen by anyone
 * else.  Moving it used to switch the whole process to ordered memory, on the
 * grounds that a mach VM reply may hand over memory shared with another
 * process.  Most do not: libsystem_trace maps a private 256 KB buffer (tag
 * VM_MEMORY_GENEALOGY) and a read-only copy-on-write table that way, in nearly
 * every program that logs, so a single-threaded SQLite run went ordered for
 * them and took 0.62 s where plain takes 0.45 (Rosetta 0.30).  A region that
 * is private (or aliased only within this task), empty, or copy-on-write
 * without write permission has no other observer, nor has a hole; anything
 * else still asks for ordered memory, as does a range that cannot be
 * inspected.
 * OCERZ_NO_REMAP_PLAIN=1 asks for it on every relocation again.
 */
static int host_range_shared(uint64_t addr, uint64_t size)
{
    static int always = -1;
    if (always < 0)
        always = getenv("OCERZ_NO_REMAP_PLAIN") ? 1 : 0;
    if (always)
        return 1;
    uint64_t end = addr + size;
    while (addr < end) {
        mach_vm_address_t a = addr;
        mach_vm_size_t sz = 0;
        vm_region_extended_info_data_t ei;
        mach_msg_type_number_t c = VM_REGION_EXTENDED_INFO_COUNT;
        mach_port_t obj = MACH_PORT_NULL;
        if (mach_vm_region(mach_task_self(), &a, &sz, VM_REGION_EXTENDED_INFO, (vm_region_info_t)&ei, &c,
                           &obj) != KERN_SUCCESS)
            return 1;
        if (obj != MACH_PORT_NULL)
            mach_port_deallocate(mach_task_self(), obj);
        if (sz == 0)
            return 1;
        if (a >= end)
            break;
        int priv = ei.share_mode == SM_PRIVATE || ei.share_mode == SM_PRIVATE_ALIASED || ei.share_mode == SM_EMPTY;
        if (!priv && ei.share_mode == SM_COW) {
            mach_vm_address_t b = a;
            mach_vm_size_t bs = 0;
            vm_region_basic_info_data_64_t bi;
            mach_msg_type_number_t bc = VM_REGION_BASIC_INFO_COUNT_64;
            if (mach_vm_region(mach_task_self(), &b, &bs, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&bi, &bc,
                               &obj) != KERN_SUCCESS)
                return 1;
            if (obj != MACH_PORT_NULL)
                mach_port_deallocate(mach_task_self(), obj);
            priv = b == a && !(bi.max_protection & VM_PROT_WRITE);
        }
        if (!priv)
            return 1;
        addr = a + sz;
    }
    return 0;
}

static void mig_vm_reply_relocate(OcerzVM *vm, uint64_t reply_buf,
                                  int preserve_address,
                                  uint64_t requested_size,
                                  uint64_t alignment)
{
    uint64_t haddr = ocerz_ld(reply_buf + 0x24, 8);
    if (haddr == 0 || (haddr >= ocerz_arena_lo && haddr < ocerz_arena_hi))
        return;
    if (ocerz_cache_region((uintptr_t)haddr))
        return;
    if (ocerz_low_base && haddr >= OCERZ_LOW_LIMIT && haddr < OCERZ_TOP_LO &&
        (uint64_t)(uintptr_t)ocerz_g2h(haddr) == haddr && ocerz_addr_committed(haddr) == 1)
        return;
    if (preserve_address &&
        (uint64_t)(uintptr_t)ocerz_g2h(haddr) == haddr)
        return;
    mach_vm_address_t raddr = haddr;
    mach_vm_size_t rsize = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t objname = MACH_PORT_NULL;
    if (mach_vm_region(mach_task_self(), &raddr, &rsize, VM_REGION_BASIC_INFO_64,
                       (vm_region_info_t)&info, &cnt, &objname) != KERN_SUCCESS)
        return;
    if (objname != MACH_PORT_NULL)
        mach_port_deallocate(mach_task_self(), objname);
    if (raddr > haddr)
        return;

    uint64_t rend = (uint64_t)raddr + (uint64_t)rsize;
    int nregions = 1;
    if (requested_size == 0) {
        for (int i = 0; i < 4096; i++) {
            mach_vm_address_t na = rend; mach_vm_size_t ns = 0;
            vm_region_basic_info_data_64_t ni;
            mach_msg_type_number_t nc = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t no = MACH_PORT_NULL;
            if (mach_vm_region(mach_task_self(), &na, &ns,
                               VM_REGION_BASIC_INFO_64,
                               (vm_region_info_t)&ni, &nc, &no) != KERN_SUCCESS)
                break;
            if (no != MACH_PORT_NULL)
                mach_port_deallocate(mach_task_self(), no);
            if (na != rend)
                break;
            rend += ns;
            nregions++;
        }
    }
    uint64_t size = requested_size
        ? (requested_size + 0x3fffull) & ~0x3fffull
        : rend - haddr;
    if (size == 0 || size > UINT64_MAX - haddr)
        return;
    if (getenv("OCERZ_MACHMSG"))
        fprintf(stderr, "ocerz: MIGRELOC id=%u haddr=%#llx raddr=%#llx first_rsize=%#llx coalesced_size=%#llx nregions=%d prot=%d\n",
                (uint32_t)ocerz_ld(reply_buf + 0x14, 4), (unsigned long long)haddr,
                (unsigned long long)raddr, (unsigned long long)rsize, (unsigned long long)size,
                nregions, info.protection);
    int keep_address =
        preserve_address ||
        (ocerz_low_base && haddr < OCERZ_LOW_LIMIT &&
         size <= OCERZ_LOW_LIMIT - haddr);
    uint64_t gaddr;
    if (keep_address) {
        gaddr = haddr;
        invalidate_guest_mapping(vm, gaddr, size);
        if (ocerz_map_claim_region(gaddr, size,
                                   PROT_READ | PROT_WRITE) != OCERZ_OK) {
            if (preserve_address)
                return;
            keep_address = 0;
        }
    }
    if (!keep_address) {
        gaddr = alignment ? ocerz_map_anywhere_aligned(size, PROT_READ | PROT_WRITE, alignment)
                          : ocerz_map_donate(size);
        if (gaddr == 0)
            return;
        invalidate_guest_mapping(vm, gaddr, size);
    }
    mach_vm_address_t host_dst =
        (mach_vm_address_t)(uintptr_t)ocerz_g2h(gaddr);
    mach_vm_address_t dst = host_dst;
    vm_prot_t curp = 0, maxp = 0;
    if (host_range_shared(haddr, size))
        ocerz_jit_require_ordered(vm);
    kern_return_t kr = mach_vm_remap(mach_task_self(), &dst, size, 0,
                                     VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                     mach_task_self(), haddr, FALSE,
                                     &curp, &maxp, VM_INHERIT_DEFAULT);
    if (kr != KERN_SUCCESS || dst != host_dst) {
        ocerz_unmap(gaddr, size);
        return;
    }
    if (ENV_SET("OCERZ_MIGTRACE")) {
        fprintf(stderr,
                "ocerz: MIGMOVE id=%u host=%#llx size=%#llx guest=%#llx host_dst=%#llx prot=%d/%d\n",
                (uint32_t)ocerz_ld(reply_buf + 0x14, 4),
                (unsigned long long)haddr, (unsigned long long)size,
                (unsigned long long)gaddr, (unsigned long long)host_dst,
                curp, maxp);
        uint64_t scan_size = size < 0x200000 ? size : 0x200000;
        int found = 0;
        for (uint64_t off = 0; off + 8 <= scan_size && found < 32; off += 8) {
            uint64_t value = ocerz_ld(gaddr + off, 8);
            if (value >= haddr && value < haddr + size) {
                fprintf(stderr,
                        "ocerz: MIGSELF id=%u off=%#llx value=%#llx delta=%#llx\n",
                        (uint32_t)ocerz_ld(reply_buf + 0x14, 4),
                        (unsigned long long)off, (unsigned long long)value,
                        (unsigned long long)(value - haddr));
                found++;
            }
        }
    }
    if (!keep_address)
        mach_vm_deallocate(mach_task_self(), haddr, size);
    ocerz_st(reply_buf + 0x24, 8, gaddr);
    if (vm->strace)
        fprintf(stderr, "ocerz: mig_vm relocate host=%#llx size=%#llx -> guest=%#llx\n",
                (unsigned long long)haddr, (unsigned long long)size,
                (unsigned long long)gaddr);
}

static void ocerz_reply_relocate_ool(uint64_t reply_buf, uint32_t recv_size,
                                     int trap)
{
    uint32_t bits = (uint32_t)ocerz_ld(reply_buf, 4);
    if (!(bits & 0x80000000u))
        return;
    uint32_t sz = (uint32_t)ocerz_ld(reply_buf + 4, 4);
    if (recv_size && recv_size < sz)
        sz = recv_size;
    uint32_t dcnt = (uint32_t)ocerz_ld(reply_buf + 0x18, 4);
    if (dcnt == 0 || dcnt > 4096)
        return;
    static int rlog = -1;
    if (rlog < 0) rlog = getenv("OCERZ_MACHMSG") ? 1 : 0;
    static int ooltrace = -1;
    if (ooltrace < 0) ooltrace = getenv("OCERZ_OOLTRACE") ? 1 : 0;
    uint32_t reply_id = (uint32_t)ocerz_ld(reply_buf + 0x14, 4);
    uint64_t off = 0x1c;
    for (uint32_t d = 0; d < dcnt; d++) {
        if (off + 12 > sz)
            break;
        uint8_t type = (uint8_t)ocerz_ld(reply_buf + off + 11, 1);
        if (type == 0) { off += 12; continue; }
        if (type == 4) { off += 16; continue; }
        if (type == 1 || type == 2 || type == 3) {
            if (off + 16 > sz)
                break;
            uint64_t ool_addr = ocerz_ld(reply_buf + off, 8);
            uint32_t ool_n = (uint32_t)ocerz_ld(reply_buf + off + 12, 4);
            mach_msg_descriptor_t raw_descriptor;
            memcpy(&raw_descriptor, ocerz_g2h(reply_buf + off),
                   sizeof raw_descriptor);

            uint64_t bytes = (type == 2) ? (uint64_t)ool_n * 4u : ool_n;
            int host_owned = ool_addr &&
                             !ocerz_host_in_guest_reservation(
                                 (const void *)(uintptr_t)ool_addr) &&
                             !ocerz_cache_region((uintptr_t)ool_addr);
            if (rlog)
                fprintf(stderr, "ocerz: REPLY-OOL(t%d)[%d] type=%u ool_addr=%#llx bytes=%#llx host=%d\n",
                        trap, (int)getpid(), type, (unsigned long long)ool_addr,
                        (unsigned long long)bytes, host_owned);
            if (host_owned && bytes) {
                uint64_t gb = bytes <= OCERZ_OOL_COPY_MAX
                    ? ocerz_map_anywhere((bytes + 0x3fffull) & ~0x3fffull,
                                         PROT_READ | PROT_WRITE)
                    : 0;
                if (gb) {
                    memcpy(ocerz_g2h(gb), (const void *)(uintptr_t)ool_addr, (size_t)bytes);
                    ocerz_st(reply_buf + off, 8, gb);
                    if (ooltrace)
                        fprintf(stderr, "ocerz: OOLTRACE-COPY(t%d)[%d] id=%u type=%u gb=%#llx..%#llx bytes=%#llx\n",
                                trap, (int)getpid(), reply_id, type,
                                (unsigned long long)gb,
                                (unsigned long long)(gb + bytes), (unsigned long long)bytes);
                } else {
                    ocerz_st(reply_buf + off, 8, 0);
                    ocerz_st(reply_buf + off + 12, 4, 0);
                }
                ocerz_release_received_ool(&raw_descriptor, type, ool_addr,
                                           bytes, gb != 0);
            }
            off += 16;
            continue;
        }
        if (ooltrace)
            fprintf(stderr, "ocerz: OOLTRACE-BREAK(t%d)[%d] id=%u off=%#llx type=%u (remaining desc left raw)\n",
                    trap, (int)getpid(), reply_id, (unsigned long long)off,
                    (uint8_t)ocerz_ld(reply_buf + off + 11, 1));
        break;
    }
}

static void ocerz_reply_alias_iokit(OcerzVM *vm, uint64_t reply_buf,
                                    uint32_t recv_size)
{
    if (!ocerz_low_base || !reply_buf)
        return;
    uint32_t reply_id = (uint32_t)ocerz_ld(reply_buf + 0x14, 4);
    if (reply_id < 2900 || reply_id > 2999)
        return;
    uint64_t sz = (uint32_t)ocerz_ld(reply_buf + 4, 4);
    if (recv_size && sz > recv_size)
        sz = recv_size;
    if (sz > 0x200)
        sz = 0x200;
    static int alog = -1;
    if (alog < 0) alog = getenv("OCERZ_MACHLEAK") != NULL ? 1 : 0;
    int tries = 0;
    for (uint64_t off = 0x20; off + 8 <= sz && tries < 8; off += 4) {
        uint64_t v = ocerz_ld(reply_buf + off, 8);
        if (v < 0x1000000ull || v >= OCERZ_LOW_LIMIT)
            continue;
        if (v & 0xfffull) {
            static int inner = -1;
            if (inner < 0) inner = getenv("OCERZ_NO_IOKIT_INNER_PTR") ? 0 : 1;
            int dprot;
            if (!inner || (v & 7) || !ocerz_host_region_is_device(v, &dprot))
                continue;
            int sp = ocerz_addr_prot(v);
            if (sp > 0 && !alias_page_ours(v & ~(uint64_t)(OCERZ_HOST_PAGE_SIZE - 1))) {
                if (ENV_SET("OCERZ_MIGTRACE"))
                    fprintf(stderr, "ocerz: IOKIT-COLLIDE[%d] id=%u off=%#llx pointer=%#llx: the guest has its own memory there\n",
                            (int)getpid(), reply_id, (unsigned long long)off, (unsigned long long)v);
                continue;
            }
        }
        int slot_prot = ocerz_addr_prot(v);
        if (alog) {
            mach_vm_address_t raw = v;
            mach_vm_size_t raw_size = 0;
            vm_region_basic_info_data_64_t raw_info;
            mach_msg_type_number_t raw_count = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t raw_object = MACH_PORT_NULL;
            kern_return_t raw_kr = mach_vm_region(
                mach_task_self(), &raw, &raw_size,
                VM_REGION_BASIC_INFO_64,
                (vm_region_info_t)&raw_info, &raw_count, &raw_object);
            if (raw_object != MACH_PORT_NULL)
                mach_port_deallocate(mach_task_self(), raw_object);
            fprintf(stderr,
                    "ocerz: IOKIT-CANDIDATE[%d] id=%u off=%#llx addr=%#llx slot_prot=%d raw_kr=%d raw=%#llx+%#llx raw_prot=%d\n",
                    (int)getpid(), reply_id, (unsigned long long)off,
                    (unsigned long long)v, slot_prot, raw_kr,
                    (unsigned long long)raw,
                    (unsigned long long)raw_size,
                    raw_kr == KERN_SUCCESS ? raw_info.protection : -1);
        }
        if (slot_prot >= 0 && (slot_prot & PROT_READ)) {
            alias_refresh_if_stale(vm, v);
            continue;
        }
        tries++;
        int rc = ocerz_alias_raw_region(vm, v);
        if (alog)
            fprintf(stderr,
                    "ocerz: IOKIT-ALIAS[%d] id=%u off=%#llx addr=%#llx rc=%d\n",
                    (int)getpid(), reply_id, (unsigned long long)off,
                    (unsigned long long)v, rc);
    }
}

static void ocerz_vmmsg_trace(const char *phase, uint64_t msg, uint32_t size_limit)
{
    static int enabled = -1;
    if (enabled < 0)
        enabled = getenv("OCERZ_VMMSG") ? 1 : 0;
    if (!enabled || !msg)
        return;

    uint32_t id = (uint32_t)ocerz_ld(msg + 0x14, 4);
    if (!(((id >= 4800 && id <= 4826) ||
           (id >= 4900 && id <= 4926)) &&
          id != 4815 && id != 4816 && id != 4915 && id != 4916) &&
        !(id >= 10050 && id <= 10054) &&
        !(id >= 10150 && id <= 10154))
        return;

    uint32_t size = (uint32_t)ocerz_ld(msg + 4, 4);
    if (size == 0 && id >= 10050 && id <= 10054)
        size = 0x90;
    if (size_limit && size > size_limit)
        size = size_limit;
    if (size > 0x90)
        size = 0x90;
    fprintf(stderr, "ocerz: VMMSG-%s[%d] id=%u bits=%#x size=%#x",
            phase, (int)getpid(), id, (uint32_t)ocerz_ld(msg, 4), size);
    for (uint64_t off = 0x18; off + 8 <= size; off += 8)
        fprintf(stderr, " +%#llx=%#llx", (unsigned long long)off,
                (unsigned long long)ocerz_ld(msg + off, 8));
    fprintf(stderr, "\n");
}

static int thread_act_emulate(OcerzCPU *cpu, uint64_t buf, uint32_t id, uint32_t rcv_size)
{
    static int off = -1;
    if (off < 0) off = getenv("OCERZ_NO_THREADACT") ? 1 : 0;
    uint32_t need = id == 3603 ? 40 + 44 * 4 + 8 : 36 + 8;
    if (off || rcv_size < need)
        return 0;
    uint32_t port = (uint32_t)ocerz_ld(buf + 8, 4), reply_port = (uint32_t)ocerz_ld(buf + 12, 4);
    uint32_t st[44], cnt = 0;
    int kr;
    if (id == 3605) {
        kr = ocerz_vm_thread_suspend(cpu, port);
    } else if (id == 3606) {
        kr = ocerz_vm_thread_resume(port);
    } else {
        uint32_t flavor = (uint32_t)ocerz_ld(buf + 32, 4), want = (uint32_t)ocerz_ld(buf + 36, 4);
        uint64_t g[16], rip, rfl;
        if ((flavor != 4 && flavor != 7) || ocerz_vm_thread_regs(port, g, &rip, &rfl) < 0)
            return 0;
        uint64_t s[21] = { g[OCERZ_RAX], g[OCERZ_RBX], g[OCERZ_RCX], g[OCERZ_RDX],
                           g[OCERZ_RDI], g[OCERZ_RSI], g[OCERZ_RBP], g[OCERZ_RSP],
                           g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15],
                           rip, rfl | OCERZ_FLAG_FIXED1, 0x2b, 0, 0 };
        uint32_t at = 0;
        if (flavor == 7) {
            st[0] = 4;
            st[1] = 42;
            at = 2;
        }
        memcpy(st + at, s, sizeof s);
        cnt = at + 42;
        kr = want < cnt ? KERN_INVALID_ARGUMENT : KERN_SUCCESS;
    }
    if (kr < 0)
        return 0;
    uint32_t size = (id == 3603 && kr == KERN_SUCCESS) ? 40 + cnt * 4 : 36;
    ocerz_st(buf + 0, 4, 0x1200);
    ocerz_st(buf + 4, 4, size);
    ocerz_st(buf + 8, 4, 0);
    ocerz_st(buf + 12, 4, reply_port);
    ocerz_st(buf + 16, 4, 0);
    ocerz_st(buf + 20, 4, id + 100);
    ocerz_st(buf + 24, 8, 0x0000000100000000ull);
    ocerz_st(buf + 32, 4, (uint32_t)kr);
    if (size > 36) {
        ocerz_st(buf + 36, 4, cnt);
        for (uint32_t i = 0; i < cnt; i++)
            ocerz_st(buf + 40 + 4 * i, 4, st[i]);
    }
    ocerz_st(buf + size, 4, 0);
    ocerz_st(buf + size + 4, 4, 8);
    mach_ret(cpu, KERN_SUCCESS);
    return 1;
}

static int guest_vm_allocate_apply(OcerzVM *vm, uint64_t addrp, uint64_t size, uint64_t flags)
{
    if (!(flags & 1)) {
        uint64_t want = addrp ? ocerz_ld(addrp, 8) : 0;
        memtrace("vm_alloc", want, size, 0, (int)flags);
        invalidate_guest_mapping(vm, want, size);
        if (want == 0 ||
            (ocerz_map_claim_fixed(want, size, PROT_READ | PROT_WRITE) != OCERZ_OK &&
             ocerz_map_claim_region(want, size, PROT_READ | PROT_WRITE) != OCERZ_OK &&
             (ocerz_mem_register_range(want, want + size) != OCERZ_OK ||
              ocerz_map_claim_region(want, size, PROT_READ | PROT_WRITE) != OCERZ_OK))) {
            if (vm->strace)
                fprintf(stderr, "ocerz: mach_vm_allocate FIXED denied want=%#llx size=%#llx flags=%#llx\n",
                        (unsigned long long)want, (unsigned long long)size,
                        (unsigned long long)flags);
            return OCERZ_MACH_KERN_NO_SPACE;
        }
        return OCERZ_MACH_KERN_SUCCESS;
    }
    uint64_t gaddr = ocerz_map_anywhere(size, PROT_READ | PROT_WRITE);
    if (gaddr == 0)
        return OCERZ_MACH_KERN_NO_SPACE;
    invalidate_guest_mapping(vm, gaddr, size);
    if (addrp != 0)
        ocerz_st(addrp, 8, gaddr);
    return OCERZ_MACH_KERN_SUCCESS;
}

static int guest_vm_deallocate_apply(OcerzVM *vm, uint64_t addr, uint64_t size)
{
    memtrace("vm_dealloc", addr, size, 0, 0);
    invalidate_guest_mapping(vm, addr, size);
    ocerz_unmap(addr, size);
    return OCERZ_MACH_KERN_SUCCESS;
}

static int guest_vm_protect_apply(OcerzVM *vm, uint64_t addr, uint64_t size, int prot)
{
    memtrace("vm_protect", addr, size, prot, 0);
    invalidate_guest_mapping(vm, addr, size);
    ocerz_protect(addr, size, prot);
    return OCERZ_MACH_KERN_SUCCESS;
}

int ocerz_guest_vm_allocate(struct OcerzVM *vm, OcerzCPU *cpu, uint64_t task, uint64_t addrp,
                            uint64_t size, int flags)
{
    (void)cpu;
    if (task != mach_task_self())
        return mach_vm_allocate((vm_map_t)task, (mach_vm_address_t *)ocerz_g2h(addrp), size, flags);
    return guest_vm_allocate_apply(vm, addrp, size, (uint64_t)(uint32_t)flags);
}

int ocerz_guest_vm_deallocate(struct OcerzVM *vm, OcerzCPU *cpu, uint64_t task, uint64_t addr,
                              uint64_t size)
{
    (void)cpu;
    if (task != mach_task_self())
        return mach_vm_deallocate((vm_map_t)task, addr, size);
    if (!ocerz_mem_overlaps(addr, size)) {
        invalidate_guest_mapping(vm, addr, size);
        return mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)(uintptr_t)ocerz_g2h(addr), size);
    }
    return guest_vm_deallocate_apply(vm, addr, size);
}

int ocerz_guest_vm_protect(struct OcerzVM *vm, OcerzCPU *cpu, uint64_t task, uint64_t addr,
                           uint64_t size, int set_maximum, int prot)
{
    (void)cpu;
    if (task != mach_task_self())
        return mach_vm_protect((vm_map_t)task, addr, size, set_maximum, prot);
    if (!ocerz_mem_overlaps(addr, size)) {
        invalidate_guest_mapping(vm, addr, size);
        return mach_vm_protect(mach_task_self(), (mach_vm_address_t)(uintptr_t)ocerz_g2h(addr), size,
                               set_maximum, prot);
    }
    return guest_vm_protect_apply(vm, addr, size, prot);
}

static int dispatch_mach(OcerzVM *vm, OcerzCPU *cpu, int num)
{
    {
        static int scpu = -2;
        if (scpu == -2) {
            const char *e2 = getenv("OCERZ_STRACE_CPU");
            scpu = e2 ? atoi(e2) : -1;
        }
        if ((int)cpu->cpu_number == scpu)
            fprintf(stderr, "ocerz: SC[%d] cpu#%u mach %d rdi=%#llx rsi=%#llx rdx=%#llx rip=%#llx gs=%#llx gs18=%#llx ic=%#llx\n",
                    (int)getpid(), cpu->cpu_number, num,
                    (unsigned long long)cpu->gpr[OCERZ_RDI],
                    (unsigned long long)cpu->gpr[OCERZ_RSI],
                    (unsigned long long)cpu->gpr[OCERZ_RDX],
                    (unsigned long long)cpu->rip,
                    (unsigned long long)cpu->gs_base,
                    (unsigned long long)(ocerz_addr_readable(cpu->gs_base + 0x18)
                                         ? ocerz_ld(cpu->gs_base + 0x18, 8) : 0),
                    (unsigned long long)vm->insn_count);
    }
    uint64_t a[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    a[0] = cpu->gpr[OCERZ_RDI];
    a[1] = cpu->gpr[OCERZ_RSI];
    a[2] = cpu->gpr[OCERZ_RDX];
    a[3] = cpu->gpr[OCERZ_R10];
    a[4] = cpu->gpr[OCERZ_R8];
    a[5] = cpu->gpr[OCERZ_R9];

    static int portlog = -1;
    if (portlog < 0) portlog = getenv("OCERZ_PORTLOG") != NULL ? 1 : 0;
    if (portlog &&
        (num == 17 || num == 18 || num == 19 || num == 25))
        fprintf(stderr,
                "ocerz: PORT-DROP[%d] trap=%d name=%#llx a2=%#llx a3=%#llx rip=%#llx\n",
                (int)getpid(), num, (unsigned long long)a[1],
                (unsigned long long)a[2], (unsigned long long)a[3],
                (unsigned long long)cpu->rip);

    switch (num) {
    case 10:
        mach_ret(cpu, (uint64_t)guest_vm_allocate_apply(vm, a[1], a[2], a[3]));
        break;
    case 11: {

        if (a[3] != 0)
            ocerz_st(a[3], 4, 0 );
        mach_ret(cpu, OCERZ_MACH_KERN_SUCCESS);
        break;
    }
    case 12:
        mach_ret(cpu, (uint64_t)guest_vm_deallocate_apply(vm, a[1], a[2]));
        break;
    case 14:
        mach_ret(cpu, (uint64_t)guest_vm_protect_apply(vm, a[1], a[2], (int)a[4]));
        break;
    case 15: {
        uint64_t size = a[2];
        uint64_t mask = a[3];
        uint64_t flags = a[4];
        static int vmlog = -1; static int vmlogn;
        if (vmlog < 0) vmlog = getenv("OCERZ_MACHSLOW") ? 1 : 0;
        if (vmlog && vmlogn < 60) {
            vmlogn++;
            fprintf(stderr, "ocerz: VMMAP[%d] cpu#%u want=%#llx size=%#llx mask=%#llx flags=%#llx rip=%#llx\n",
                    (int)getpid(), cpu->cpu_number,
                    (unsigned long long)(a[1] && !(flags & 1) ? ocerz_ld(a[1], 8) : 0),
                    (unsigned long long)size, (unsigned long long)mask,
                    (unsigned long long)flags, (unsigned long long)cpu->rip);
        }
        if (!(flags & 1)) {
            uint64_t want = a[1] ? ocerz_ld(a[1], 8) : 0;
            memtrace("vm_map", want, size, 0, (int)flags);
            if (want == 0 ||
                (ocerz_map_claim_fixed(want, size, PROT_READ | PROT_WRITE) != OCERZ_OK &&
                 ocerz_map_claim_region(want, size, PROT_READ | PROT_WRITE) != OCERZ_OK &&
                 (ocerz_mem_register_range(want, want + size) != OCERZ_OK ||
                  ocerz_map_claim_region(want, size, PROT_READ | PROT_WRITE) != OCERZ_OK))) {
                {
                    static int dlog = -1;
                    static _Atomic unsigned long long dn;
                    if (dlog < 0) dlog = getenv("OCERZ_DENYLOG") ? 1 : 0;
                    unsigned long long dcur = ++dn;
                    if (vm->strace || (dlog && ((dcur & 0x3ff) == 0 || dcur < 8)))
                        fprintf(stderr, "ocerz: mach_vm_map FIXED denied n=%llu want=%#llx size=%#llx mask=%#llx flags=%#llx rip=%#llx\n",
                                dcur, (unsigned long long)want, (unsigned long long)size,
                                (unsigned long long)mask, (unsigned long long)flags,
                                (unsigned long long)cpu->rip);
                }
                mach_ret(cpu, OCERZ_MACH_KERN_NO_SPACE);
                break;
            }
            invalidate_guest_mapping(vm, want, size);
            mach_ret(cpu, OCERZ_MACH_KERN_SUCCESS);
            break;
        }
        uint64_t gaddr = mask ? ocerz_map_anywhere_aligned(size, PROT_READ | PROT_WRITE, mask + 1)
                              : ocerz_map_anywhere(size, PROT_READ | PROT_WRITE);
        if (gaddr == 0) {
            mach_ret(cpu, OCERZ_MACH_KERN_NO_SPACE);
            break;
        }
        invalidate_guest_mapping(vm, gaddr, size);
        if (a[1] != 0)
            ocerz_st(a[1], 8, gaddr);
        mach_ret(cpu, OCERZ_MACH_KERN_SUCCESS);
        break;
    }
    case 16: {
        uint64_t gname16 = a[2];
        if (a[2] != 0)
            a[2] = (uint64_t)(uintptr_t)ocerz_g2h(a[2]);
        uint64_t r16 = ocerz_host_mach_trap(num, a);
        mach_ret(cpu, r16);
        if (portlog && r16 == 0 && gname16)
            fprintf(stderr,
                    "ocerz: PORT-NEW[%d] alloc right=%llu name=%#llx rip=%#llx\n",
                    (int)getpid(), (unsigned long long)a[1],
                    (unsigned long long)ocerz_ld(gname16, 4),
                    (unsigned long long)cpu->rip);
        break;
    }
    case 24: {
        uint64_t gname24 = a[3];
        if (a[1] != 0)
            a[1] = (uint64_t)(uintptr_t)ocerz_g2h(a[1]);
        if (a[3] != 0)
            a[3] = (uint64_t)(uintptr_t)ocerz_g2h(a[3]);
        uint64_t r24 = ocerz_host_mach_trap(num, a);
        mach_ret(cpu, r24);
        if (portlog && r24 == 0 && gname24)
            fprintf(stderr,
                    "ocerz: PORT-NEW[%d] construct name=%#llx rip=%#llx\n",
                    (int)getpid(),
                    (unsigned long long)ocerz_ld(gname24, 4),
                    (unsigned long long)cpu->rip);
        break;
    }
    case 40: {

        if (a[3] != 0)
            a[3] = (uint64_t)(uintptr_t)ocerz_g2h(a[3]);
        if (a[4] != 0)
            a[4] = (uint64_t)(uintptr_t)ocerz_g2h(a[4]);
        mach_ret(cpu, ocerz_host_mach_trap(num, a));
        break;
    }
    case 18:
    case 19:
    case 20:
    case 21:
    case 22:
    case 23:
    case 25:
    case 26:
    case 27:
    case 28:
    case 29:
    case 33:
    case 34:
    case 35:
    case 36:
    case 37:
    case 38:
    case 39:
    case 50:
    case 59:
    case 60:
    case 61:
    case 70: {
        if (num == 70) {
            if (a[1] != 0)
                a[1] = (uint64_t)(uintptr_t)ocerz_g2h(a[1]);
            if (a[3] != 0)
                a[3] = (uint64_t)(uintptr_t)ocerz_g2h(a[3]);
        }
        static int plog = -1;
        if (plog < 0) plog = getenv("OCERZ_PORTLOG") ? 1 : 0;
        if (plog && (num == 18 || num == 19))
            fprintf(stderr, "ocerz: PORTLOG[%d] %s name=%#llx right=%#llx delta=%#llx\n",
                    (int)getpid(), mach_trap_name(num), (unsigned long long)a[1],
                    (unsigned long long)a[2], (unsigned long long)a[3]);
        cpu->block_nokick = num == 36 || num == 37 || num == 38 || num == 39;
        cpu->block_since_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        uint64_t rg = ocerz_host_mach_trap(num, a);
        cpu->block_since_ns = 0;
        cpu->block_nokick = 0;
        {
            static int klog3 = -1;
            if (klog3 < 0) klog3 = getenv("OCERZ_KICKLOG") ? 1 : 0;
            if (klog3 && rg == 14)
                fprintf(stderr, "ocerz: KICKRET[%d] cpu#%u %s -> ABORTED rip=%#llx\n",
                        (int)getpid(), cpu->cpu_number, mach_trap_name(num),
                        (unsigned long long)cpu->rip);
        }
        mach_ret(cpu, rg);
        break;
    }
    case 31: {
        uint64_t gmsg31 = a[0];

        uint64_t vm_region_req31 = (uint64_t)-1;
        if (gmsg31 != 0 && (a[1] & 0x1) &&
            (uint32_t)ocerz_ld(gmsg31 + 4, 4) >= 0x28) {
            uint32_t sid31 = (uint32_t)ocerz_ld(gmsg31 + 0x14, 4);
            if (sid31 == 4815 || sid31 == 4816)
                vm_region_req31 = ocerz_ld(gmsg31 + 0x20, 8);
        }
        struct ocerz_ool_save sv31[64];
        int nsv31 = 0;
        if (gmsg31 != 0)
            nsv31 = ocerz_send_xlate_descriptors(gmsg31, (uint32_t)ocerz_ld(gmsg31 + 4, 4), sv31, 64);
        struct tc_policy_save tc31 = { 0 };
        int tcget31 = 0;
        if (gmsg31 != 0 && (a[1] & 0x1)) {
            tcget31 = tc_policy_get_request(gmsg31);
            tc_policy_send(gmsg31, (uint32_t)ocerz_ld(gmsg31 + 4, 4), &tc31);
        }
        ocerz_vmmsg_trace("REQ", gmsg31,
                          gmsg31 ? (uint32_t)ocerz_ld(gmsg31 + 4, 4) : 0);
        if ((a[1] & 0x2) && gmsg31)
            disarm_guest_buffer(cpu, gmsg31, (uint32_t)a[3]);
        if (a[0] != 0)
            a[0] = (uint64_t)(uintptr_t)ocerz_g2h(a[0]);
        cpu->last_rcv_name = (a[1] & 0x2) ? (uint32_t)a[4] : 0;
        cpu->block_since_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        uint64_t r31 = ocerz_host_mach_trap(num, a);
        cpu->block_since_ns = 0;
        {
            static int norlk31 = -1;
            if (norlk31 < 0) norlk31 = getenv("OCERZ_NO_RCV_TIMEOUT_KICK") ? 1 : 0;
        }
        mach_ret(cpu, r31);
        if (nsv31)
            ocerz_send_restore_descriptors(gmsg31, sv31, nsv31);
        tc_policy_send_done(&tc31, r31);
        if (tcget31 && (a[1] & 0x2) && r31 == 0)
            tc_policy_get_reply(gmsg31, (uint32_t)a[3]);
        if (gmsg31 != 0 && (a[1] & 0x2) && r31 == 0)
            ocerz_vmmsg_trace("REPLY", gmsg31, (uint32_t)a[3]);
        if (gmsg31 != 0 && (a[1] & 0x2) && r31 == 0)
            ocerz_reply_xlate_vm_region(gmsg31, (uint32_t)a[3], vm_region_req31);
        if (gmsg31 != 0 && (a[1] & 0x2) && r31 == 0)
            ocerz_reply_relocate_ool(gmsg31, (uint32_t)a[3], 31);
        if (gmsg31 != 0 && (a[1] & 0x2) && r31 == 0)
            ocerz_reply_alias_iokit(vm, gmsg31, (uint32_t)a[3]);
        if (gmsg31 != 0 && (a[1] & 0x2) && r31 == 0) {
            uint64_t ssz31 = (uint32_t)ocerz_ld(gmsg31 + 4, 4);
            if (a[3] && ssz31 > (uint32_t)a[3])
                ssz31 = (uint32_t)a[3];
            ocerz_shadow_scan("msg31",
                              (uint32_t)ocerz_ld(gmsg31 + 0x14, 4),
                              gmsg31, ssz31);
        }
        if (gmsg31 != 0 && ocerz_mach_err_interesting(r31))
            ocerz_log_mach_send_err(31, r31, a, gmsg31, cpu);
        break;
    }
    case 43: {
        if (a[2] != 0)
            a[2] = (uint64_t)(uintptr_t)ocerz_g2h(a[2]);
        mach_ret(cpu, ocerz_host_mach_trap(num, a));
        break;
    }
    case 44:
    case 45: {
        if (a[2] != 0)
            a[2] = (uint64_t)(uintptr_t)ocerz_g2h(a[2]);
        mach_ret(cpu, ocerz_host_mach_trap(num, a));
        break;
    }
    case 46: {
        if (a[1] != 0)
            a[1] = (uint64_t)(uintptr_t)ocerz_g2h(a[1]);
        mach_ret(cpu, ocerz_host_mach_trap(num, a));
        break;
    }
    case 47: {
        uint32_t msgh_id = (uint32_t)(a[4] >> 32);
        uint64_t reply_buf = a[0];
        int vector_mode = (a[1] & 0x100000000ull) != 0;
        uint64_t request_buf = reply_buf;
        if (vector_mode && request_buf != 0)
            request_buf = ocerz_ld(request_buf, 8);
        uint32_t thread_info_flavor = 0;
        if (request_buf != 0 && msgh_id == 3612 &&
            (uint32_t)ocerz_ld(request_buf + 4, 4) >= 0x24)
            thread_info_flavor = (uint32_t)ocerz_ld(request_buf + 0x20, 4);
        int sc_map_request = msgh_id == 10052;
        uint32_t sc_uid = 0;
        uint32_t sc_segment = 0;
        uint64_t vm_result_size = 0;
        uint64_t vm_result_alignment = 0;
        if (request_buf != 0 && msgh_id == 10054)
            sc_uid = (uint32_t)ocerz_ld(request_buf + 0x30, 4);
        else if (request_buf != 0 && sc_map_request) {
            sc_uid = (uint32_t)ocerz_ld(request_buf + 0x20, 4);
            sc_segment = (uint32_t)ocerz_ld(request_buf + 0x24, 4);
        }
        if (request_buf != 0 && msgh_id == 4800)
            vm_result_size = ocerz_ld(request_buf + 0x28, 8);
        else if (request_buf != 0 &&
                 (msgh_id == 4811 || msgh_id == 4813))
            vm_result_size = ocerz_ld(request_buf + 0x38, 8);
        int vm_fixed_keep = request_buf != 0 && msgh_id == 4811 &&
            !((uint32_t)ocerz_ld(request_buf + 0x48, 4) & (VM_FLAGS_ANYWHERE | VM_FLAGS_OVERWRITE));
        if (request_buf != 0 && msgh_id == 4811 &&
            ((uint32_t)ocerz_ld(request_buf + 0x48, 4) & VM_FLAGS_ANYWHERE)) {
            uint64_t mask = ocerz_ld(request_buf + 0x40, 8);
            if (mask && mask < (1ull << 37) && (mask & (mask + 1)) == 0)
                vm_result_alignment = mask + 1;
        }
        uint64_t vm_region_req = (uint64_t)-1;
        if (request_buf != 0 && (msgh_id == 4815 || msgh_id == 4816) &&
            (uint32_t)ocerz_ld(request_buf + 4, 4) >= 0x28)
            vm_region_req = ocerz_ld(request_buf + 0x20, 8);

        a[6] = ocerz_ld(cpu->gpr[OCERZ_RSP] + 8, 8);
        a[7] = ocerz_ld(cpu->gpr[OCERZ_RSP] + 16, 8);
        if ((a[1] & 0x2) && reply_buf) {
            if (vector_mode)
                disarm_guest_buffer(cpu, ocerz_ld(reply_buf + 8, 8), (uint32_t)ocerz_ld(reply_buf + 20, 4));
            else
                disarm_guest_buffer(cpu, reply_buf, (uint32_t)a[6]);
        }
        if (!vector_mode && request_buf && (a[1] & 0x3) == 0x3 &&
            (msgh_id == 3603 || msgh_id == 3605 || msgh_id == 3606) &&
            thread_act_emulate(cpu, request_buf, msgh_id, (uint32_t)a[6]))
            break;

        struct ocerz_ool_save sv47[64];
        int nsv47 = 0;
        if (reply_buf != 0) {
            if (vector_mode) {

                uint32_t sc = (a[1] & 0x1) ? (uint32_t)(a[2] >> 32) : 0;
                uint32_t rc = (a[1] & 0x2) ? (uint32_t)(a[6] & 0xffffffffu) : 0;
                nsv47 = ocerz_send_xlate_vector(reply_buf, sc > rc ? sc : rc,
                                                (a[1] & 0x1) != 0, (a[1] & 0x2) != 0, sv47, 64);
            } else
                nsv47 = ocerz_send_xlate_descriptors(reply_buf, (uint32_t)(a[2] >> 32), sv47, 64);
        }
        struct tc_policy_save tc47 = { 0 };
        int tcget47 = 0;
        if (!vector_mode && request_buf && (a[1] & 0x1)) {
            tcget47 = tc_policy_get_request(request_buf);
            tc_policy_send(request_buf, (uint32_t)(a[2] >> 32), &tc47);
        }
        if (a[0] != 0)
            a[0] = (uint64_t)(uintptr_t)ocerz_g2h(a[0]);

        {
            static int g_lstimeout = -1;
            if (g_lstimeout < 0) g_lstimeout = getenv("OCERZ_LSTIMEOUT") ? 1 : 0;
            if (g_lstimeout && reply_buf != 0 && (a[1] & 0x1) && (a[1] & 0x2) && !(a[1] & 0x100)) {
                uint32_t mid = (uint32_t)(a[4] >> 32);
                if (mid >= 10000 && mid < 10100) {
                    a[1] |= 0x100;
                    a[7] = 1500;
                    if (getenv("OCERZ_MACHMSG"))
                        fprintf(stderr, "ocerz: LSTIMEOUT forcing 1500ms RCV timeout on id=%u\n", mid);
                }
            }
        }
        if (ENV_SET("OCERZ_MSGTIMEOUT"))
            fprintf(stderr, "ocerz: MSG2 opts=%#llx rcv_timeout_arg=%#llx a6=%#llx rsp=%#llx\n",
                    (unsigned long long)a[1], (unsigned long long)a[7],
                    (unsigned long long)a[6], (unsigned long long)cpu->gpr[OCERZ_RSP]);

        if (request_buf != 0)
            ocerz_vmmsg_trace("REQ", request_buf, (uint32_t)(a[2] >> 32));
        static int iokiterr = -1, iokitsel = -2;
        if (iokiterr < 0)
            iokiterr = getenv("OCERZ_IOKITERR") ? 1 : 0;
        if (iokitsel == -2) {
            const char *e = getenv("OCERZ_IOKITSEL");
            iokitsel = !e ? -1 : strcmp(e, "all") == 0 ? 0x7fffffff : atoi(e);
        }
        uint8_t ioreq[0x200 + 8];
        uint32_t ioreq_n = 0;
        if ((iokiterr || iokitsel >= 0) && request_buf && (a[1] & 0x1) && (uint32_t)ocerz_ld(request_buf + 0x14, 4) == 2865) {
            uint32_t n = (uint32_t)(a[2] >> 32);
            ioreq_n = n > 0x200 ? 0x200u : n;
            for (uint32_t k = 0; k < ioreq_n; k += 8) {
                uint64_t v = ocerz_addr_readable(request_buf + k + 7) ? ocerz_ld(request_buf + k, 8) : 0;
                memcpy(ioreq + k, &v, 8);
            }
        }
        {
            static uint64_t needle;
            static int needle_init;
            if (!needle_init) {
                const char *e = getenv("OCERZ_MSGNEEDLE");
                needle = e ? strtoull(e, NULL, 0) : 0;
                needle_init = 1;
            }
            if (needle && request_buf && (a[1] & 0x1)) {
                uint32_t nsize = (uint32_t)(a[2] >> 32);
                if (nsize > 0x10000)
                    nsize = 0x10000;
                for (uint32_t off = 0; off + 8 <= nsize; off += 4) {
                    if (!ocerz_addr_readable(request_buf + off) || !ocerz_addr_readable(request_buf + off + 7))
                        break;
                    if (ocerz_ld(request_buf + off, 8) != needle)
                        continue;
                    fprintf(stderr, "ocerz: MSGNEEDLE[%d] id=%u size=%#x off=%#x bits=%#x rport=%#x near:",
                            (int)getpid(), (uint32_t)ocerz_ld(request_buf + 0x14, 4), nsize, off,
                            (uint32_t)ocerz_ld(request_buf, 4), (uint32_t)ocerz_ld(request_buf + 8, 4));
                    for (int k = -4; k < 6; k++) {
                        uint64_t at = request_buf + off + (int64_t)k * 8;
                        if (at >= request_buf && ocerz_addr_readable(at) && ocerz_addr_readable(at + 7))
                            fprintf(stderr, " %s%#llx", k == 0 ? "*" : "", (unsigned long long)ocerz_ld(at, 8));
                    }
                    fprintf(stderr, "\n");
                    if ((uint32_t)ocerz_ld(request_buf + 0x14, 4) == 2865 && !((uint32_t)ocerz_ld(request_buf, 4) & 0x80000000u)) {
                        uint32_t sel = (uint32_t)ocerz_ld(request_buf + 0x20, 4);
                        uint32_t nsc = (uint32_t)ocerz_ld(request_buf + 0x24, 4);
                        uint64_t ib = request_buf + 0x28 + 8ull * nsc;
                        uint32_t nib = (uint32_t)ocerz_ld(ib, 4);
                        fprintf(stderr, "ocerz: MSGNEEDLE-IOKIT[%d] selector=%u scalars=%u inband=%u needle-at-inband+%#llx\n",
                                (int)getpid(), sel, nsc, nib, (unsigned long long)(request_buf + off - (ib + 4)));
                    }
                }
            }
        }
        if (request_buf != 0 && OCERZ_ENV_ON("OCERZ_MACHMSG"))
            fprintf(stderr, "ocerz: MACHMSG-ENTER[%d] opts=%#llx voucher|id=%#llx bits=%#x rport=%#x lport=%#x id=%u xlated=%d\n",
                    (int)getpid(), (unsigned long long)a[1], (unsigned long long)a[4],
                    (uint32_t)ocerz_ld(request_buf, 4), (uint32_t)ocerz_ld(request_buf + 8, 4),
                    (uint32_t)ocerz_ld(request_buf + 0xc, 4),
                    (uint32_t)ocerz_ld(request_buf + 0x14, 4), nsv47);
        {
            static int iomigq = -1;
            if (iomigq < 0) { const char *e = getenv("OCERZ_IOKITMIG"); iomigq = e ? atoi(e) : 0; }
            uint32_t qid = request_buf ? (uint32_t)ocerz_ld(request_buf + 0x14, 4) : 0;
            if (iomigq >= 2 && qid >= 2800 && qid < 2900) {
                uint32_t qbits = (uint32_t)ocerz_ld(request_buf, 4);
                uint32_t qsize = (uint32_t)ocerz_ld(request_buf + 4, 4);
                uint32_t qdcnt = (qbits & 0x80000000u) ? (uint32_t)ocerz_ld(request_buf + 0x18, 4) : 0;
                fprintf(stderr, "ocerz: IOKITREQ[%d] id=%u dest=%#x bits=%#x size=%#x dcnt=%u opts=%#llx\n",
                        (int)getpid(), qid, (uint32_t)a[3], qbits, qsize, qdcnt, (unsigned long long)a[1]);
                uint64_t qoff = 0x1c;
                for (uint32_t d = 0; d < qdcnt && d < 8; d++) {
                    uint8_t ty = (uint8_t)ocerz_ld(request_buf + qoff + 11, 1);
                    if (ty >= 1 && ty <= 3) {
                        uint64_t ga = ocerz_ld(request_buf + qoff, 8);
                        uint32_t oolsz = (uint32_t)ocerz_ld(request_buf + qoff + 12, 4);
                        int rdb = ga != 0 && ocerz_addr_readable(ga);
                        fprintf(stderr, "ocerz: IOKITREQ[%d]   desc[%u] type=%u ool ga=%#llx sz=%#x g2h=%#llx readable=%d head=%08x\n",
                                (int)getpid(), d, ty, (unsigned long long)ga, oolsz,
                                ga ? (unsigned long long)(uintptr_t)ocerz_g2h(ga) : 0, rdb,
                                rdb ? (uint32_t)ocerz_ld(ga, 4) : 0);
                        qoff += 16;
                    } else if (ty == 0) {
                        fprintf(stderr, "ocerz: IOKITREQ[%d]   desc[%u] port=%#x disp=%u\n",
                                (int)getpid(), d, (uint32_t)ocerz_ld(request_buf + qoff, 4),
                                (uint8_t)ocerz_ld(request_buf + qoff + 10, 1));
                        qoff += 12;
                    } else qoff += 16;
                }
                fprintf(stderr, "ocerz: IOKITREQ[%d]   body:", (int)getpid());
                for (uint64_t o = 0x18; o < 0x98 && o + 4 <= qsize; o += 4)
                    fprintf(stderr, " %08x", (uint32_t)ocerz_ld(request_buf + o, 4));
                fprintf(stderr, "\n");
            }
        }
        if (request_buf != 0 && OCERZ_ENV_ON("OCERZ_VMMAPPROBE") &&
            (uint32_t)ocerz_ld(request_buf + 0x14, 4) == 4811) {
            fprintf(stderr, "ocerz: VMMAPREQ id=4811 dcnt=%u portname=%#x raw18:",
                    (uint32_t)ocerz_ld(request_buf + 0x18, 4),
                    (uint32_t)ocerz_ld(request_buf + 0x1c, 4));
            for (int k = 0x18; k < 0x60; k += 4)
                fprintf(stderr, " %08x",
                        (uint32_t)ocerz_ld(request_buf + (uint64_t)k, 4));
            fprintf(stderr, "\n");
        }

        if (request_buf != 0 && OCERZ_ENV_ON("OCERZ_MSGDUMP")) {
            char asc[321]; int ai = 0;
            for (int k = 0x18; k < 0x158 && ai < 320; k++) {
                uint8_t c = (uint8_t)ocerz_ld(request_buf + (uint64_t)k, 1);
                asc[ai++] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
            }
            asc[ai] = 0;
            uint32_t dmid = (uint32_t)(a[4] >> 32);
            if (strstr(asc, "com.apple") || strstr(asc, "apple.") || strstr(asc, "Server") ||
                strstr(asc, "font") || strstr(asc, "WindowServer") ||
                (dmid >= 10000 && dmid < 10100) || dmid >= 0x40000000u)
                fprintf(stderr, "ocerz: MSGDUMP[%d] id=%u rport=%#x: %s\n", (int)getpid(),
                        (uint32_t)(a[4] >> 32),
                        (uint32_t)ocerz_ld(request_buf + 8, 4), asc);
        }
        cpu->last_rcv_name = (a[1] & 0x2) ? (uint32_t)a[5] : 0;
        {
            static int rlog = -1;
            if (rlog < 0) rlog = (getenv("OCERZ_MACHSLOW") || getenv("OCERZ_PORTDUMP")) ? 1 : 0;
            if (rlog && (a[1] & 0x1) && request_buf) {
                int k = cpu->sendring_n % 8;
                cpu->sendring_id[k] = (uint32_t)(a[4] >> 32);
                cpu->sendring_port[k] = (uint32_t)ocerz_ld(request_buf + 8, 4);
                cpu->sendring_sz[k] = (uint32_t)(a[2] >> 32);
                cpu->sendring_n++;
            }
        }
        cpu->block_since_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        uint64_t r47 = ocerz_host_mach_trap(num, a);
        cpu->block_since_ns = 0;
        if (OCERZ_ENV_ON("OCERZ_MACHMSG")) {
            uint64_t rb = vector_mode && reply_buf ? ocerz_ld(reply_buf + 8, 8) : reply_buf;
            fprintf(stderr, "ocerz: MACHMSG-EXIT[%d] opts=%#llx kr=%#llx sent_id=%u rcv_id=%u rcv_size=%#x\n",
                    (int)getpid(), (unsigned long long)a[1], (unsigned long long)r47, msgh_id,
                    (a[1] & 0x2) && r47 == 0 && rb ? (uint32_t)ocerz_ld(rb + 0x14, 4) : 0,
                    (a[1] & 0x2) && r47 == 0 && rb ? (uint32_t)ocerz_ld(rb + 4, 4) : 0);
        }
        {
            static int msl = -1;
            static _Atomic unsigned long long msn;
            if (msl < 0) msl = getenv("OCERZ_MSGSPIN") ? 1 : 0;
            if (msl && (++msn & 0x3ff) == 0) {
                uint32_t sid = 0, sdst = 0;
                if ((a[1] & 0x1) && request_buf) {
                    sid = (uint32_t)(a[4] >> 32);
                    sdst = (uint32_t)ocerz_ld(request_buf + 8, 4);
                }
                if (!sdst)
                    sdst = (uint32_t)a[3];
                uint32_t rid = 0;
                if ((a[1] & 0x2) && r47 == 0 && reply_buf) {
                    uint64_t rb = vector_mode ? ocerz_ld(reply_buf + 8, 8) : reply_buf;
                    if (rb && ocerz_addr_readable(rb + 0x14))
                        rid = (uint32_t)ocerz_ld(rb + 0x14, 4);
                }
                fprintf(stderr, "ocerz: MSGSPIN[%d] n=%llu cpu#%u opt=%#llx kr=%#llx rcvname=%#llx rcvsz=%#llx timeout=%llu sid=%u sdst=%#x rid=%u",
                        (int)getpid(), (unsigned long long)msn, cpu->cpu_number,
                        (unsigned long long)a[1], (unsigned long long)r47,
                        (unsigned long long)a[5], (unsigned long long)a[6],
                        (unsigned long long)a[7], sid, sdst, rid);
                uint64_t sp = cpu->gpr[OCERZ_RSP], fp = cpu->gpr[5];
                if (sp && ocerz_addr_committed(sp) == 1)
                    fprintf(stderr, " bt=%#llx", (unsigned long long)ocerz_ld(sp, 8));
                for (int fi = 0; fi < 5 && fp && ocerz_addr_committed(fp) == 1 &&
                                 ocerz_addr_committed(fp + 8) == 1; fi++) {
                    fprintf(stderr, ",%#llx", (unsigned long long)ocerz_ld(fp + 8, 8));
                    fp = ocerz_ld(fp, 8);
                }
                fputc('\n', stderr);
            }
        }
        {
            static int wklog = -1;
            if (wklog < 0) wklog = getenv("OCERZ_WAKELOG") ? 1 : 0;
            if (wklog) {
                if ((a[1] & 0x1) && request_buf != 0) {
                    uint32_t ssz = (uint32_t)(a[2] >> 32);
                    uint32_t sid = (uint32_t)(a[4] >> 32);
                    if (ssz <= 0x30 && sid == 0)
                        fprintf(stderr,
                                "ocerz: WAKESEND[%d] cpu#%u dest=%#x sz=%#x -> r=%#llx ic=%#llx\n",
                                (int)getpid(), cpu->cpu_number, (uint32_t)a[3], ssz,
                                (unsigned long long)r47,
                                (unsigned long long)vm->insn_count);
                }
                if ((a[1] & 0x2) && r47 == 0 && reply_buf != 0) {
                    uint64_t rb = reply_buf;
                    if (vector_mode) {
                        rb = ocerz_ld(reply_buf + 8, 8);
                        if (rb == 0) rb = ocerz_ld(reply_buf, 8);
                    }
                    uint32_t rsz = rb ? (uint32_t)ocerz_ld(rb + 4, 4) : 0;
                    uint32_t rid = rb ? (uint32_t)ocerz_ld(rb + 0x14, 4) : 1;
                    if (rsz <= 0x30 && rid == 0)
                        fprintf(stderr,
                                "ocerz: WAKERECV[%d] cpu#%u on=%#x set=%#x sz=%#x ic=%#llx\n",
                                (int)getpid(), cpu->cpu_number,
                                rb ? (uint32_t)ocerz_ld(rb + 0xc, 4) : 0,
                                (uint32_t)(a[5] >> 32), rsz,
                                (unsigned long long)vm->insn_count);
                }
            }
        }
        {
            static int norlk = -1;
            if (norlk < 0) norlk = getenv("OCERZ_NO_RCV_TIMEOUT_KICK") ? 1 : 0;
            {
                static int islog = -1; static int islogn;
                if (islog < 0) islog = getenv("OCERZ_MACHSLOW") ? 1 : 0;
                if (islog && islogn < 12 &&
                    (r47 == 0x10004003ull || r47 == 0x10004005ull)) {
                    islogn++;
                    fprintf(stderr, "ocerz: RCVKICK[%d] cpu#%u rcv=%#llx set=%#llx opts=%#llx lastsends:",
                            (int)getpid(), cpu->cpu_number,
                            (unsigned long long)(uint32_t)a[5],
                            (unsigned long long)(a[5] >> 32),
                            (unsigned long long)a[1]);
                    for (int k = 0; k < 8; k++) {
                        int j = (cpu->sendring_n + k) % 8;
                        if (cpu->sendring_id[j] || cpu->sendring_port[j])
                            fprintf(stderr, " id=%u port=%#x sz=%#x;",
                                    cpu->sendring_id[j], cpu->sendring_port[j], cpu->sendring_sz[j]);
                    }
                    fprintf(stderr, "\n");
                }
            }
        }
        {
            static int klog2 = -1;
            if (klog2 < 0) klog2 = getenv("OCERZ_KICKLOG") ? 1 : 0;
            if (klog2 && (r47 == 0x10004005ull || r47 == 14 || r47 == 0x10004003ull))
                fprintf(stderr, "ocerz: KICKRET[%d] cpu#%u mach47 -> %#llx rip=%#llx\n",
                        (int)getpid(), cpu->cpu_number, (unsigned long long)r47,
                        (unsigned long long)cpu->rip);
        }
        vmmap_pad_restore();
        mach_ret(cpu, r47);
        if (nsv47)
            ocerz_send_restore_descriptors(reply_buf, sv47, nsv47);
        tc_policy_send_done(&tc47, r47);
        if (ioreq_n >= 0x2c && r47 != 0) {
            uint32_t sel, rport;
            memcpy(&sel, ioreq + 0x20, 4);
            memcpy(&rport, ioreq + 8, 4);
            fprintf(stderr, "ocerz: IOKITERR[%d] mach_msg=%#llx selector=%u port=%#x rip=%#llx rsp=%#llx cpu#%u\n",
                    (int)getpid(), (unsigned long long)r47, sel, rport, (unsigned long long)cpu->rip,
                    (unsigned long long)cpu->gpr[OCERZ_RSP], cpu->cpu_number);
        }
        if (ioreq_n >= 0x2c && reply_buf && r47 == 0 && ocerz_addr_readable(reply_buf + 0x23)) {
            uint32_t ret = (uint32_t)ocerz_ld(reply_buf + 0x20, 4);
            uint32_t sel, nsc;
            memcpy(&sel, ioreq + 0x20, 4);
            memcpy(&nsc, ioreq + 0x24, 4);
            if ((iokiterr && (ret == 0xe00002c8u || ret == 0xe00002c2u)) || (iokitsel >= 0 && (sel == (uint32_t)iokitsel || iokitsel == 0x7fffffff))) {
                uint32_t rport;
                memcpy(&rport, ioreq + 8, 4);
                fprintf(stderr, "ocerz: IOKITERR[%d] ret=%#x selector=%u scalars=%u port=%#x req:", (int)getpid(), ret, sel, nsc,
                        rport);
                for (uint32_t k = 0; k < nsc && k < 8 && 0x28 + 8 * k + 8 <= ioreq_n; k++) {
                    uint64_t sv;
                    memcpy(&sv, ioreq + 0x28 + 8 * k, 8);
                    fprintf(stderr, " s%u=%#llx", k, (unsigned long long)sv);
                }
                uint32_t o = 0x28 + 8 * nsc, nib = 0;
                if (o + 4 <= ioreq_n)
                    memcpy(&nib, ioreq + o, 4);
                uint32_t q = o + 4 + ((nib + 3) & ~3u);
                uint64_t ool_in = 0, ool_in_sz = 0, ool_out = 0, ool_out_sz = 0;
                uint32_t ib_out = 0, sc_out = 0;
                if (q + 0x28 <= ioreq_n) {
                    memcpy(&ool_in, ioreq + q, 8);
                    memcpy(&ool_in_sz, ioreq + q + 8, 8);
                    memcpy(&ib_out, ioreq + q + 16, 4);
                    memcpy(&sc_out, ioreq + q + 20, 4);
                    memcpy(&ool_out, ioreq + q + 24, 8);
                    memcpy(&ool_out_sz, ioreq + q + 32, 8);
                }
                fprintf(stderr, " size=%#x inband_in=%u:", ioreq_n, nib);
                for (uint32_t k = 0; k < nib && k < 64 && o + 4 + k < ioreq_n; k++)
                    fprintf(stderr, "%02x", ioreq[o + 4 + k]);
                fprintf(stderr, " ool_in=%#llx+%#llx inband_out=%u scalar_out=%u ool_out=%#llx+%#llx reply:",
                        (unsigned long long)ool_in, (unsigned long long)ool_in_sz, ib_out, sc_out,
                        (unsigned long long)ool_out, (unsigned long long)ool_out_sz);
                uint32_t rn = (uint32_t)ocerz_ld(reply_buf + 4, 4);
                for (uint32_t k = 0x20; k + 4 <= rn && k < 0x180 && ocerz_addr_readable(reply_buf + k + 3); k += 4)
                    fprintf(stderr, " %08x", (uint32_t)ocerz_ld(reply_buf + k, 4));
                fprintf(stderr, " rip=%#llx rsp=%#llx cpu#%u\n", (unsigned long long)cpu->rip,
                        (unsigned long long)cpu->gpr[OCERZ_RSP], cpu->cpu_number);
            }
        }

        if (request_buf != 0 && ocerz_mach_err_interesting(r47))
            ocerz_log_mach_send_err(47, r47, a, request_buf, cpu);
        uint64_t mach_reply_buf = reply_buf;
        uint32_t mach_reply_size = (uint32_t)a[6];
        if (reply_buf != 0 && vector_mode) {
            mach_reply_buf = ocerz_ld(reply_buf + 8, 8);
            if (mach_reply_buf == 0)
                mach_reply_buf = ocerz_ld(reply_buf, 8);
            mach_reply_size = (uint32_t)ocerz_ld(reply_buf + 0x14, 4);
        }
        if (mach_reply_buf != 0 && (a[1] & 0x2) && r47 == 0)
            ocerz_vmmsg_trace("REPLY", mach_reply_buf, mach_reply_size);
        if (mach_reply_buf != 0 && (a[1] & 0x2) && r47 == 0)
            ocerz_reply_xlate_vm_region(mach_reply_buf, mach_reply_size,
                                        vm_region_req);
        static int machleak = -1;
        if (machleak < 0) machleak = getenv("OCERZ_MACHLEAK") != NULL ? 1 : 0;
        if (mach_reply_buf != 0 && machleak) {
            uint64_t msg_size = ocerz_ld(mach_reply_buf + 4, 4);
            if (mach_reply_size && msg_size > mach_reply_size)
                msg_size = mach_reply_size;
            if (msg_size > 0x160)
                msg_size = 0x160;
            for (uint64_t off = 0x20; off + 8 <= msg_size; off += 4) {
                uint64_t v = ocerz_ld(mach_reply_buf + off, 8);
                if (v >= 0x100001000ull && v < OCERZ_LOW_LIMIT &&
                    (v & 0xfffull) == 0 &&
                    !ocerz_addr_readable(v))
                    fprintf(stderr,
                            "ocerz: MACHLEAK reply_id=%u off=%#llx host_val=%#llx icount=%#llx\n",
                            (uint32_t)ocerz_ld(mach_reply_buf + 0x14, 4),
                            (unsigned long long)off, (unsigned long long)v,
                            (unsigned long long)vm->insn_count);
            }
        }

        if (mach_reply_buf != 0 && (a[1] & 0x2) && r47 == 0)
            ocerz_reply_relocate_ool(mach_reply_buf, mach_reply_size, 47);
        if (tcget47 && mach_reply_buf != 0 && (a[1] & 0x2) && r47 == 0)
            tc_policy_get_reply(mach_reply_buf, mach_reply_size);
        if (mach_reply_buf != 0 && (a[1] & 0x2) && r47 == 0)
            ocerz_reply_alias_iokit(vm, mach_reply_buf, mach_reply_size);
        {
            static int msghex = -2;
            if (msghex == -2) { const char *e = getenv("OCERZ_MSGHEX"); msghex = e ? (!strcmp(e, "all") ? -1 : atoi(e)) : 0; }
            if (msghex && request_buf != 0) {
                uint32_t rid = (uint32_t)ocerz_ld(request_buf + 0x14, 4);
                if (msghex == -1 || msghex == (int)rid) {
                    uint32_t qsize = (uint32_t)ocerz_ld(request_buf + 4, 4);
                    fprintf(stderr, "ocerz: MSGHEX[%d] req id=%u bits=%#x size=%#x dst=%#x opts=%#llx kr=%#llx:",
                            (int)getpid(), rid, (uint32_t)ocerz_ld(request_buf, 4), qsize,
                            (uint32_t)a[3], (unsigned long long)a[1], (unsigned long long)r47);
                    for (uint64_t o = 0x18; o < 0x78 && o + 4 <= qsize; o += 4)
                        fprintf(stderr, " %08x", (uint32_t)ocerz_ld(request_buf + o, 4));
                    fprintf(stderr, "\n");
                    if (mach_reply_buf) {
                        uint32_t rsize = (uint32_t)ocerz_ld(mach_reply_buf + 4, 4);
                        fprintf(stderr, "ocerz: MSGHEX[%d]   reply@%#llx id=%u bits=%#x size=%#x (rcvsz=%#llx):",
                                (int)getpid(), (unsigned long long)mach_reply_buf,
                                (uint32_t)ocerz_ld(mach_reply_buf + 0x14, 4), (uint32_t)ocerz_ld(mach_reply_buf, 4),
                                rsize, (unsigned long long)mach_reply_size);
                        for (uint64_t o = 0x18; o < 0x98 && o + 4 <= rsize; o += 4)
                            fprintf(stderr, " %08x", (uint32_t)ocerz_ld(mach_reply_buf + o, 4));
                        fprintf(stderr, "\n");
                    }
                }
            }
        }
        {
            static int iomig = -1;
            if (iomig < 0) { const char *e = getenv("OCERZ_IOKITMIG"); iomig = e ? atoi(e) : 0; if (e && !iomig) iomig = 1; }
            if (iomig && request_buf != 0) {
                uint32_t rid = (uint32_t)ocerz_ld(request_buf + 0x14, 4);
                if (rid >= 2800 && rid < 3000) {
                    uint32_t dport = (uint32_t)a[3];
                    if (!dport) dport = (uint32_t)ocerz_ld(request_buf + 8, 4);
                    uint32_t repid = mach_reply_buf ? (uint32_t)ocerz_ld(mach_reply_buf + 0x14, 4) : 0;
                    uint32_t w0 = mach_reply_buf ? (uint32_t)ocerz_ld(mach_reply_buf + 0x20, 4) : 0;
                    uint32_t w1 = mach_reply_buf ? (uint32_t)ocerz_ld(mach_reply_buf + 0x24, 4) : 0;
                    uint32_t rbits = mach_reply_buf ? (uint32_t)ocerz_ld(mach_reply_buf, 4) : 0;
                    fprintf(stderr, "ocerz: IOKITMIG[%d] req=%u rport=%#x -> kr=%#llx reply_id=%u bits=%#x w0=%#x w1=%#x\n",
                            (int)getpid(), rid, dport, (unsigned long long)r47, repid, rbits, w0, w1);
                    if (r47 == 0x10000003ull) {
                        mach_port_type_t pt = 0;
                        kern_return_t tkr = mach_port_type(mach_task_self(), dport, &pt);
                        fprintf(stderr, "ocerz: IOKITMIG[%d]   dest %#x host mach_port_type kr=%d type=%#x\n",
                                (int)getpid(), dport, tkr, pt);
                    }
                    if (iomig >= 2 && (rid == 2989 || rid == 2984 || rid == 2988 || r47 != 0)) {
                        uint32_t qbits = (uint32_t)ocerz_ld(request_buf, 4);
                        uint32_t qsize = (uint32_t)ocerz_ld(request_buf + 4, 4);
                        uint32_t qdcnt = (qbits & 0x80000000u) ? (uint32_t)ocerz_ld(request_buf + 0x18, 4) : 0;
                        fprintf(stderr, "ocerz: IOKITMIG[%d]   req=%u qbits=%#x qsize=%#x dcnt=%u opts=%#llx\n",
                                (int)getpid(), rid, qbits, qsize, qdcnt, (unsigned long long)a[1]);
                        uint64_t qoff = 0x1c;
                        for (uint32_t d = 0; d < qdcnt && d < 8; d++) {
                            uint8_t ty = (uint8_t)ocerz_ld(request_buf + qoff + 11, 1);
                            if (ty >= 1 && ty <= 3) {
                                uint64_t ga = ocerz_ld(request_buf + qoff, 8);
                                uint32_t oolsz = (uint32_t)ocerz_ld(request_buf + qoff + 12, 4);
                                uint64_t ha = ga ? (uint64_t)(uintptr_t)ocerz_g2h(ga) : 0;
                                int rdb = ga != 0 && ocerz_addr_readable(ga);
                                uint32_t b0 = rdb ? (uint32_t)ocerz_ld(ga, 4) : 0;
                                fprintf(stderr, "ocerz: IOKITMIG[%d]     desc[%u] type=%u ool ga=%#llx sz=%#x g2h=%#llx readable=%d bytes0=%08x\n",
                                        (int)getpid(), d, ty, (unsigned long long)ga, oolsz,
                                        (unsigned long long)ha, rdb, b0);
                                qoff += 16;
                            } else if (ty == 0) {
                                fprintf(stderr, "ocerz: IOKITMIG[%d]     desc[%u] port=%#x disp=%u\n",
                                        (int)getpid(), d, (uint32_t)ocerz_ld(request_buf + qoff, 4),
                                        (uint8_t)ocerz_ld(request_buf + qoff + 10, 1));
                                qoff += 12;
                            } else { qoff += 16; }
                        }
                        fprintf(stderr, "ocerz: IOKITMIG[%d]     body:", (int)getpid());
                        for (uint64_t o = 0x18; o < 0x58 && o + 4 <= qsize; o += 4)
                            fprintf(stderr, " %08x", (uint32_t)ocerz_ld(request_buf + o, 4));
                        fprintf(stderr, "\n");
                    }
                    if (iomig >= 2 && mach_reply_buf && (rbits & 0x80000000u)) {
                        uint32_t dcnt = (uint32_t)ocerz_ld(mach_reply_buf + 0x18, 4);
                        uint64_t doff = 0x1c;
                        for (uint32_t d = 0; d < dcnt && d < 16; d++) {
                            uint8_t ty = (uint8_t)ocerz_ld(mach_reply_buf + doff + 11, 1);
                            if (ty == 0) {
                                fprintf(stderr, "ocerz: IOKITMIG[%d]   reply_id=%u port-desc[%u]=%#x disp=%u\n",
                                        (int)getpid(), repid, d,
                                        (uint32_t)ocerz_ld(mach_reply_buf + doff, 4),
                                        (uint8_t)ocerz_ld(mach_reply_buf + doff + 10, 1));
                                doff += 12;
                            } else if (ty >= 1 && ty <= 3) doff += 16;
                            else if (ty == 4) doff += 16;
                            else break;
                        }
                    }
                }
            }
        }
        if (mach_reply_buf != 0 && (a[1] & 0x2) && r47 == 0 &&
            OCERZ_ENV_ON("OCERZ_PORTRECV")) {
            uint32_t rb = (uint32_t)ocerz_ld(mach_reply_buf, 4);
            uint32_t rs = (uint32_t)ocerz_ld(mach_reply_buf + 4, 4);
            if (mach_reply_size && rs > mach_reply_size)
                rs = mach_reply_size;
            fprintf(stderr,
                    "ocerz: PORTRECV[%d] id=%u size=%u bits=%#x remote=%#x local=%#x",
                    (int)getpid(), (uint32_t)ocerz_ld(mach_reply_buf + 0x14, 4),
                    rs, rb, (uint32_t)ocerz_ld(mach_reply_buf + 8, 4),
                    (uint32_t)ocerz_ld(mach_reply_buf + 0xc, 4));
            if (rb & 0x80000000u) {
                uint32_t dc = (uint32_t)ocerz_ld(mach_reply_buf + 0x18, 4);
                uint64_t off = 0x1c;
                for (uint32_t d = 0; d < dc && d < 8 && off + 12 <= rs; d++) {
                    uint8_t ty = (uint8_t)ocerz_ld(mach_reply_buf + off + 11, 1);
                    if (ty == 0) {
                        fprintf(stderr, " port[%u]{name=%#x disp=%u}", d,
                                (uint32_t)ocerz_ld(mach_reply_buf + off, 4),
                                (uint8_t)ocerz_ld(mach_reply_buf + off + 10, 1));
                        off += 12;
                    } else if (ty == 1 || ty == 2 || ty == 3) {
                        fprintf(stderr, " ool[%u]{addr=%#llx sz=%u ty=%u}", d,
                                (unsigned long long)ocerz_ld(mach_reply_buf + off, 8),
                                (uint32_t)ocerz_ld(mach_reply_buf + off + 12, 4),
                                ty);
                        off += 16;
                    } else if (ty == 4) {
                        fprintf(stderr, " gport[%u]{name=%#x}", d,
                                (uint32_t)ocerz_ld(mach_reply_buf + off + 12, 4));
                        off += 16;
                    } else {
                        fprintf(stderr, " ?ty=%u", ty);
                        break;
                    }
                }
            }
            fprintf(stderr, "\n");
        }
        if (mach_reply_buf != 0) {
            uint32_t rid = (uint32_t)ocerz_ld(mach_reply_buf + 0x14, 4);
            if (rid == 4911 && vm_fixed_keep &&
                (uint32_t)ocerz_ld(mach_reply_buf + 0x20, 4) == OCERZ_MACH_KERN_SUCCESS)
                mig_vm_refuse_taken(mach_reply_buf, vm_result_size);
            if ((rid == 4900 || rid == 4911 || rid == 4913) &&
                (uint32_t)ocerz_ld(mach_reply_buf + 0x20, 4) == OCERZ_MACH_KERN_SUCCESS)
                mig_vm_reply_relocate(vm, mach_reply_buf, 0,
                                      vm_result_size, vm_result_alignment);

            uint32_t rsize = (uint32_t)ocerz_ld(mach_reply_buf + 4, 4);
            uint32_t rbits = (uint32_t)ocerz_ld(mach_reply_buf, 4);
            if (rid == 10154 && msgh_id == 10054 &&
                !(rbits & 0x80000000u) && rsize >= 0x30 &&
                (uint32_t)ocerz_ld(mach_reply_buf + 0x20, 4) ==
                    OCERZ_MACH_KERN_SUCCESS) {
                uint64_t universe = ocerz_ld(mach_reply_buf + 0x24, 8);
                if (universe &&
                    ocerz_alias_raw_contiguous(vm, universe) == 0) {
                    uint64_t table = ocerz_ld(universe, 8);
                    uint64_t entries = ocerz_ld(universe + 0x18, 8);
                    if (ocerz_alias_raw_region(vm, table) == 0 &&
                        (!entries ||
                         ocerz_alias_raw_region(vm, entries) == 0))
                        ocerz_sc_remember_universe(sc_uid, universe);
                }
            } else if (rid == 10152 && sc_map_request &&
                       !(rbits & 0x80000000u) && rsize >= 0x28 &&
                       (uint32_t)ocerz_ld(mach_reply_buf + 0x20, 4) ==
                           OCERZ_MACH_KERN_SUCCESS &&
                       (uint8_t)ocerz_ld(mach_reply_buf + 0x24, 1) != 0) {
                uint64_t universe = ocerz_sc_find_universe(sc_uid);
                if (universe) {
                    uint64_t table = ocerz_ld(universe, 8);
                    uint32_t type = (sc_segment >> 29) & 3;
                    uint32_t slot = (sc_segment >> 23) & 0x3f;
                    uint64_t slot_ptr =
                        table + (uint64_t)type * 0x200 + (uint64_t)slot * 8;
                    if (ocerz_addr_committed(slot_ptr) == 1 ||
                        (uint64_t)(uintptr_t)ocerz_g2h(slot_ptr) == slot_ptr) {
                        uint64_t segment = ocerz_ld(slot_ptr, 8);
                        ocerz_alias_raw_region(vm, segment);
                    }
                }
            }

            if (rid == 3712 && msgh_id == 3612 &&
                thread_info_flavor == THREAD_IDENTIFIER_INFO &&
                (a[1] & 0x2) && r47 == 0 && rsize >= 0x40 &&
                (uint32_t)ocerz_ld(mach_reply_buf + 0x20, 4) ==
                    OCERZ_MACH_KERN_SUCCESS &&
                (uint32_t)ocerz_ld(mach_reply_buf + 0x24, 4) >= 6) {
                uint64_t h = ocerz_ld(mach_reply_buf + 0x30, 8);
                uint64_t g = ocerz_vm_guest_tsd_for_host(h);
                if (!g && h >= 0x140000000ull && h < OCERZ_LOW_LIMIT)
                    g = cpu->gs_base;
                if (g) {
                    uint64_t qa = ocerz_ld(mach_reply_buf + 0x38, 8);
                    ocerz_st(mach_reply_buf + 0x30, 8, g);
                    ocerz_st(mach_reply_buf + 0x38, 8, g + (qa - h));
                    if (getenv("OCERZ_SIGTRACE"))
                        fprintf(stderr,
                                "ocerz: K1 thread_info handle %#llx -> gs_base %#llx (comm=%d)\n",
                                (unsigned long long)h, (unsigned long long)g,
                                ocerz_addr_committed(g));
                }
            }
        }
        if (mach_reply_buf != 0 && (a[1] & 0x2) && r47 == 0) {
            uint64_t ssz47 = (uint32_t)ocerz_ld(mach_reply_buf + 4, 4);
            if (mach_reply_size && ssz47 > mach_reply_size)
                ssz47 = mach_reply_size;
            ocerz_shadow_scan("msg2",
                              (uint32_t)ocerz_ld(mach_reply_buf + 0x14, 4),
                              mach_reply_buf, ssz47);
        }
        if (msgh_id == 8000 && mach_reply_buf != 0 &&
            (a[1] & 0x2) && r47 == 0 &&
            (uint32_t)ocerz_ld(mach_reply_buf + 4, 4) == 0x24 &&
            (uint32_t)ocerz_ld(mach_reply_buf + 0x20, 4) ==
                OCERZ_MACH_KERN_NOT_SUPPORTED)
            ocerz_st(mach_reply_buf + 0x20, 4,
                     OCERZ_MACH_KERN_SUCCESS);
        break;
    }
    case 76: {
        if (a[2] != 0)
            a[2] = (uint64_t)(uintptr_t)ocerz_g2h(a[2]);
        mach_ret(cpu, ocerz_host_mach_trap(num, a));
        break;
    }
    case 77: {
        a[6] = ocerz_ld(cpu->gpr[OCERZ_RSP] + 8, 8);
        if (a[6] != 0)
            a[6] = (uint64_t)(uintptr_t)ocerz_g2h(a[6]);
        mach_ret(cpu, ocerz_host_mach_trap(num, a));
        break;
    }
    case 89: {

        if (a[0] != 0) {
            ocerz_st(a[0] + 0, 4, 1);
            ocerz_st(a[0] + 4, 4, 1);
        }
        mach_ret(cpu, 0);
        break;
    }
    case 90:
    case 91:
    case 92:
    case 93:
    case 95: {

        uint64_t d0 = a[0], d1 = a[1], d2 = a[2], d3 = a[3];
        if (num == 90)
            a[0] = ocerz_guest_ns_to_host_ticks(a[0]);
        else if (num == 93)
            a[1] = ocerz_guest_ns_to_host_ticks(a[1]);
        else if (num == 95) {
            a[2] = ocerz_guest_ns_to_host_ticks(a[2]);
            a[3] = ocerz_guest_ns_to_host_ticks(a[3]);
        }
        (void)d0; (void)d1; (void)d2; (void)d3;
        mach_ret(cpu, ocerz_host_mach_trap(num, a));
        break;
    }
    case 94: {
        if (a[1] != 0)
            a[1] = (uint64_t)(uintptr_t)ocerz_g2h(a[1]);
        mach_ret(cpu, ocerz_host_mach_trap(num, a));
        break;
    }
    case 41:
    case 42: {
        if (a[2] != 0)
            a[2] = (uint64_t)(uintptr_t)ocerz_g2h(a[2]);
        mach_ret(cpu, ocerz_host_mach_trap(num, a));
        break;
    }
    case 100: {
        a[6] = ocerz_ld(cpu->gpr[OCERZ_RSP] + 8, 8);
        a[7] = ocerz_ld(cpu->gpr[OCERZ_RSP] + 16, 8);
        uint64_t iokr = ocerz_host_mach_trap(num, a);
        static int iokitlog = -1;
        if (iokitlog < 0) iokitlog = getenv("OCERZ_IOKITLOG") ? 1 : 0;
        if (iokitlog)
            fprintf(stderr, "ocerz: IOKIT-TRAP conn=%#llx index=%llu a=%#llx,%#llx,%#llx,%#llx,%#llx,%#llx -> ret=%#llx\n",
                    (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2],
                    (unsigned long long)a[3], (unsigned long long)a[4], (unsigned long long)a[5],
                    (unsigned long long)a[6], (unsigned long long)a[7], (unsigned long long)iokr);
        mach_ret(cpu, iokr);
        break;
    }
    case 13: {
        if (a[0] != 0)
            a[0] = (uint64_t)(uintptr_t)ocerz_g2h(a[0]);
        if (a[1] != 0)
            a[1] = (uint64_t)(uintptr_t)ocerz_g2h(a[1]);
        mach_ret(cpu, ocerz_host_mach_trap(num, a));
        break;
    }
    case 62: {
        if (a[4] != 0)
            a[4] = (uint64_t)(uintptr_t)ocerz_g2h(a[4]);
        cpu->block_nokick = 1;
        cpu->block_since_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        uint64_t rs = ocerz_host_mach_trap(num, a);
        cpu->block_since_ns = 0;
        cpu->block_nokick = 0;
        mach_ret(cpu, rs);
        break;
    }
    case 72: {
        if (a[2] != 0)
            a[2] = (uint64_t)(uintptr_t)ocerz_g2h(a[2]);
        if (a[3] != 0)
            a[3] = (uint64_t)(uintptr_t)ocerz_g2h(a[3]);
        mach_ret(cpu, ocerz_host_mach_trap(num, a));
        break;
    }
    case 96: {
        if (a[2] != 0)
            a[2] = (uint64_t)(uintptr_t)ocerz_g2h(a[2]);
        mach_ret(cpu, ocerz_host_mach_trap(num, a));
        break;
    }
    default: {
        const char *nm = mach_trap_name(num);
        if (getenv("OCERZ_STRICT_SYSCALL")) {
            OCERZ_FATAL("unknown Mach trap: class=1 num=%d name=%s rip=%#llx rdi=%#llx rsi=%#llx rdx=%#llx r10=%#llx ret=%#llx\n", num, nm ? nm : "?",
                        (unsigned long long)cpu->rip, (unsigned long long)a[0], (unsigned long long)a[1],
                        (unsigned long long)a[2], (unsigned long long)a[3],
                        (unsigned long long)ocerz_ld(cpu->gpr[OCERZ_RSP], 8));
            return OCERZ_STEP_FATAL;
        }
        static uint8_t probed[256];
        if (num >= 0 && num < 256 && !probed[num]) {
            probed[num] = 1;
            fprintf(stderr, "ocerz: unimplemented Mach trap num=%d name=%s -> KERN_INVALID_ARGUMENT rip=%#llx\n",
                    num, nm ? nm : "?", (unsigned long long)cpu->rip);
        }
        mach_ret(cpu, OCERZ_MACH_KERN_INVALID_ARGUMENT);
        break;
    }
    }

    if (vm->strace) {
        const char *nm = mach_trap_name(num);
        fprintf(stderr, "ocerz: mach_trap %s(num=%d) = %#llx\n",
                nm ? nm : "?", num, (unsigned long long)cpu->gpr[OCERZ_RAX]);
    }
    return OCERZ_STEP_OK;
}

#define OCERZ_LDT_MAX 8192
struct ocerz_ldt_entry {
    uint64_t base;
    uint32_t limit;
    uint8_t  access;
    uint8_t  big;
    uint8_t  is_long;
    uint8_t  gran;
    uint8_t  present;
};
static struct ocerz_ldt_entry g_ldt[OCERZ_LDT_MAX];
static uint64_t ocerz_ldt_pack(const struct ocerz_ldt_entry *e);
static int g_ldt_next = 1;
static pthread_mutex_t g_ldt_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_ldt_installed;

uint64_t ocerz_ldt_base(uint32_t sel)
{
    uint32_t idx = sel >> 3;
    if (!(sel & 4) || idx >= OCERZ_LDT_MAX)
        return 0;
    return g_ldt[idx].present ? g_ldt[idx].base : 0;
}

int ocerz_ldt_is_big(uint32_t sel)
{
    uint32_t idx = sel >> 3;
    if (!(sel & 4) || idx >= OCERZ_LDT_MAX)
        return 0;
    return g_ldt[idx].present && g_ldt[idx].big;
}

int ocerz_ldt_installed(void)
{
    return g_ldt_installed;
}

int ocerz_ldt_is_long(uint32_t sel)
{
    uint32_t idx = sel >> 3;
    if (!(sel & 4) || idx >= OCERZ_LDT_MAX)
        return 0;
    return g_ldt[idx].present && g_ldt[idx].is_long;
}

void ocerz_ldt_install(uint32_t sel, uint64_t base, uint32_t limit,
                       uint8_t access, int big, int is_long, int gran)
{
    uint32_t idx = sel >> 3;
    if (!(sel & 4) || idx >= OCERZ_LDT_MAX)
        return;
    pthread_mutex_lock(&g_ldt_lock);
    g_ldt[idx].base = base;
    g_ldt[idx].limit = limit;
    g_ldt[idx].access = access;
    g_ldt[idx].big = (uint8_t)(big ? 1 : 0);
    g_ldt[idx].is_long = (uint8_t)(is_long ? 1 : 0);
    g_ldt[idx].gran = (uint8_t)(gran ? 1 : 0);
    g_ldt[idx].present = (uint8_t)((access >> 7) & 1);
    if ((int)idx + 1 > g_ldt_next)
        g_ldt_next = (int)idx + 1;
    if (g_ldt[idx].present)
        g_ldt_installed = 1;
    if (ocerz_engine_ldt)
        ocerz_engine_ldt(idx, ocerz_ldt_pack(&g_ldt[idx]));
    pthread_mutex_unlock(&g_ldt_lock);
}

static void ocerz_ldt_unpack(uint64_t d, struct ocerz_ldt_entry *e)
{
    e->limit   = (uint32_t)((d & 0xffffu) | (((d >> 48) & 0xfu) << 16));
    e->base    = (uint64_t)(((d >> 16) & 0xffffffu) | (((d >> 56) & 0xffu) << 24));
    e->access  = (uint8_t)((d >> 40) & 0xff);
    e->is_long = (uint8_t)((d >> 53) & 1);
    e->big     = (uint8_t)((d >> 54) & 1);
    e->gran    = (uint8_t)((d >> 55) & 1);
    e->present = (uint8_t)((e->access >> 7) & 1);

}

static uint64_t ocerz_ldt_pack(const struct ocerz_ldt_entry *e)
{
    uint64_t lim = e->limit, base = e->base;
    return (lim & 0xffffu)
         | ((base & 0xffffffu) << 16)
         | ((uint64_t)e->access << 40)
         | (((lim >> 16) & 0xfu) << 48)
         | ((uint64_t)(e->is_long & 1) << 53)
         | ((uint64_t)(e->big & 1) << 54)
         | ((uint64_t)(e->gran & 1) << 55)
         | (((base >> 24) & 0xffu) << 56);
}

/* i386_set_ldt (machdep 5) and i386_get_ldt (6) on the one table: the index
   set answers, or a negated errno; get answers how many entries the table
   holds, up to the last one set, as Rosetta does (one entry set at index 16
   makes it answer 17), and copies only those.  Cache mode reaches them as
   machdep calls, native mode as libSystem's exports of the same names. */
long ocerz_ldt_call(int num, int32_t start, uint64_t descs, int32_t count)
{
    if (count < 0 || count > OCERZ_LDT_MAX || descs == 0)
        return -EINVAL;
    pthread_mutex_lock(&g_ldt_lock);
    if (num == 5) {
        int idx;
        if (start < 0) {
            if (g_ldt_next + (int)count > OCERZ_LDT_MAX) {
                pthread_mutex_unlock(&g_ldt_lock);
                return -ENOMEM;
            }
            idx = g_ldt_next;
            g_ldt_next += (int)count;
        } else {
            idx = (int)start;
            if (idx < 0 || idx + (int)count > OCERZ_LDT_MAX) {
                pthread_mutex_unlock(&g_ldt_lock);
                return -EINVAL;
            }
            if (idx + (int)count > g_ldt_next)
                g_ldt_next = idx + (int)count;
        }
        for (int i = 0; i < count; i++) {
            ocerz_ldt_unpack(ocerz_ld(descs + (uint64_t)i * 8, 8), &g_ldt[idx + i]);
            if (g_ldt[idx + i].present)
                g_ldt_installed = 1;
            if (ocerz_engine_ldt)
                ocerz_engine_ldt((uint32_t)(idx + i), ocerz_ldt_pack(&g_ldt[idx + i]));
        }
        pthread_mutex_unlock(&g_ldt_lock);
        if (getenv("OCERZ_LDTLOG"))
            fprintf(stderr, "ocerz: LDT set idx=%d count=%lld base=%#llx big=%d access=%#x\n",
                    idx, (long long)count, (unsigned long long)g_ldt[idx].base,
                    g_ldt[idx].big, g_ldt[idx].access);
        return idx;
    }

    int idx = (int)start;
    if (idx < 0 || idx + (int)count > OCERZ_LDT_MAX) {
        pthread_mutex_unlock(&g_ldt_lock);
        return -EINVAL;
    }
    int used = g_ldt_next;
    for (int i = 0; i < count && idx + i < used; i++)
        ocerz_st(descs + (uint64_t)i * 8, 8, ocerz_ldt_pack(&g_ldt[idx + i]));
    pthread_mutex_unlock(&g_ldt_lock);
    return used;
}

static int dispatch_machdep_ldt(OcerzCPU *cpu, int num)
{
    long r = ocerz_ldt_call(num, (int32_t)cpu->gpr[OCERZ_RDI], cpu->gpr[OCERZ_RSI],
                            (int32_t)cpu->gpr[OCERZ_RDX]);
    if (r < 0)
        machdep_err(cpu, (uint64_t)-r);
    else
        machdep_ret(cpu, (uint64_t)(uint32_t)r);
    return OCERZ_STEP_OK;
}

static int dispatch_machdep(OcerzVM *vm, OcerzCPU *cpu, int num)
{
    if (num == 5 || num == 6)
        return dispatch_machdep_ldt(cpu, num);
    if (num == 3) {
        uint64_t newgs = cpu->gpr[OCERZ_RDI];
        {
            static int gl = -1;
            if (gl < 0) gl = getenv("OCERZ_GSSETLOG") ? 1 : 0;
            if (gl) {
                static uint64_t seen[64];
                static int nseen;
                uint64_t key = newgs & ~0xfffull;
                int found = 0;
                for (int i = 0; i < nseen; i++)
                    if (seen[i] == key) { found = 1; break; }
                if (!found && nseen < 64) {
                    seen[nseen++] = key;
                    fprintf(stderr, "ocerz: GSSET[%d] cpu#%u newgs=%#llx oldgs=%#llx rip=%#llx\n",
                            (int)getpid(), cpu->cpu_number, (unsigned long long)newgs,
                            (unsigned long long)cpu->gs_base, (unsigned long long)cpu->rip);
                }
            }
        }

        if (newgs < 0x100000 && cpu->gs_base >= 0x100000) {
            if (getenv("OCERZ_GSTRACE"))
                fprintf(stderr, "ocerz: GS machdep KEEP gs=%#llx (rejected junk %#llx) rip=%#llx\n",
                        (unsigned long long)cpu->gs_base, (unsigned long long)newgs,
                        (unsigned long long)cpu->rip);
            machdep_ret(cpu, cpu->gs_base);
            return OCERZ_STEP_OK;
        }
        if (ocerz_gs_is_teb_band(newgs) && !ocerz_gs_is_teb_band(cpu->gs_base))
            cpu->unix_gs_base = cpu->gs_base;
        cpu->gs_base = newgs;
        if (ocerz_gs_is_teb_band(newgs))
            cpu->wine_teb_base = newgs;
        machdep_ret(cpu, cpu->gs_base);
        if (ENV_SET("OCERZ_GSTRACE"))
            fprintf(stderr, "ocerz: GS machdep[%d] cpu#%u gs=%#llx teb=%#llx rip=%#llx icount=%#llx%s\n",
                    (int)getpid(), cpu->cpu_number,
                    (unsigned long long)cpu->gs_base,
                    (unsigned long long)cpu->wine_teb_base, (unsigned long long)cpu->rip,
                    (unsigned long long)vm->insn_count,
                    cpu->gs_base < 0x100000 ? "  <<< SMALL/INVALID" : "");
        if (ENV_SET("OCERZ_GSTRACE") && cpu->gs_base < 0x100000) {
            uint64_t r14 = cpu->gpr[OCERZ_R14];
            uint64_t td = ocerz_ld(r14, 8);
            fprintf(stderr, "ocerz:   GSBAD caller-ret=%#llx rdi=%#llx r14=%#llx rsp=%#llx [r14]=td=%#llx td_commit=%d [td+0x320]=%#llx [td-0]=%#llx [td+8]=%#llx\n",
                    (unsigned long long)ocerz_ld(cpu->gpr[OCERZ_RSP], 8),
                    (unsigned long long)cpu->gpr[OCERZ_RDI], (unsigned long long)r14,
                    (unsigned long long)cpu->gpr[OCERZ_RSP], (unsigned long long)td,
                    ocerz_addr_committed(td),
                    (unsigned long long)(td ? ocerz_ld(td + 0x320, 8) : 0),
                    (unsigned long long)(td ? ocerz_ld(td, 8) : 0),
                    (unsigned long long)(td ? ocerz_ld(td + 8, 8) : 0));
        }
        if (vm->strace || ENV_SET("OCERZ_SIGTRACE"))
            fprintf(stderr,
                    "ocerz: machdep set_cthread_self gs=%#llx comm(gs)=%d comm(gs-8)=%d icount=%#llx\n",
                    (unsigned long long)cpu->gs_base,
                    ocerz_addr_committed(cpu->gs_base),
                    ocerz_addr_committed(cpu->gs_base - 8),
                    (unsigned long long)vm->insn_count);
        return OCERZ_STEP_OK;
    }
    OCERZ_FATAL("unknown machine-dependent syscall: class=3 num=%d\n", num);
    return OCERZ_STEP_FATAL;
}

static void pe_scan_print(OcerzCPU *cpu, const char *tag, const char *detail)
{
    uint64_t teb = cpu->gs_base && ocerz_addr_readable(cpu->gs_base + 0x30) ? ocerz_ld(cpu->gs_base + 0x30, 8) : 0;
    uint64_t frame = teb && ocerz_addr_readable(teb + 0x378) ? ocerz_ld(teb + 0x378, 8) : 0;
    uint64_t ursp = frame && ocerz_addr_readable(frame + 0x88) ? ocerz_ld(frame + 0x88, 8) : 0;
    uint64_t wtid = teb && ocerz_addr_readable(teb + 0x48) ? ocerz_ld(teb + 0x48, 8) : 0;
    fprintf(stderr, "ocerz: %s[%d] tid=%04llx%s pe-rsp=%#llx scan:", tag, (int)getpid(), (unsigned long long)wtid, detail, (unsigned long long)ursp);
    int printed = 0;
    for (uint64_t o = 0; ursp && o < 0x4000 && printed < 48; o += 8) {
        if (!ocerz_addr_readable(ursp + o)) break;
        uint64_t v = ocerz_ld(ursp + o, 8);
        int codey = (v >= 0x6fff00000000ull && v < 0x7ffc00000000ull) || (v >= 0x100000000ull && v < 0x200000000ull);
        if (codey) { fprintf(stderr, " +%llx:%#llx", (unsigned long long)o, (unsigned long long)v); printed++; }
    }
    fprintf(stderr, "\n");
}

static void writetrap_check(OcerzCPU *cpu, int num)
{
    static const char *trap = (const char *)-1;
    if (trap == (const char *)-1) trap = getenv("OCERZ_WRITETRAP");
    if (!trap && !ENV_SET("OCERZ_REQTRAP")) return;
    size_t tl = trap ? strlen(trap) : 0;
    int hit = 0;
    if (!trap) { }
    else if (num == 4) {
        uint64_t buf = cpu->gpr[OCERZ_RSI], len = cpu->gpr[OCERZ_RDX];
        if (len && len < 0x100000 && ocerz_addr_readable(buf) && ocerz_addr_readable(buf + len - 1))
            hit = memmem(ocerz_g2h(buf), (size_t)len, trap, tl) != NULL;
    } else if (num == 121) {
        uint64_t iov = cpu->gpr[OCERZ_RSI], cnt = cpu->gpr[OCERZ_RDX];
        for (uint64_t i = 0; i < cnt && i < 64 && !hit; i++) {
            if (!ocerz_addr_readable(iov + i * 16 + 15)) break;
            uint64_t b = ocerz_ld(iov + i * 16, 8), l = ocerz_ld(iov + i * 16 + 8, 8);
            if (l && l < 0x100000 && ocerz_addr_readable(b) && ocerz_addr_readable(b + l - 1))
                hit = memmem(ocerz_g2h(b), (size_t)l, trap, tl) != NULL;
        }
    }
    static const char *rtrap = (const char *)-1;
    static int rreq = -1; static uint32_t rhandle = 0;
    if (rtrap == (const char *)-1) {
        rtrap = getenv("OCERZ_REQTRAP");
        if (rtrap) { rreq = (int)strtol(rtrap, NULL, 10); const char *c = strchr(rtrap, ':'); rhandle = c ? (uint32_t)strtoul(c + 1, NULL, 16) : 0; }
    }
    if (rtrap && !hit) {
        uint64_t b = 0, l = 0;
        if (num == 4) { b = cpu->gpr[OCERZ_RSI]; l = cpu->gpr[OCERZ_RDX]; }
        else if (num == 121 && cpu->gpr[OCERZ_RDX] >= 1 && ocerz_addr_readable(cpu->gpr[OCERZ_RSI] + 15)) {
            b = ocerz_ld(cpu->gpr[OCERZ_RSI], 8); l = ocerz_ld(cpu->gpr[OCERZ_RSI] + 8, 8);
        }
        if (b && l >= 16 && ocerz_addr_readable(b + 15) &&
            (int)ocerz_ld(b, 4) == rreq && (uint32_t)ocerz_ld(b + 12, 4) == rhandle)
            hit = 1;
    }
    if (!hit) return;
    pe_scan_print(cpu, "WRITETRAP", "");
}

static void pagetrap_init(void)
{
    if (g_pagetrap_lo != ~0ull) return;
    const char *e = getenv("OCERZ_PAGETRAP");
    g_pagetrap_lo = 0; g_pagetrap_hi = 0;
    if (!e) return;
    char *end = NULL;
    uint64_t a = strtoull(e, &end, 0);
    uint64_t len = (end && *end == ':') ? strtoull(end + 1, NULL, 0) : 1;
    g_pagetrap_lo = len == 1 ? (a & ~0x3fffull) : a;
    g_pagetrap_hi = len == 1 ? g_pagetrap_lo + 0x4000 : a + len;
}
static void pagetrap_check(OcerzCPU *cpu, int num)
{
    pagetrap_init();
    if (!g_pagetrap_hi) return;
    uint64_t a = cpu->gpr[OCERZ_RDI], l = cpu->gpr[OCERZ_RSI];
    const char *what;
    switch (num) {
    case 73: what = "munmap"; break;
    case 74: what = "mprotect"; break;
    case 75: what = "madvise"; break;
    case 197: if (!(cpu->gpr[OCERZ_R10] & MAP_FIXED)) return; what = "mmap-fixed"; break;
    default: return;
    }
    if (!(a < g_pagetrap_hi && g_pagetrap_lo < a + l)) return;
    char d[160];
    snprintf(d, sizeof d, " %s addr=%#llx len=%#llx a3=%#llx a4=%#llx", what,
             (unsigned long long)a, (unsigned long long)l,
             (unsigned long long)cpu->gpr[OCERZ_RDX], (unsigned long long)cpu->gpr[OCERZ_R10]);
    pe_scan_print(cpu, "PAGETRAP", d);
}

static void peekguard(OcerzCPU *cpu, int class, int num, const char *when)
{
    static uint64_t addr, last;
    static int on = -1;
    if (on < 0) {
        const char *g = getenv("OCERZ_PEEKGUARD");
        on = g ? 1 : 0;
        if (on) { addr = strtoull(g, NULL, 0); last = ocerz_ld(addr, 8); }
    }
    if (!on)
        return;
    uint64_t v = ocerz_ld(addr, 8);
    if (v != last) {
        fprintf(stderr, "ocerz: PEEKGUARD [%#llx] %#llx -> %#llx at %s of sys=%d/%d rip=%#llx "
                        "a0=%#llx a1=%#llx a2=%#llx\n",
                (unsigned long long)addr, (unsigned long long)last, (unsigned long long)v,
                when, class, num, (unsigned long long)cpu->rip,
                (unsigned long long)cpu->gpr[OCERZ_RDI],
                (unsigned long long)cpu->gpr[OCERZ_RSI],
                (unsigned long long)cpu->gpr[OCERZ_RDX]);
        fflush(stderr);
        last = v;
    }
}


void ocerz_bigring_init(void)
{
    const char *e = getenv("OCERZ_SYSRING");
    unsigned long n = e ? strtoul(e, NULL, 0) : 0;
    if (n < 64 || (n & (n - 1)))
        return;
    g_bigring = calloc(n, sizeof *g_bigring);
    if (g_bigring)
        g_bigring_mask = (uint32_t)(n - 1);
}

void ocerz_bigring_dump(void)
{
    if (!g_bigring)
        return;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint32_t n = g_bigring_n, cap = g_bigring_mask + 1;
    for (uint32_t k = n > cap ? n - cap : 0; k < n; k++) {
        const SysRingEntry *e = &g_bigring[k & g_bigring_mask];
        fprintf(stderr, "ocerz: SYSRING[%d] tid=..%04x %10.1fms %d/%d a0=%#llx a1=%#llx a2=%#llx ret=%#llx peek=%#llx/%#llx/%#llx/%#llx\n",
                (int)getpid(), (unsigned)(e->a2 >> 48), (double)((int64_t)(e->t - now)) / 1e6,
                e->num >> 24, e->num & 0xffffff, (unsigned long long)e->a0, (unsigned long long)e->a1,
                (unsigned long long)(e->a2 & 0xffffffffull), (unsigned long long)e->ret,
                (unsigned long long)e->peek, (unsigned long long)e->peek2, (unsigned long long)e->peek3,
                (unsigned long long)e->peek4);
    }
}

static void ocerz_bigring_push(OcerzCPU *cpu, const SysRingEntry *e)
{
    if (!g_bigring)
        return;
    uint32_t k = __atomic_fetch_add(&g_bigring_n, 1, __ATOMIC_RELAXED) & g_bigring_mask;
    g_bigring[k] = *e;
    g_bigring[k].a2 = (g_bigring[k].a2 & 0xffffffffull) | ((cpu->host_tid & 0xffffull) << 48);
}

static uint32_t sysring_enter(OcerzCPU *cpu, int class, int num)
{
    uint32_t at = cpu->sysring_n++;
    __typeof__(cpu->sysring[0]) *e = &cpu->sysring[at % 24];
    e->t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    e->num = (int32_t)((class << 24) | num);
    e->a0 = cpu->gpr[OCERZ_RDI];
    e->a1 = cpu->gpr[OCERZ_RSI];
    e->a2 = cpu->gpr[OCERZ_RDX];
    e->ret = ~0ull;
    e->peek = e->peek2 = e->peek3 = e->peek4 = 0;
    return at;
}

static void sysring_exit(OcerzCPU *cpu, uint32_t at, int class, int num)
{
    __typeof__(cpu->sysring[0]) *e = &cpu->sysring[at % 24];
    if (cpu->sysring_n - at > 24)
        return;
    e->ret = cpu->gpr[OCERZ_RAX] | ((cpu->rflags & OCERZ_CF) ? (1ull << 63) : 0);
    uint64_t buf = 0, len = 0;
    if (class == 2 && (num == 3 || num == 4) && !(cpu->rflags & OCERZ_CF) && cpu->gpr[OCERZ_RAX] >= 8) {
        buf = e->a1;
        len = cpu->gpr[OCERZ_RAX];
    } else if (class == 2 && num == 121 && !(cpu->rflags & OCERZ_CF) && ocerz_addr_readable(e->a1 + 31)) {
        buf = ocerz_ld(e->a1, 8);
        len = ocerz_ld(e->a1 + 8, 8);
        uint64_t b1 = e->a2 > 1 ? ocerz_ld(e->a1 + 16, 8) : 0;
        if (b1 && ocerz_ld(e->a1 + 24, 8) >= 8 && ocerz_addr_readable(b1) && ocerz_addr_readable(b1 + 7))
            e->peek3 = ocerz_ld(b1, 8);
        uint64_t b2 = e->a2 > 2 && ocerz_addr_readable(e->a1 + 47) ? ocerz_ld(e->a1 + 32, 8) : 0;
        if (b2 && ocerz_ld(e->a1 + 40, 8) >= 8 && ocerz_addr_readable(b2) && ocerz_addr_readable(b2 + 7))
            e->peek4 = ocerz_ld(b2, 8);
    }
    if (buf && ocerz_addr_readable(buf) && ocerz_addr_readable(buf + 7))
        e->peek = ocerz_ld(buf, 8);
    if (class == 2 && (num == 3 || num == 4) && buf) {
        if (len >= 16 && ocerz_addr_readable(buf + 15))
            e->peek2 = ocerz_ld(buf + 8, 8);
        if (len >= 40 && ocerz_addr_readable(buf + 39))
            e->peek3 = ocerz_ld(buf + 32, 8);
        if (len >= 48 && ocerz_addr_readable(buf + 47))
            e->peek4 = ocerz_ld(buf + 40, 8);
    } else if (buf && len >= 40 && ocerz_addr_readable(buf + 39)) {
        e->peek2 = ocerz_ld(buf + 32, 8);
    }
    ocerz_bigring_push(cpu, e);
}

/* The calls XNU restarts (ERESTART) when a signal whose handler has SA_RESTART interrupts them, where select, poll,
 * kevent, the sleeps and the semaphore and ulock waits return EINTR whatever the handler asked. */
static int restartable_bsd(int num)
{
    switch (num) {
    case 3: case 4: case 5: case 7: case 27: case 28: case 29: case 30: case 120: case 121: case 133: case 153:
    case 154: case 396: case 397: case 398: case 400: case 401: case 402: case 403: case 404: case 411: case 412:
    case 413: case 414: case 415:
        return 1;
    }
    return 0;
}

/* whether every signal ready for the guest (as deliver_async_signals takes them) has a handler installed with
 * SA_RESTART, so the call they interrupted is made again once they are handled; native mode's bridge asks too */
int ocerz_signals_restart(OcerzCPU *cpu)
{
    uint64_t ready = (__atomic_load_n(&cpu->sig_pending, __ATOMIC_SEQ_CST) & ~cpu->sig_mask) |
                     (uint64_t)((ocerz_peek_pending_async_sig() & async_accept(cpu->sig_mask)) >> 1);
    for (uint64_t r = ready; r; r &= r - 1) {
        int sig = __builtin_ctzll(r) + 1;
        if (sig >= OCERZ_NSIG || guest_sigact[sig].handler <= 1 || !(guest_sigact[sig].flags & DARWIN_SA_RESTART))
            return 0;
    }
    return ready != 0;
}

/*
 * syscall(number, ...) made as a call, which is how a native-mode guest makes it: libSystem's export is a special
 * record, because the native function would hand the host kernel the guest's structures and bypass the guest's
 * signal state and address space.  The x86 stub behind that export only moves the fourth argument from rcx to r10
 * and makes system call 0, the kernel's indirect one, which dispatch_bsd_at unpacks; rsp is at the return address
 * here as it is at the stub's syscall instruction, so the seventh argument is found where it was.  The result is
 * left as the instruction leaves it: rax, and the carry flag beside an errno in rax.
 */
int ocerz_guest_syscall(struct OcerzVM *vm, OcerzCPU *cpu)
{
    cpu->gpr[OCERZ_R10] = cpu->gpr[OCERZ_RCX];
    cpu->rflags &= ~(uint64_t)OCERZ_CF;
    cpu->cur_sys_class = 2;
    cpu->cur_sys_num = (int)(cpu->gpr[OCERZ_RDI] & 0xffffff);
    int rc = dispatch_bsd(vm, cpu, 0);
    cpu->cur_sys_class = -1;
    return rc;
}

int ocerz_handle_syscall(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t rax = cpu->gpr[OCERZ_RAX];
    int class = (int)((rax >> 24) & 0xff);
    int num = (int)(rax & 0xffffff);
    const uint64_t args[6] = { cpu->gpr[OCERZ_RDI], cpu->gpr[OCERZ_RSI], cpu->gpr[OCERZ_RDX], cpu->gpr[OCERZ_R10],
                               cpu->gpr[OCERZ_R8], cpu->gpr[OCERZ_R9] };
    uint32_t ring_at = sysring_enter(cpu, class, num);
    int sr_was = ocerz_jit_sr_leave();
    if (class == 2 && num == 250 && (int)args[2] == VM_INHERIT_SHARE)
        ocerz_jit_note_inherit_share();
    peekguard(cpu, class, num, "entry");

    if (class == 2 && (num == 4 || num == 121 || num == 154 || num == 397 || num == 415))
        writetrap_check(cpu, num == 121 ? 121 : 4);
    if (class == 2 && (num == 73 || num == 74 || num == 75 || num == 197))
        pagetrap_check(cpu, num);

    static int hml = -1;
    if (hml < 0) hml = getenv("OCERZ_HOSTMASKLOG") ? 1 : 0;
    if (hml) {
        sigset_t m; uint32_t v = 0;
        if (pthread_sigmask(SIG_BLOCK, NULL, &m) == 0) {
            for (int sg = 1; sg < 32; sg++) if (sigismember(&m, sg)) v |= 1u << sg;
            if (v != cpu->host_mask_last) {
                cpu->host_mask_changes++;
                fprintf(stderr, "ocerz: HOSTMASK[%d] cpu#%u kport=%#x mask %#x -> %#x at sys=%d/%d rip=%#llx depth=%u\n",
                        (int)getpid(), cpu->cpu_number, cpu->host_kport, cpu->host_mask_last, v,
                        class, num, (unsigned long long)cpu->rip, cpu->in_sighandler);
                cpu->host_mask_last = v;
            }
        }
    }

    if (cpu->in_sighandler && OCERZ_ENV_ON("OCERZ_SIGCTXLOG"))
        fprintf(stderr, "ocerz: SIGCTX[%d] cpu#%u depth=%u sys=%d/%d rip=%#llx a0=%#llx a1=%#llx a2=%#llx\n",
                (int)getpid(), cpu->cpu_number, cpu->in_sighandler, class, num,
                (unsigned long long)cpu->rip, (unsigned long long)cpu->gpr[OCERZ_RDI],
                (unsigned long long)cpu->gpr[OCERZ_RSI], (unsigned long long)cpu->gpr[OCERZ_RDX]);

    static int g_sccount = -1;
    if (g_sccount < 0)
        g_sccount = getenv("OCERZ_SCCOUNT") ? 1 : 0;
    if (g_sccount && class == 2) {
        static uint64_t g_schist[640];
        static uint64_t g_sctotal;
        if (num >= 0 && num < 640)
            __atomic_fetch_add(&g_schist[num], 1, __ATOMIC_RELAXED);
        uint64_t t = __atomic_add_fetch(&g_sctotal, 1, __ATOMIC_RELAXED);
        if ((t & ((1ull << 16) - 1)) == 0) {
            uint64_t snap[640];
            for (int i = 0; i < 640; i++)
                snap[i] = __atomic_load_n(&g_schist[i], __ATOMIC_RELAXED);
            fprintf(stderr, "ocerz: SCCOUNT t=%lluM cur num=%d rip=%#llx ret=%#llx a0=%#llx a1=%#llx a2=%#llx | top:",
                    (unsigned long long)(t >> 20), num, (unsigned long long)cpu->rip,
                    (unsigned long long)ocerz_ld(cpu->gpr[OCERZ_RSP], 8),
                    (unsigned long long)cpu->gpr[OCERZ_RDI], (unsigned long long)cpu->gpr[OCERZ_RSI],
                    (unsigned long long)cpu->gpr[OCERZ_RDX]);
            for (int k = 0; k < 6; k++) {
                int best = -1;
                uint64_t bestv = 0;
                for (int i = 0; i < 640; i++)
                    if (snap[i] > bestv) { bestv = snap[i]; best = i; }
                if (best < 0) break;
                fprintf(stderr, " [%d]=%lluM", best, (unsigned long long)(bestv >> 20));
                snap[best] = 0;
            }
            fprintf(stderr, "\n");
        }
    }

    int rc;
    switch (class) {
    case 1: {
        static int mslow = -1;
        if (mslow < 0) mslow = getenv("OCERZ_MACHSLOW") ? 1 : 0;
        if (mslow) {
            uint64_t a0 = cpu->gpr[OCERZ_RDI], a1 = cpu->gpr[OCERZ_RSI];
            uint64_t rip0 = cpu->rip;
            uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            cpu->block_started_ns = t0;
            cpu->block_what = num;
            cpu->cur_sys_class = class; cpu->cur_sys_num = num;
            rc = dispatch_mach(vm, cpu, num);
            cpu->cur_sys_class = -1;
            cpu->block_started_ns = 0;
            uint64_t dt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
            if (dt > 3000000000ull)
                fprintf(stderr, "ocerz: MACHSLOW[%d] cpu#%u trap=%d dt=%llus rip=%#llx a0=%#llx a1=%#llx rcvname=%#llx kr=%#llx\n",
                        (int)getpid(), cpu->cpu_number, num,
                        (unsigned long long)(dt / 1000000000ull),
                        (unsigned long long)rip0,
                        (unsigned long long)a0, (unsigned long long)a1,
                        (unsigned long long)(cpu->gpr[OCERZ_R9] >> 32),
                        (unsigned long long)cpu->gpr[OCERZ_RAX]);
        } else {
            cpu->cur_sys_class = class; cpu->cur_sys_num = num;
            rc = dispatch_mach(vm, cpu, num);
            cpu->cur_sys_class = -1;
        }
        break;
    }
    case 2:
        if (g_sccount) {
            uint64_t a0 = cpu->gpr[OCERZ_RDI], a1 = cpu->gpr[OCERZ_RSI], a2 = cpu->gpr[OCERZ_RDX];
            uint64_t ret = ocerz_ld(cpu->gpr[OCERZ_RSP], 8), ic0 = vm->insn_count;
            uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            cpu->block_started_ns = t0;
            cpu->block_what = num;
            cpu->cur_sys_class = class; cpu->cur_sys_num = num;
            rc = dispatch_bsd(vm, cpu, num);
            cpu->cur_sys_class = -1;
            cpu->block_started_ns = 0;
            uint64_t dt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
            if (dt > 20000000ull)
                fprintf(stderr, "ocerz: SCSLOW num=%d dt=%llums addr=%#llx len=%#llx a2=%#llx ret=%#llx dicount=%#llx\n",
                        num, (unsigned long long)(dt / 1000000ull), (unsigned long long)a0,
                        (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)ret,
                        (unsigned long long)(vm->insn_count - ic0));
        } else {
            cpu->cur_sys_class = class; cpu->cur_sys_num = num;
            rc = dispatch_bsd(vm, cpu, num);
            cpu->cur_sys_class = -1;
        }
        break;
    case 3:
        cpu->cur_sys_class = class; cpu->cur_sys_num = num;
        rc = dispatch_machdep(vm, cpu, num);
        cpu->cur_sys_class = -1;
        break;
    default:

        if (!ocerz_gs_is_teb_band(cpu->gs_base) && cpu->wine_teb_base &&
            ocerz_addr_committed(cpu->wine_teb_base)) {
            if (ENV_SET("OCERZ_GSTRACE"))
                fprintf(stderr, "ocerz: SIGSYS gs %#llx -> TEB %#llx rip=%#llx\n",
                        (unsigned long long)cpu->gs_base,
                        (unsigned long long)cpu->wine_teb_base, (unsigned long long)cpu->rip);
            cpu->unix_gs_base = cpu->gs_base;
            cpu->gs_base = cpu->wine_teb_base;
        }
        g_ocerz_deliver_src = 2;
        if (sr_was)
            ocerz_jit_sr_enter();
        if (ocerz_signal_deliver(cpu, OCERZ_SIGSYS, 0, 0, 0))
            return OCERZ_STEP_OK;
        OCERZ_FATAL("unknown syscall class=%d num=%d (rax=%#llx) rip=%#llx\n",
                    class, num, (unsigned long long)rax, (unsigned long long)cpu->rip);
        return OCERZ_STEP_FATAL;
    }

    peekguard(cpu, class, num, "exit");
    if (sr_was)
        ocerz_jit_sr_enter();
    sysring_exit(cpu, ring_at, class, num);
    /* A call a signal interrupted (EINTR), whose handlers asked for SA_RESTART, goes back onto its syscall instruction
     * with its number and arguments: the handler deliver_async_signals sets up returns there and the call is made
     * again, as XNU restarts it.  A signal that lands between the guest's last check and the kernel wait is not run
     * until the unstick monitor (vm.c) interrupts the wait, and a read whose handler was installed with SA_RESTART
     * must not see the EINTR that took. */
    if (rc == OCERZ_STEP_OK && class == 2 && restartable_bsd(num) && (cpu->rflags & OCERZ_CF) &&
        cpu->gpr[OCERZ_RAX] == EINTR && ocerz_signals_restart(cpu)) {
        cpu->gpr[OCERZ_RAX] = rax;
        cpu->gpr[OCERZ_RDI] = args[0];
        cpu->gpr[OCERZ_RSI] = args[1];
        cpu->gpr[OCERZ_RDX] = args[2];
        cpu->gpr[OCERZ_R10] = args[3];
        cpu->gpr[OCERZ_R8] = args[4];
        cpu->gpr[OCERZ_R9] = args[5];
        cpu->rip -= 2;   /* syscall is 0f 05 */
    }
    if (rc == OCERZ_STEP_OK)
        deliver_async_signals(vm, cpu, ocerz_take_pending_async_sig_mask(async_accept(cpu->sig_mask)));
    ocerz_vm_suspend_point(cpu);
    return rc;
}
