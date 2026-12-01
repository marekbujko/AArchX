/*
 * The bridges themselves: what a virtual library's export actually does.
 *
 * A descriptor here is a name, a host symbol and a signature; src/abi.c owns
 * everything the signature then implies.  The guest arrives in the middle of a
 * System V call with the return address on the stack, the engine reads the
 * arguments that signature describes out of wherever x86-64 left them, calls
 * the real arm64 function in the host library, and puts the result back where
 * x86 code looks for it.  Which export is which host function under which
 * signature is not written here at all: it is the fn record the API database
 * (ocerz/apidb.h) carries for the export.  What is left here is turning a
 * record into a descriptor, the exports that are not a call at all, and the
 * count of crossings.  The counting happens before that split, so _exit and
 * its kind appear in the report like anything else.
 *
 * ---- a descriptor is made once, when it is first wanted ----
 * ocerz_bridge_lookup finds the export's record through ocerz_apidb_find and
 * returns the descriptor made from it, making it on the first lookup: the host
 * symbol resolved in the library the record belongs to, the signature parsed,
 * and each struct record bound to the integer register its argument arrives in,
 * or the guest stack slot past the sixth, as CFSocketCreate's seventh does,
 * and to every shape record of the name it gives.  A special record becomes a
 * descriptor holding the handler this file knows by the record's handler name,
 * from a table of name and function.  A stub, data or var record, or no record,
 * has no descriptor.  The answer, including an answer of none, is stored in an
 * atomic word per entry of a per-library table, and a descriptor is only ever
 * made under one lock with the word checked again inside it, so two threads
 * that race to look an export up receive the same pointer and nothing is made
 * twice.  Descriptors are never freed, and every string a descriptor holds
 * points into the parsed database, which is never freed either.  Making one
 * also records whether its signature fits the argument registers of both ABIs,
 * scalars only and no more of them than System V has registers for, because
 * such a crossing goes through ocerz_abi_perform_registers and builds no
 * stack block or structure buffer at all.
 *
 * ---- the signature is the declared one, not the convenient one ----
 * A signature is read off the function's declaration in the SDK, because the
 * engine acts on the distinctions that declaration makes: a 32-bit argument is
 * re-extended on the way across and a 32-bit result on the way back, so
 * writing L where the header says int is not a harmless rounding of the truth.
 * A three-class shape - void, integer, pointer - could not tell an int from a
 * long and would pass every integer on as the full 64 bits it found, survivable
 * only for as long as the guest happened to leave the upper half clean.
 *
 * ---- what is deliberately absent ----
 * Variadic functions as fn records.  Apple's arm64 ABI passes variadic
 * arguments on the stack while x86-64 passes them in registers, and a signature
 * has nowhere to say where a function's fixed arguments stop, so a variadic
 * function bridged by its signature would be quietly wrong rather than refused.
 * The database carries them as stub records, and they fall back to naming
 * themselves.  The variadic functions a format string describes are special
 * records instead, and so are the Objective-C message sends, whose signature is
 * the method's: the handler table names the functions src/objcbridge.c answers
 * them with.  So are open, fcntl, ioctl and the other functions whose ellipsis
 * stands for one fixed argument, answered by src/sysbridge.c along with the
 * memory, non-local jump and process calls a crossing cannot make.
 *
 * ---- functions that call back ----
 * qsort and bsearch take a comparator, which the guest supplies as x86 code.
 * Their signatures name that argument with class c and the comparator's own
 * signature in braces, and the engine interns the guest function to a native
 * trampoline before the call, so a record needs nothing beyond the notation.
 * While the comparator runs the thread is executing guest code again, not native
 * code, so ocerz_bridge_guest_enter clears the frame for that stretch and
 * ocerz_bridge_guest_leave restores it: a fault inside the comparator is the
 * guest's, handled the ordinary way, and a strcmp the comparator makes raises
 * and lowers a frame of its own inside it.
 *
 * ---- Audio Units the guest registers ----
 * AudioComponentRegister is special for the same reason in a larger shape: the
 * factory answers a table of guest Open, Close and Lookup functions, and Lookup
 * answers each AudioUnit selector's method.  The handler keeps the component
 * descriptions, wraps each interface the factory returns, and converts a method
 * only when Lookup asks for it, so AudioComponentFindNext, AudioComponentCount,
 * AudioComponentInstanceNew and the AudioUnit property calls reach guest code.
 *
 * ---- callbacks on threads the guest never created ----
 * libdispatch's function-pointer entry points are bridged: dispatch_async_f,
 * dispatch_sync_f and dispatch_apply_f, with the global queues, the semaphores
 * and dispatch_release that a plain C program needs around them.  They call
 * guest code on threads the guest never created.  qsort runs its comparator on
 * the thread that called qsort, a thread that already has a guest cpu to run it
 * on.  dispatch_async_f returns at once, and its work function runs later on one
 * of libdispatch's own workers, a thread with no x86 register state, no guest
 * stack and no bridge frame, after the crossing that handed the function over
 * has ended.  dispatch_apply_f spreads its iterations over those workers and the
 * calling thread together.  dispatch_sync_f normally runs its work on the
 * calling thread, an optimization the header describes rather than promises,
 * and runs it on the main thread instead when the queue is the main queue or
 * targets it.  So these exports are the proof that a native framework's own
 * threads can run guest callbacks, and their records differ from qsort's in
 * nothing but the notation: giving such a thread a guest cpu is the engine's
 * business, not this file's.  A work function held past the call that received
 * it is exactly the case for which an interned slot is never given back, and
 * because one function under one notation interns to one slot, a program that
 * submits the same work a million times uses one slot, not a million.
 * dispatch_apply_f's DISPATCH_APPLY_AUTO is a null queue, which the pointer
 * conversion passes through as null.
 *
 * ---- guest threads ----
 * pthread_create's start routine is a callback held past the call and run on a
 * thread the guest never created, which is exactly what the two sections above
 * already handle, so a guest thread needs no mechanism of its own: the native
 * pthread_create starts a host thread, that thread calls the trampoline, is given
 * a guest personality on the way in, and runs the start routine, whose result
 * comes back through pthread_join.  The mutex and condition functions are
 * forwarded as they are, which is sound only because pthread_mutex_t,
 * pthread_cond_t and the rest have the same size and alignment on x86_64 and
 * arm64 and the same initializer signatures, so a mutex a guest initialized
 * statically is a valid native mutex; that was checked with sizeof and the
 * initializer values compiled for both architectures, not assumed.
 *
 * ---- fortified string functions ----
 * An optimizing build of ordinary C calls __memcpy_chk, __strcpy_chk and the
 * rest instead of the plain functions whenever the compiler knows the size of
 * the destination, so a program that only ever wrote strcpy imports
 * ___strcpy_chk.  They are bridged exactly like their plain counterparts, with
 * the destination size as one more integer argument; the native versions do the
 * bounds check and abort on overflow.  The variadic ones, __sprintf_chk and
 * __snprintf_chk, are special records answered the way printf is.
 *
 * ---- why null has to survive the conversion ----
 * ocerz_g2h is affine: it adds a base.  Applied to a null guest pointer it
 * produces the base of the arena, which is a plausible-looking address that is
 * not null, and free(NULL), time(NULL), a getenv that misses, a strstr that
 * does not match and a memchr that runs off the end all turn on the difference.
 * The engine's conversions therefore pass zero through untouched in both
 * directions.  In native mode the base is zero and every one of those cases
 * works whether the check is there or not, which is exactly why it is written
 * down: the mode that hides the bug is the mode this file was written for.
 *
 * ---- a descriptor that does not hold up is no descriptor ----
 * A stub record, a fn whose host symbol dlsym cannot find, a special naming a
 * handler this file does not have, and a struct record whose argument the
 * signature does not place in an integer register or a stack slot, behind a
 * structure passed by value, are the same thing to the
 * caller: no descriptor, and the behaviour of naming the export and stopping.
 * A refusal is a bug report, while a crossing made through something nobody
 * could resolve would be a wrong answer, so the failures are not allowed to
 * differ.  Resolution and parsing both happen in the lookup, which runs once
 * per export, so nothing on the crossing path touches dlsym or a string.
 *
 * ---- a crossing says, for as long as it lasts, that it is happening ----
 * Every fault a guest thread took before this layer existed was the guest's,
 * because guest code was the only code such a thread ran.  A crossing ends
 * that: for the length of one call the thread is running Apple's own arm64
 * code, so a guest that hands strcpy a pointer it had no business handing it
 * faults inside libSystem, at an instruction pointer belonging to nothing the
 * translator emitted.  Nobody downstream can tell that from a translator bug
 * unless this file writes down what the thread is in the middle of, so it does:
 * a thread-local frame naming the library, the export, the signature and the
 * host address, raised immediately before the call and lowered immediately
 * after, with a depth counting nesting because a bridged function may in
 * principle re-enter and it is the innermost crossing that describes the fault.
 * The raise, the call and the lower are one small function with no other way
 * out, which is what keeps the pair honest rather than anyone remembering to
 * write the second half.  It looks the thread's frame up once and raises and
 * lowers through that address, since every thread-local lookup is a call of
 * its own on this platform.  The special exports raise nothing, _exit above all: a
 * frame raised around a function that never returns would stay raised for the
 * rest of the process.  A fault recovered by jumping out of a crossing instead
 * of returning through it is the one exit the pair cannot see, and nothing takes
 * it.  The crash handler stops the process on a fault in native code rather than
 * jumping out, and a guest fault inside a callback does not jump past the
 * crossing either: the guest call installs its own recovery point, so the
 * recovery lands inside the callback, below the saved frame, and the frame is
 * put back when the callback returns.
 *
 * The frame is read from inside a signal handler, which may not allocate and
 * may not take a lock, so it copies nothing: every string in it belongs to the
 * parsed database and the address is the descriptor's own, all of them never
 * freed and all printable from a handler exactly as they are found.
 * OCERZ_BRIDGELOG prints those same three names once per crossing, from a
 * variable read once into a static so the hot path pays a predictable branch
 * and never a getenv, followed by the guest's return address and rdi.  The
 * return address names the guest code that made the call, which is what tells
 * one caller of objc_release from another, and rdi is the first argument as a
 * raw word, most often the object or buffer the call is about.  Neither is
 * dereferenced, and no other argument is printed: the signature already says
 * what shape they were, and most of them are pointers into guest memory that a
 * log line has no business reading.  OCERZ_BRIDGELOG=2 also prints rax and rdx
 * as the crossing returns, which is how a failing call is told from the calls
 * around it when the program only reacts to the failure much later.
 *
 * ---- counting ----
 * Each descriptor carries its own crossing count, and every descriptor made is
 * linked into one list, so OCERZ_BRIDGESTAT's report at exit walks that list:
 * the crossings, how many descriptors were crossed at least once, and how many
 * fn and special records the libraries the bridge was asked about declare, then
 * the crossed exports busiest first.
 *
 * ---- leaving the process ----
 * C's exit runs the atexit handlers, flushes stdio and ends the process; _exit
 * and _Exit only end it.  In native mode a guest's atexit is the host's, so its
 * handlers are callbacks on the host's list, and the host's stdio is the guest's
 * stdio.  The exit handler therefore calls the host's exit while the guest is
 * still running: each handler runs as the callback it is, stdio is flushed by the
 * library that buffered it, and the process ends there.  Letting the VM wind down
 * first would not do, because a callback into a VM that has exited is refused,
 * and the handlers would silently never run.  exit_now is _exit's handler and
 * calls the host's _exit, running nothing and flushing nothing: stdio a guest
 * buffered and never flushed is lost, as it is on a real system, which it would
 * not be if the VM wound down through ocerz's own exit, since that ends in the
 * host's exit.
 *
 * ---- the stack probe ----
 * clang calls ___chkstk_darwin from any x86_64 function whose frame is larger
 * than a page, with the frame size in RAX and every register expected back
 * unchanged, so that each page of the new frame is touched in order and a
 * guard page is hit before anything below it.  A guest's stacks are mapped
 * whole when ocerz creates them, so there is nothing to probe: the chkstk
 * handler only returns.  Its stub, like __tlv_bootstrap's, pushes r11 before it
 * spends that register on the export id, so the handler takes r11 back off the
 * stack first and every register the guest had is the one it gets.
 *
 * ---- thread-local variables ----
 * __tlv_bootstrap is not a function any host library exports; it is the thunk
 * a guest's thread-local variable descriptors are bound to, and it has to return
 * the variable's address while preserving every register but RAX.  A trap into
 * ocerz preserves them all by construction, so it is a special export whose
 * handler, tlv_bootstrap, asks ocerz_tlv_address for this thread's copy and
 * returns that in RAX.  Its stub, unlike every other, saved the guest's r11 on
 * the stack before trapping, since clang keeps live values in r11 across a
 * thread-local access, so the handler restores r11 from there before returning.
 * It raises no bridge frame, because nothing it runs is native framework code.
 *
 * ---- signals ----
 * A guest's signal handlers are x86 code, and a native sigaction cannot be
 * handed one: the host kernel would jump into guest bytes.  So sigaction,
 * signal, sigprocmask, pthread_sigmask, sigaltstack, raise, kill and
 * pthread_kill are special exports whose handlers go to the same guest signal
 * table, masks and alternate stacks the syscall path keeps, through the entry
 * points src/syscall.c exports for exactly this, with a trampoline in guest
 * memory standing in for the _sigtramp an x86 libc would have supplied.  Those
 * entry points answer 0 or an errno, and the handlers here turn that into the
 * shape the guest's declaration promises: -1 with errno set for the POSIX calls,
 * the errno itself for pthread_sigmask and pthread_kill, SIG_ERR for signal.
 * errno is the host's own, since ___error is bridged to the host's __error.
 * kill aimed at this process is raise when the guest catches or blocks the
 * signal, so that it runs its handler on the calling thread before returning;
 * a signal the guest ignores or leaves to its default action goes to the host's
 * kill of this process, not to the calling thread as raise sends it, because a
 * dispatch signal source, a kqueue EVFILT_SIGNAL, sees only a signal sent to
 * the process, and a Swift program's DispatchSource.makeSignalSource never
 * fired.  Aimed anywhere else it is the host's kill.
 * The sigset helpers are plain crossings, since a sigset_t is the same 32 bits on
 * both sides.
 *
 * A handler runs on the state after the call that raised it, so no special
 * builds a signal frame itself.  Each finishes its call first - result in RAX,
 * return address popped - and only then asks whether anything is pending and
 * unmasked, and delivers it on top of that finished state.  Every ordinary
 * crossing asks the same question on its way out, and that is the delivery
 * policy for native mode: a signal that arrives while a thread is inside native
 * code, or one sent from another thread, reaches its handler when that thread's
 * crossing returns, the way a cache-mode thread takes it at its next syscall.
 * The question is a thread-local load and two loads and a branch, which a
 * crossing does not notice.
 *
 * ---- loading code at run time ----
 * Host dyld has never heard of an image ocerz's loader mapped, and the host's
 * dlopen would load arm64 code, so neither dlopen nor any question about the
 * guest's images can cross.  dlopen and its relatives, dlsym, dladdr, dlclose,
 * dlerror and the image-list half of the dyld API are special exports whose
 * handlers read the arguments out of the registers and hand them to the native
 * loader in src/dyld.c, which owns the answers.  What only a handler knows is
 * where the call came from: the caller's return address is the word at rsp
 * when the stub traps, so it is what RTLD_NEXT, RTLD_SELF, @loader_path and
 * @rpath are resolved against, except for dlopen_from, whose caller names
 * itself in its third argument.  A dlopen runs guest code - add-image callbacks,
 * +load methods and initializers - and it runs it on the calling thread below
 * the guest's stack pointer less the red zone, the same place a callback from
 * native code lands, so a dylib is initialized on the thread that asked for it,
 * as dyld initializes it.  A path is copied out of guest memory first, so the
 * loader never reads a string the guest could change underneath it.
 *
 * The questions about the program's own build are answered from the guest main
 * image's LC_BUILD_VERSION, and the at-least forms, whose argument is a
 * dyld_build_version_t passed by value in one register on both architectures,
 * are handed with that image's header to the host's own dyld_sdk_at_least and
 * dyld_minos_at_least, which read load commands and know the yearly version
 * sets; an x86_64 header reads the same to them.  dyld_get_active_platform
 * answers the main image's platform, which for a program ocerz runs is macOS.
 *
 * ---- the host libraries ----
 * A virtual library stands for the host library of the same install name, and
 * the bridge stands in for exactly the install names the database has a file
 * for.  libSystem is the process's default search scope, since every image in
 * ocerz already links it.  Any other library is opened the first time anything
 * asks for one of its symbols, which is while the guest is still being loaded,
 * and that open is when its initializers run: on a current macOS CoreFoundation
 * is already mapped into every process, but __CFInitialize has not run until
 * something opens it.  Initializers have side effects on the host process, so
 * the host's signal dispositions are compared across that open and any it
 * changed is named, and the guest's environment is a copy main.c took before
 * loading began, because __CFInitialize calls setenv.
 *
 * ---- the guest's identity ----
 * The process native frameworks run in is ocerz's, and they ask the process
 * who it is.  CoreFoundation takes the main bundle, the process name NSProcessInfo
 * and NSLog report and the arguments NSProcessInfo hands out from the process
 * path and the crt_externs variables, and it takes them once, in __CFInitialize.
 * Left alone those are ocerz's path and ocerz's argv, so an application's
 * NSBundle answers came from the directory ocerz sits in, its Info.plist and
 * resources were never found, and NSApplicationMain had nothing to launch.  Two
 * things change that.  ocerz_bridge_set_process_args points the host's NXArgc,
 * NXArgv and __progname, the variables _NSGetArgc, _NSGetArgv and _NSGetProgname
 * hand out, at the guest's argument count, vector and program name: dyld.c calls
 * it once with the guest's arguments before any library is loaded, and again
 * with the vectors on the guest's own stack once they are built, so that
 * *_NSGetArgv() is the very argv main receives, as it is on a real system.  And
 * the first framework opened opens CoreFoundation first, with CFProcessPath
 * naming the guest's executable, which CoreFoundation honours in a process that
 * is not restricted; the variable is taken out again, or put back as it was, the
 * moment that open returns.  CoreFoundation keeps what it read, so the bundle,
 * the name and the arguments stay the guest's, while neither the guest's
 * environment nor a child it spawns ever sees the variable: a native child that
 * inherited it would take its parent's bundle for its own.  A framework's
 * initializer can reach CoreFoundation's, so none may run first; libSystem and
 * libobjc cannot, and opening them initializes nothing of CoreFoundation's.  The
 * environment copy main.c took is older than all of this and never holds the
 * variable either.
 *
 * _NSGetArgc, _NSGetArgv, _NSGetEnviron, _NSGetProgname, getprogname and
 * setprogname then cross like any other function.  They answer the host's
 * variables, which now hold the guest's values, and those are the very
 * variables the _NXArgc, _NXArgv, _environ and ___progname data exports name,
 * so what a guest writes through one it reads back through the other; a special
 * answering from slots of its own would be a second copy that goes stale at the
 * first setenv.  Two answers cannot come from the host, because host dyld's
 * _NSGetExecutablePath names ocerz and _NSGetMachExecuteHeader ocerz's own
 * header.  Those are specials: the first copies the guest executable's real path
 * and leaves the size alone when it fits, or returns -1 with the size the path
 * needs, as dyld does, and the second returns the guest main image's header.
 *
 * With the identity in place NSApplicationMain and CFBundleGetMainBundle cross
 * as ordinary functions.  NSApplicationMain reads the guest's Info.plist, looks
 * the principal class up by name, which a guest class registered with the native
 * runtime satisfies, loads the main nib out of the guest's bundle, whose objects
 * name guest classes and reach guest outlets and actions through the native
 * runtime, and runs the application on the thread that called it, the main
 * thread, with every delegate method and action a callback into guest code.  It
 * never returns: -terminate: ends the process through the host's exit, which runs
 * the guest's atexit handlers, since they are on the host's list, and flushes the
 * host's stdio, which is the guest's.
 *
 * ---- CoreFoundation ----
 * CoreFoundation's functions are ordinary crossings resolved inside the native
 * framework through ocerz_bridge_host_symbol, never through the process-wide
 * search order.  A CFTypeRef needs no translation on the way across in either
 * direction, and that is a consequence of the address map rather than a
 * shortcut: native mode runs a position-independent guest in the identity map,
 * so the native object a CFStringCreateWithCString returns is an address the
 * guest can hold, compare and hand back, and the same object retrieved twice is
 * the same pointer.  No handle table stands between the two, because one would
 * only have to reproduce that identity at the price of a lookup on every call.
 * Boolean and UniChar results use the engine's narrow classes, since arm64
 * extends them to 32 bits where x86 leaves the upper bits of a narrow register
 * undefined.
 *
 * What does need converting is a structure of function pointers passed by
 * address: an array's or dictionary's callbacks, a timer's, observer's or
 * source's context.  CoreFoundation copies each of them when it creates the
 * object, so the bridge copies the guest's structure first, converts every
 * function-pointer word through ocerz_abi_callback_convert, and passes the
 * address of that copy in its place for the length of the call.  A word that
 * already points at native code, as every word of a copy of
 * kCFTypeArrayCallBacks does, passes through unchanged, so CoreFoundation still
 * recognises the standard callbacks by content.  A structure that is itself
 * native, &kCFTypeArrayCallBacks as the guest was bound to it, is passed as it
 * is.  Which argument holds such a structure is a struct record, and what each
 * word of each version of it is, a shape record; the version is read out of the
 * structure's first word at every crossing, and a version no shape record
 * describes names itself and stops, because guessing at the layout of a context
 * would put a guest pointer where native code will call it.  CoreFoundation's
 * structures carry a CFIndex version, but CoreGraphics' start with a 32-bit
 * unsigned int and four bytes of padding, which a structure filled field by field
 * leaves as whatever was on the stack, so a word that matches no version whole is
 * matched again on its low half.
 */
#include "ocerz/bridge.h"
#include "ocerz/bundle.h"
#include "ocerz/apidb.h"
#include "ocerz/abi.h"
#include "ocerz/blocks.h"
#include "ocerz/vm.h"
#include "ocerz/dyld.h"
#include "ocerz/mem.h"
#include "ocerz/interp.h"
#include "ocerz/syscall.h"
#include "ocerz/vdylib.h"
#include "ocerz/objcbridge.h"
#include "ocerz/sysbridge.h"

#include <crt_externs.h>
#include <dlfcn.h>
#include <stdatomic.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/loader.h>
#include <mach/kern_return.h>
#include <mach/mach.h>
#include <malloc/malloc.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define BR_NONE ((struct OcerzBridgeFn *)(uintptr_t)1)

typedef struct BrStructBinding {
    int argpos;
    int reg;
    int slot;
    const char *shape;
    const OcerzApiShape **versions;
    int nversions;
} BrStructBinding;

typedef struct BrInplaceBinding {
    int reg;
    uint32_t offset;
    const char *sig;
} BrInplaceBinding;

struct OcerzBridgeFn {
    const char *lib;
    const char *sym;
    const char *host;
    const char *sig;
    int (*special)(struct OcerzVM *vm, OcerzCPU *cpu);
    void *addr;
    OcerzAbiSig parsed;
    int register_only;
    int nstructs;
    BrStructBinding structs[OCERZ_APIDB_STRUCT_ARGS];
    int ninplace;
    BrInplaceBinding inplace[OCERZ_APIDB_INPLACE];
    uint64_t calls;
    int waits;                    /* BR_WAITS_*: the call can wait in the kernel for a signal to interrupt */
    int cancels;                  /* and is a cancellation point: every one of those but the $NOCANCEL forms */
    struct OcerzBridgeFn *next;
};

typedef struct BrLib {
    const OcerzApiLibrary *api;
    void *_Atomic handle;
    struct OcerzBridgeFn *_Atomic *fns;
    struct BrLib *next;
} BrLib;

static BrLib *_Atomic g_br_libs;
static struct OcerzBridgeFn *_Atomic g_br_made;
static pthread_mutex_t g_br_libs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_br_fn_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_br_host_lock = PTHREAD_MUTEX_INITIALIZER;

static void br_exitlog(const OcerzCPU *cpu, const char *how)
{
    if (!getenv("OCERZ_EXITLOG"))
        return;
    extern char ocerz_cmdline_summary[];
    uint64_t rsp = cpu->gpr[OCERZ_RSP], fp = cpu->gpr[OCERZ_RBP];
    fprintf(stderr, "ocerz: EXITLOG[%d \"%s\"] %s code=%d from=%#llx ret-chain:", (int)getpid(),
            ocerz_cmdline_summary, how, (int)cpu->gpr[OCERZ_RDI], (unsigned long long)ocerz_ld(rsp, 8));
    for (int d = 0; d < 8 && fp > 0x10000 && fp < OCERZ_TOP_HI; d++) {
        fprintf(stderr, " %#llx", (unsigned long long)ocerz_ld(fp + 8, 8));
        uint64_t nf = ocerz_ld(fp, 8);
        if (nf <= fp)
            break;
        fp = nf;
    }
    fprintf(stderr, "\n");
}

static int br_exit(struct OcerzVM *vm, OcerzCPU *cpu)
{
    br_exitlog(cpu, "exit");
    exit((int)(cpu->gpr[OCERZ_RDI] & 0xff));
}

static int br_exit_now(struct OcerzVM *vm, OcerzCPU *cpu)
{
    br_exitlog(cpu, "_exit");
    _exit((int)(cpu->gpr[OCERZ_RDI] & 0xff));
}

static int br_error(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t rsp = cpu->gpr[OCERZ_RSP];
    cpu->rip = ocerz_ld(rsp, 8);
    cpu->gpr[OCERZ_RSP] = rsp + 8;
    cpu->gpr[OCERZ_RAX] = cpu->gs_base ? cpu->gs_base + OCERZ_ERRNO_SLOT
                                       : ocerz_h2g(__error());
    return OCERZ_STEP_OK;
}

static int br_answer(struct OcerzVM *vm, OcerzCPU *cpu, uint64_t rax);

/* A call answered with 0 and not made: an export no header declares, whose
   arguments ocerz cannot know, and whose effect a program can do without.  The
   overrides name each one and say why. */
static int br_nothing(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_answer(vm, cpu, 0);
}

/* libRosetta's two questions about translation (tools/sdkgen/overrides).  The
   native library would answer them for the arm64 process ocerz is. */
static int br_rosetta_current_translated(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_answer(vm, cpu, 1);
}

static int br_rosetta_process_translated(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static bool (*native_answer)(pid_t);
    static int looked;
    pid_t pid = (pid_t)cpu->gpr[OCERZ_RDI];
    if (pid == getpid())
        return br_answer(vm, cpu, 1);
    if (!looked) {
        void *library = dlopen("/usr/lib/libRosetta.dylib", RTLD_LAZY | RTLD_LOCAL);
        native_answer = library ? (bool (*)(pid_t))dlsym(library, "rosetta_is_process_translated") : NULL;
        looked = 1;
    }
    return br_answer(vm, cpu, native_answer && native_answer(pid) ? 1 : 0);
}

static int br_bzero(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t dst = cpu->gpr[OCERZ_RDI];
    struct OcerzBridgeFrame outer;
    ocerz_bridge_raise(&outer, OCERZ_BRIDGE_LIBSYSTEM, "___bzero", "p(pL)", (const void *)bzero);
    if (dst)
        bzero(ocerz_g2h(dst), (size_t)cpu->gpr[OCERZ_RSI]);
    ocerz_bridge_lower(&outer);
    return br_answer(vm, cpu, dst);
}

static int br_abort(struct OcerzVM *vm, OcerzCPU *cpu)
{
    fprintf(stderr, "ocerz: bridge: the guest called abort\n");
    /* abort ends the process at once.  A request for the VM to exit waits for
       the other threads, and a thread that aborted inside Boehm's
       stop-the-world (Mono's crash handler) left them suspended: the game
       froze with its audio thread looping. */
    fflush(stderr);
    _exit(134);
}

static int br_stack_chk_fail(struct OcerzVM *vm, OcerzCPU *cpu)
{
    fprintf(stderr, "ocerz: bridge: the guest overran a stack guard (__stack_chk_fail)\n");
    fflush(stderr);
    _exit(134);   /* as br_abort does */
}

static int br_tlv_bootstrap(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t desc = cpu->gpr[OCERZ_RDI];
    uint64_t addr = ocerz_tlv_address(cpu, desc);
    if (!addr) {
        fprintf(stderr, "ocerz: bridge: thread-local variable descriptor %#llx could not be resolved\n",
                (unsigned long long)desc);
        ocerz_vm_request_exit(vm, 134);
        return OCERZ_STEP_EXIT;
    }
    uint64_t rsp = cpu->gpr[OCERZ_RSP];
    cpu->gpr[OCERZ_R11] = ocerz_ld(rsp, 8);
    cpu->rip = ocerz_ld(rsp + 8, 8);
    cpu->gpr[OCERZ_RSP] = rsp + 16;
    cpu->gpr[OCERZ_RAX] = addr;
    return OCERZ_STEP_OK;
}

static int br_chkstk(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t rsp = cpu->gpr[OCERZ_RSP];
    cpu->gpr[OCERZ_R11] = ocerz_ld(rsp, 8);
    cpu->rip = ocerz_ld(rsp + 8, 8);
    cpu->gpr[OCERZ_RSP] = rsp + 16;
    return OCERZ_STEP_OK;
}

static int br_answer(struct OcerzVM *vm, OcerzCPU *cpu, uint64_t rax);

static int br_settle(struct OcerzVM *vm, OcerzCPU *cpu);

#define BR_THUNK_MAX 128u
#define BR_THUNK_STRIDE 16u
#define BR_THUNK_SLOT 0x800u

typedef struct BrThunk {
    const void *fn;
    const char *name;
    const char *notation;
    OcerzAbiSig *sig;
} BrThunk;

static BrThunk g_br_thunks[BR_THUNK_MAX];
static _Atomic unsigned g_br_thunks_n;
static _Atomic uint64_t g_br_thunk_page;
static pthread_mutex_t g_br_thunk_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t br_thunk_page_locked(void)
{
    uint64_t have = atomic_load(&g_br_thunk_page);
    if (have)
        return have;
    uint64_t tramp = ocerz_vdylib_trampoline(OCERZ_VDYLIB_TRAMP_NATIVE_FN);
    uint64_t made = tramp ? ocerz_map_anywhere(OCERZ_GUEST_PAGE_SIZE, PROT_READ | PROT_WRITE) : 0;
    if (!made)
        return 0;
    uint8_t *buf = ocerz_g2h(made);
    memset(buf, 0xcc, OCERZ_GUEST_PAGE_SIZE);
    for (unsigned k = 0; k < BR_THUNK_MAX; k++) {
        uint8_t *t = buf + (size_t)k * BR_THUNK_STRIDE;
        uint32_t number = k;
        int32_t rel = (int32_t)((int64_t)BR_THUNK_SLOT - (int64_t)(k * BR_THUNK_STRIDE + 12));
        t[0] = 0x41;
        t[1] = 0xba;
        memcpy(t + 2, &number, 4);
        t[6] = 0xff;
        t[7] = 0x25;
        memcpy(t + 8, &rel, 4);
    }
    memcpy(buf + BR_THUNK_SLOT, &tramp, 8);
    if (ocerz_protect(made, OCERZ_GUEST_PAGE_SIZE, PROT_READ | PROT_EXEC) != OCERZ_OK) {
        ocerz_unmap(made, OCERZ_GUEST_PAGE_SIZE);
        return 0;
    }
    atomic_store(&g_br_thunk_page, made);
    return made;
}

uint64_t ocerz_bridge_native_thunk(const void *fn, const char *name, const char *notation)
{
    if (!fn || !notation)
        return 0;
    uint64_t answer = 0;
    pthread_mutex_lock(&g_br_thunk_lock);
    unsigned n = atomic_load(&g_br_thunks_n), k;
    for (k = 0; k < n; k++)
        if (g_br_thunks[k].fn == fn)
            break;
    if (k == n && n < BR_THUNK_MAX) {
        OcerzAbiSig *sig = calloc(1, sizeof *sig);
        if (sig && ocerz_abi_parse(notation, sig) == OCERZ_OK) {
            g_br_thunks[n].fn = fn;
            g_br_thunks[n].name = name ? name : "(native function)";
            g_br_thunks[n].notation = strdup(notation);
            g_br_thunks[n].sig = sig;
            atomic_store(&g_br_thunks_n, n + 1);
        } else {
            free(sig);
            k = BR_THUNK_MAX;
        }
    }
    if (k < BR_THUNK_MAX) {
        uint64_t page = br_thunk_page_locked();
        if (page)
            answer = page + (uint64_t)k * BR_THUNK_STRIDE;
    }
    pthread_mutex_unlock(&g_br_thunk_lock);
    return answer;
}

int ocerz_bridge_thunk_trap(struct OcerzVM *vm, OcerzCPU *cpu)
{
    unsigned k = (unsigned)(cpu->gpr[OCERZ_R10] & 0xffffffffu);
    if (k >= atomic_load(&g_br_thunks_n)) {
        OCERZ_FATAL("bridge: a thunk numbered %u for a native function was called, and ocerz made no such thunk\n", k);
        return OCERZ_STEP_FATAL;
    }
    const BrThunk *t = &g_br_thunks[k];
    struct OcerzBridgeFrame outer;
    ocerz_bridge_raise(&outer, "ocerz", t->name, t->notation, t->fn);
    int rc = ocerz_abi_perform(t->sig, t->fn, cpu);
    ocerz_bridge_lower(&outer);
    if (rc != OCERZ_STEP_OK)
        return rc;
    return br_settle(vm, cpu);
}

#define BR_ZONE_WORDS 25
#define BR_ZONE_VERSION_WORD 13
#define BR_ZONE_VERSION_CAP 13u
#define BR_ZONE_VIEWS 32u

typedef struct BrZoneView {
    uint64_t view;
    malloc_zone_t *native;
    uint64_t made[BR_ZONE_WORDS];
} BrZoneView;

static BrZoneView g_br_views[BR_ZONE_VIEWS];
static _Atomic unsigned g_br_views_n;
static pthread_mutex_t g_br_views_lock = PTHREAD_MUTEX_INITIALIZER;

static const BrZoneView *br_view_find(uint64_t view)
{
    unsigned n = atomic_load(&g_br_views_n);
    for (unsigned k = 0; view && k < n; k++)
        if (g_br_views[k].view == view)
            return &g_br_views[k];
    return NULL;
}

static malloc_zone_t *brz_native(malloc_zone_t *given)
{
    const BrZoneView *v = br_view_find(ocerz_h2g(given));
    return v ? v->native : given;
}

static size_t brz_size(malloc_zone_t *g, const void *p)
{
    malloc_zone_t *z = brz_native(g);
    return z->size ? z->size(z, p) : 0;
}

static void *brz_malloc(malloc_zone_t *g, size_t n)
{
    malloc_zone_t *z = brz_native(g);
    return z->malloc(z, n);
}

static void *brz_calloc(malloc_zone_t *g, size_t a, size_t b)
{
    malloc_zone_t *z = brz_native(g);
    return z->calloc(z, a, b);
}

static void *brz_valloc(malloc_zone_t *g, size_t n)
{
    malloc_zone_t *z = brz_native(g);
    return z->valloc(z, n);
}

static void brz_free(malloc_zone_t *g, void *p)
{
    malloc_zone_t *z = brz_native(g);
    z->free(z, p);
}

static void *brz_realloc(malloc_zone_t *g, void *p, size_t n)
{
    malloc_zone_t *z = brz_native(g);
    return z->realloc(z, p, n);
}

static void brz_destroy(malloc_zone_t *g)
{
    malloc_destroy_zone(brz_native(g));
}

static unsigned brz_batch_malloc(malloc_zone_t *g, size_t size, void **results, unsigned n)
{
    malloc_zone_t *z = brz_native(g);
    return z->batch_malloc ? z->batch_malloc(z, size, results, n) : 0;
}

static void brz_batch_free(malloc_zone_t *g, void **ptrs, unsigned n)
{
    malloc_zone_t *z = brz_native(g);
    if (z->batch_free) {
        z->batch_free(z, ptrs, n);
        return;
    }
    for (unsigned k = 0; k < n; k++)
        if (ptrs[k])
            z->free(z, ptrs[k]);
}

static void *brz_memalign(malloc_zone_t *g, size_t align, size_t n)
{
    malloc_zone_t *z = brz_native(g);
    return z->memalign ? z->memalign(z, align, n) : NULL;
}

static void brz_free_definite_size(malloc_zone_t *g, void *p, size_t n)
{
    malloc_zone_t *z = brz_native(g);
    if (z->version >= 6 && z->free_definite_size)
        z->free_definite_size(z, p, n);
    else
        z->free(z, p);
}

static size_t brz_pressure_relief(malloc_zone_t *g, size_t goal)
{
    malloc_zone_t *z = brz_native(g);
    return z->version >= 8 && z->pressure_relief ? z->pressure_relief(z, goal) : 0;
}

static boolean_t brz_claimed_address(malloc_zone_t *g, void *p)
{
    malloc_zone_t *z = brz_native(g);
    if (z->version >= 10 && z->claimed_address)
        return z->claimed_address(z, p);
    return z->size && z->size(z, p) != 0;
}

static void brz_try_free_default(malloc_zone_t *g, void *p)
{
    malloc_zone_t *z = brz_native(g);
    if (z->version >= 13 && z->try_free_default)
        z->try_free_default(z, p);
    else
        free(p);
}

static size_t brz_good_size(malloc_zone_t *g, size_t n)
{
    malloc_zone_t *z = brz_native(g);
    return z->introspect && z->introspect->good_size ? z->introspect->good_size(z, n) : malloc_good_size(n);
}

static boolean_t brz_check(malloc_zone_t *g)
{
    malloc_zone_t *z = brz_native(g);
    return z->introspect && z->introspect->check ? z->introspect->check(z) : 1;
}

static void brz_print(malloc_zone_t *g, boolean_t verbose)
{
    malloc_zone_t *z = brz_native(g);
    if (z->introspect && z->introspect->print)
        z->introspect->print(z, verbose);
}

static void brz_log(malloc_zone_t *g, void *address)
{
    malloc_zone_t *z = brz_native(g);
    if (z->introspect && z->introspect->log)
        z->introspect->log(z, address);
}

static void brz_force_lock(malloc_zone_t *g)
{
    malloc_zone_t *z = brz_native(g);
    if (z->introspect && z->introspect->force_lock)
        z->introspect->force_lock(z);
}

static void brz_force_unlock(malloc_zone_t *g)
{
    malloc_zone_t *z = brz_native(g);
    if (z->introspect && z->introspect->force_unlock)
        z->introspect->force_unlock(z);
}

static void brz_statistics(malloc_zone_t *g, malloc_statistics_t *stats)
{
    malloc_zone_statistics(brz_native(g), stats);
}

static boolean_t brz_zone_locked(malloc_zone_t *g)
{
    malloc_zone_t *z = brz_native(g);
    return z->introspect && z->introspect->zone_locked ? z->introspect->zone_locked(z) : 0;
}

static void brz_reinit_lock(malloc_zone_t *g)
{
    malloc_zone_t *z = brz_native(g);
    if (z->version >= 9 && z->introspect && z->introspect->reinit_lock)
        z->introspect->reinit_lock(z);
}

#define BR_ZONE_INTROSPECT_WORD 12
#define BR_ZONE_INTROSPECT_AT 0x400u
#define BR_ZONE_INTROSPECT_WORDS 17

static const struct {
    int word;
    const void *fn;
    const char *name;
    const char *notation;
} g_br_introspect_fns[] = {
    { 1, brz_good_size, "(zone good_size)", "L(pL)" },
    { 2, brz_check, "(zone check)", "i(p)" },
    { 3, brz_print, "(zone print)", "v(pi)" },
    { 4, brz_log, "(zone log)", "v(pp)" },
    { 5, brz_force_lock, "(zone force_lock)", "v(p)" },
    { 6, brz_force_unlock, "(zone force_unlock)", "v(p)" },
    { 7, brz_statistics, "(zone statistics)", "v(pp)" },
    { 8, brz_zone_locked, "(zone zone_locked)", "i(p)" },
    { 13, brz_reinit_lock, "(zone reinit_lock)", "v(p)" },
};

static const struct {
    int word;
    const void *fn;
    const char *name;
    const char *notation;
} g_br_zone_fns[] = {
    { 2, brz_size, "(zone size)", "L(pp)" },
    { 3, brz_malloc, "(zone malloc)", "p(pL)" },
    { 4, brz_calloc, "(zone calloc)", "p(pLL)" },
    { 5, brz_valloc, "(zone valloc)", "p(pL)" },
    { 6, brz_free, "(zone free)", "v(pp)" },
    { 7, brz_realloc, "(zone realloc)", "p(ppL)" },
    { 8, brz_destroy, "(zone destroy)", "v(p)" },
    { 10, brz_batch_malloc, "(zone batch_malloc)", "u(pLpu)" },
    { 11, brz_batch_free, "(zone batch_free)", "v(ppu)" },
    { 14, brz_memalign, "(zone memalign)", "p(pLL)" },
    { 15, brz_free_definite_size, "(zone free_definite_size)", "v(ppL)" },
    { 16, brz_pressure_relief, "(zone pressure_relief)", "L(pL)" },
    { 17, brz_claimed_address, "(zone claimed_address)", "i(pp)" },
    { 18, brz_try_free_default, "(zone try_free_default)", "v(pp)" },
};

static uint64_t br_zone_view(void *native_zone)
{
    if (!native_zone)
        return 0;
    malloc_zone_t *z = native_zone;
    pthread_mutex_lock(&g_br_views_lock);
    unsigned n = atomic_load(&g_br_views_n), k;
    for (k = 0; k < n; k++)
        if (g_br_views[k].native == z)
            break;
    uint64_t answer = k < n ? g_br_views[k].view : 0;
    if (!answer && n < BR_ZONE_VIEWS) {
        uint64_t page = ocerz_map_anywhere(OCERZ_GUEST_PAGE_SIZE, PROT_READ | PROT_WRITE);
        BrZoneView *v = &g_br_views[n];
        int ok = page != 0;
        memset(v->made, 0, sizeof v->made);
        for (size_t f = 0; ok && f < sizeof g_br_zone_fns / sizeof g_br_zone_fns[0]; f++) {
            v->made[g_br_zone_fns[f].word] = ocerz_bridge_native_thunk(
                g_br_zone_fns[f].fn, g_br_zone_fns[f].name, g_br_zone_fns[f].notation);
            ok = v->made[g_br_zone_fns[f].word] != 0;
        }
        uint64_t introspect[BR_ZONE_INTROSPECT_WORDS] = { 0 };
        for (size_t f = 0; ok && f < sizeof g_br_introspect_fns / sizeof g_br_introspect_fns[0]; f++) {
            introspect[g_br_introspect_fns[f].word] = ocerz_bridge_native_thunk(
                g_br_introspect_fns[f].fn, g_br_introspect_fns[f].name, g_br_introspect_fns[f].notation);
            ok = introspect[g_br_introspect_fns[f].word] != 0;
        }
        if (ok) {
            uint32_t version = z->version < BR_ZONE_VERSION_CAP ? z->version : BR_ZONE_VERSION_CAP;
            v->made[BR_ZONE_INTROSPECT_WORD] = page + BR_ZONE_INTROSPECT_AT;
            for (int w = 0; w < BR_ZONE_INTROSPECT_WORDS; w++)
                ocerz_st(page + BR_ZONE_INTROSPECT_AT + 8u * (unsigned)w, 8, introspect[w]);
            v->made[9] = z->zone_name ? ocerz_h2g((void *)(uintptr_t)z->zone_name) : 0;
            v->made[BR_ZONE_VERSION_WORD] = version;
            for (int w = 0; w < BR_ZONE_WORDS; w++)
                ocerz_st(page + 8u * (unsigned)w, 8, v->made[w]);
            v->view = page;
            v->native = z;
            atomic_store(&g_br_views_n, n + 1);
            answer = page;
        } else if (page) {
            ocerz_unmap(page, OCERZ_GUEST_PAGE_SIZE);
        }
    }
    pthread_mutex_unlock(&g_br_views_lock);
    return answer;
}

#define BR_ZONE_SLOTS 64

static uint64_t g_br_eff[BR_ZONE_SLOTS];
static int g_br_eff_n;
static int g_br_eff_seeded;
static pthread_mutex_t g_br_zones_lock = PTHREAD_MUTEX_INITIALIZER;

static void br_zone_seed_locked(void)
{
    if (g_br_eff_seeded)
        return;
    g_br_eff_seeded = 1;
    void *fn = ocerz_bridge_host_symbol(OCERZ_BRIDGE_LIBSYSTEM, "malloc_get_all_zones");
    if (!fn)
        return;
    uint64_t addrs = 0;
    uint32_t count = 0;
    kern_return_t kr = ((kern_return_t (*)(uint32_t, void *, uint64_t, uint64_t))fn)(
        (uint32_t)mach_task_self(), NULL, (uint64_t)(uintptr_t)&addrs, (uint64_t)(uintptr_t)&count);
    if (kr != 0)
        return;
    uint64_t *list = addrs ? (uint64_t *)(uintptr_t)addrs : NULL;
    for (uint32_t k = 0; k < count && g_br_eff_n < BR_ZONE_SLOTS; k++) {
        uint64_t view = br_zone_view((void *)(uintptr_t)list[k]);
        if (view)
            g_br_eff[g_br_eff_n++] = view;
    }
}

static void br_zone_add(uint64_t zone)
{
    if (!zone)
        return;
    pthread_mutex_lock(&g_br_zones_lock);
    br_zone_seed_locked();
    if (g_br_eff_n < BR_ZONE_SLOTS)
        g_br_eff[g_br_eff_n++] = zone;
    pthread_mutex_unlock(&g_br_zones_lock);
}

static void br_zone_remove(uint64_t zone)
{
    if (!zone)
        return;
    pthread_mutex_lock(&g_br_zones_lock);
    br_zone_seed_locked();
    for (int k = 0; k < g_br_eff_n; k++) {
        if (g_br_eff[k] == zone) {
            g_br_eff[k] = g_br_eff[--g_br_eff_n];
            break;
        }
    }
    pthread_mutex_unlock(&g_br_zones_lock);
}

static int br_malloc_zone_register_tracked(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t zone = cpu->gpr[OCERZ_RDI];
    OCERZ_LOG("bridge: malloc zone register takes zone %#llx, tracked for guest queries\n",
              (unsigned long long)zone);
    br_zone_add(zone);
    return br_answer(vm, cpu, 0);
}

static int br_malloc_zone_unregister_tracked(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t zone = cpu->gpr[OCERZ_RDI];
    OCERZ_LOG("bridge: malloc zone unregister takes zone %#llx\n", (unsigned long long)zone);
    br_zone_remove(zone);
    return br_answer(vm, cpu, 0);
}

static int br_malloc_default_zone_tracked(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t first = 0;
    pthread_mutex_lock(&g_br_zones_lock);
    br_zone_seed_locked();
    if (g_br_eff_n > 0)
        first = g_br_eff[0];
    pthread_mutex_unlock(&g_br_zones_lock);
    if (first)
        return br_answer(vm, cpu, first);
    static void *_Atomic cached = NULL;
    void *fn = cached;
    if (!fn) {
        fn = ocerz_bridge_host_symbol(OCERZ_BRIDGE_LIBSYSTEM, "malloc_default_zone");
        if (!fn)
            return br_answer(vm, cpu, 0);
        cached = fn;
    }
    void *r = ((void *(*)(void))fn)();
    return br_answer(vm, cpu, br_zone_view(r));
}

static int br_malloc_default_purgeable_zone(struct OcerzVM *vm, OcerzCPU *cpu)
{
    void *fn = ocerz_bridge_host_symbol(OCERZ_BRIDGE_LIBSYSTEM, "malloc_default_purgeable_zone");
    if (!fn)
        return br_answer(vm, cpu, 0);
    struct OcerzBridgeFrame outer;
    ocerz_bridge_raise(&outer, OCERZ_BRIDGE_LIBSYSTEM, "_malloc_default_purgeable_zone", "p()", fn);
    void *r = ((void *(*)(void))fn)();
    ocerz_bridge_lower(&outer);
    uint64_t view = br_zone_view(r);
    int known = 0;
    pthread_mutex_lock(&g_br_zones_lock);
    br_zone_seed_locked();
    for (int k = 0; k < g_br_eff_n; k++)
        known |= g_br_eff[k] == view;
    pthread_mutex_unlock(&g_br_zones_lock);
    if (!known)
        br_zone_add(view);
    return br_answer(vm, cpu, view);
}

static int br_malloc_get_all_zones_tracked(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t reader = cpu->gpr[OCERZ_RSI];
    void *native_reader = NULL;
    if (reader) {
        native_reader = ocerz_abi_callback_intern(reader, "i(uLLp)");
        if (!native_reader)
            return br_answer(vm, cpu, (uint64_t)(uint32_t)KERN_FAILURE);
    }
    static void *_Atomic cached = NULL;
    void *fn = cached;
    if (!fn) {
        fn = ocerz_bridge_host_symbol(OCERZ_BRIDGE_LIBSYSTEM, "malloc_get_all_zones");
        if (!fn)
            return br_answer(vm, cpu, (uint64_t)(uint32_t)KERN_FAILURE);
        cached = fn;
    }
    uint64_t task = cpu->gpr[OCERZ_RDI];
    uint64_t addresses = cpu->gpr[OCERZ_RDX];
    uint64_t countp = cpu->gpr[OCERZ_RCX];
    kern_return_t kr = ((kern_return_t (*)(uint32_t, void *, uint64_t, uint64_t))fn)(
        (uint32_t)task, native_reader, addresses, countp);
    if (kr != 0 || !addresses || !countp)
        return br_answer(vm, cpu, (uint64_t)(uint32_t)kr);
    uint64_t eff[BR_ZONE_SLOTS];
    int neff = 0;
    pthread_mutex_lock(&g_br_zones_lock);
    br_zone_seed_locked();
    for (int k = 0; k < g_br_eff_n && neff < BR_ZONE_SLOTS; k++)
        eff[neff++] = g_br_eff[k];
    pthread_mutex_unlock(&g_br_zones_lock);
    if (neff == 0)
        return br_answer(vm, cpu, (uint64_t)(uint32_t)kr);
    uint64_t *out = malloc((size_t)neff * 8);
    if (!out)
        return br_answer(vm, cpu, (uint64_t)(uint32_t)kr);
    for (int k = 0; k < neff; k++)
        out[k] = eff[k];
    ocerz_st(addresses, 8, (uint64_t)(uintptr_t)out);
    ocerz_st(countp, 4, (uint64_t)neff);
    return br_answer(vm, cpu, (uint64_t)(uint32_t)kr);
}

#define BR_ZONE_SIZE 16
#define BR_ZONE_MALLOC 24
#define BR_ZONE_CALLOC 32
#define BR_ZONE_VALLOC 40
#define BR_ZONE_FREE 48
#define BR_ZONE_REALLOC 56
#define BR_ZONE_DESTROY 64
#define BR_ZONE_NAME 72
#define BR_ZONE_MEMALIGN 112
#define BR_ZONE_PRESSURE_RELIEF 128

static int br_zone_is_guest(uint64_t zone)
{
    if (!zone)
        return 0;
    uint64_t fn = ocerz_ld(zone + BR_ZONE_MALLOC, 8);
    return fn && ocerz_abi_is_guest_code(fn);
}

static int br_zone_forward(struct OcerzVM *vm, OcerzCPU *cpu, const char *export_name,
                           const char *sig, unsigned slot, void *_Atomic *cache)
{
    uint64_t zone = cpu->gpr[OCERZ_RDI];
    const BrZoneView *view = br_view_find(zone);
    uint64_t target = zone ? ocerz_ld(zone + slot, 8) : 0;
    if (view ? target != view->made[slot / 8] : br_zone_is_guest(zone)) {
        if (!target)
            return br_answer(vm, cpu, 0);
        cpu->rip = target;
        return OCERZ_STEP_OK;
    }
    void *fn = *cache;
    if (!fn) {
        fn = ocerz_bridge_host_symbol(OCERZ_BRIDGE_LIBSYSTEM, export_name + 1);
        if (!fn)
            return br_answer(vm, cpu, 0);
        *cache = fn;
    }
    struct OcerzBridgeFrame outer;
    ocerz_bridge_raise(&outer, OCERZ_BRIDGE_LIBSYSTEM, export_name, sig, fn);
    uint64_t r = ((uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t))fn)(
        view ? (uint64_t)(uintptr_t)view->native : zone, cpu->gpr[OCERZ_RSI], cpu->gpr[OCERZ_RDX],
        cpu->gpr[OCERZ_RCX]);
    ocerz_bridge_lower(&outer);
    return br_answer(vm, cpu, r);
}

static int br_malloc_zone_malloc(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL;
    return br_zone_forward(vm, cpu, "_malloc_zone_malloc", "p(pL)", BR_ZONE_MALLOC, &cached);
}

static int br_malloc_zone_calloc(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL;
    return br_zone_forward(vm, cpu, "_malloc_zone_calloc", "p(pLL)", BR_ZONE_CALLOC, &cached);
}

static int br_malloc_zone_valloc(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL;
    return br_zone_forward(vm, cpu, "_malloc_zone_valloc", "p(pL)", BR_ZONE_VALLOC, &cached);
}

static int br_malloc_zone_free(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL;
    return br_zone_forward(vm, cpu, "_malloc_zone_free", "v(pp)", BR_ZONE_FREE, &cached);
}

static int br_malloc_zone_realloc(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL;
    return br_zone_forward(vm, cpu, "_malloc_zone_realloc", "p(ppL)", BR_ZONE_REALLOC, &cached);
}

static int br_malloc_zone_memalign(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL;
    return br_zone_forward(vm, cpu, "_malloc_zone_memalign", "p(pLL)", BR_ZONE_MEMALIGN, &cached);
}

/* The typed calls carry a malloc_type_id_t after the untyped arguments. A view passes it on to
   the host's typed call; a guest zone gets its untyped slot, which ignores the extra register. */
static int br_malloc_type_zone_malloc(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL;
    return br_zone_forward(vm, cpu, "_malloc_type_zone_malloc", "p(pLL)", BR_ZONE_MALLOC, &cached);
}

static int br_malloc_type_zone_calloc(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL;
    return br_zone_forward(vm, cpu, "_malloc_type_zone_calloc", "p(pLLL)", BR_ZONE_CALLOC, &cached);
}

static int br_malloc_type_zone_valloc(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL;
    return br_zone_forward(vm, cpu, "_malloc_type_zone_valloc", "p(pLL)", BR_ZONE_VALLOC, &cached);
}

static int br_malloc_type_zone_free(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL;
    return br_zone_forward(vm, cpu, "_malloc_type_zone_free", "v(ppL)", BR_ZONE_FREE, &cached);
}

static int br_malloc_type_zone_realloc(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL;
    return br_zone_forward(vm, cpu, "_malloc_type_zone_realloc", "p(ppLL)",
                           BR_ZONE_REALLOC, &cached);
}

static int br_malloc_type_zone_memalign(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL;
    return br_zone_forward(vm, cpu, "_malloc_type_zone_memalign", "p(pLLL)",
                           BR_ZONE_MEMALIGN, &cached);
}

static int br_malloc_zone_pressure_relief(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL;
    return br_zone_forward(vm, cpu, "_malloc_zone_pressure_relief", "L(pL)",
                           BR_ZONE_PRESSURE_RELIEF, &cached);
}

/* malloc_zone_statistics fills a malloc_statistics_t, a count and three sizes
   laid out alike on both sides: a view answers its host zone's numbers, a null
   zone every host zone's, and a zone of the guest's own nothing ocerz counts. */
static int br_malloc_zone_statistics(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t zone = cpu->gpr[OCERZ_RDI], out = cpu->gpr[OCERZ_RSI];
    const BrZoneView *view = br_view_find(zone);
    malloc_statistics_t st = { 0 };
    if (!zone || view) {
        struct OcerzBridgeFrame outer;
        ocerz_bridge_raise(&outer, OCERZ_BRIDGE_LIBSYSTEM, "_malloc_zone_statistics", "v(pp)",
                           (const void *)malloc_zone_statistics);
        malloc_zone_statistics(view ? view->native : NULL, &st);
        ocerz_bridge_lower(&outer);
    }
    if (out) {
        ocerz_st(out, 8, st.blocks_in_use);
        ocerz_st(out + 8, 8, st.size_in_use);
        ocerz_st(out + 16, 8, st.max_size_in_use);
        ocerz_st(out + 24, 8, st.size_allocated);
    }
    return br_answer(vm, cpu, 0);
}

static int br_malloc_destroy_zone(struct OcerzVM *vm, OcerzCPU *cpu)
{
    br_zone_remove(cpu->gpr[OCERZ_RDI]);
    static void *_Atomic cached = NULL;
    return br_zone_forward(vm, cpu, "_malloc_destroy_zone", "v(p)", BR_ZONE_DESTROY, &cached);
}

static int br_malloc_create_zone(struct OcerzVM *vm, OcerzCPU *cpu)
{
    void *fn = ocerz_bridge_host_symbol(OCERZ_BRIDGE_LIBSYSTEM, "malloc_create_zone");
    if (!fn)
        return br_answer(vm, cpu, 0);
    struct OcerzBridgeFrame outer;
    ocerz_bridge_raise(&outer, OCERZ_BRIDGE_LIBSYSTEM, "_malloc_create_zone", "p(Lu)", fn);
    void *zone = ((void *(*)(uint64_t, unsigned))fn)(cpu->gpr[OCERZ_RDI],
                                                     (unsigned)cpu->gpr[OCERZ_RSI]);
    ocerz_bridge_lower(&outer);
    uint64_t g = br_zone_view(zone);
    br_zone_add(g);
    return br_answer(vm, cpu, g);
}

static int br_malloc_zone_from_ptr(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t ptr = cpu->gpr[OCERZ_RDI];
    void *fn = ocerz_bridge_host_symbol(OCERZ_BRIDGE_LIBSYSTEM, "malloc_zone_from_ptr");
    void *zone = NULL;
    if (fn) {
        struct OcerzBridgeFrame outer;
        ocerz_bridge_raise(&outer, OCERZ_BRIDGE_LIBSYSTEM, "_malloc_zone_from_ptr", "p(p)", fn);
        zone = ((void *(*)(const void *))fn)(ptr ? ocerz_g2h(ptr) : NULL);
        ocerz_bridge_lower(&outer);
    }
    if (zone)
        return br_answer(vm, cpu, br_zone_view(zone));
    uint64_t eff[BR_ZONE_SLOTS];
    int neff = 0;
    pthread_mutex_lock(&g_br_zones_lock);
    br_zone_seed_locked();
    for (int k = 0; k < g_br_eff_n; k++)
        eff[neff++] = g_br_eff[k];
    pthread_mutex_unlock(&g_br_zones_lock);
    for (int k = 0; k < neff; k++) {
        if (br_view_find(eff[k]) || !br_zone_is_guest(eff[k]))
            continue;
        uint64_t size_fn = ocerz_ld(eff[k] + BR_ZONE_SIZE, 8);
        if (!size_fn)
            continue;
        uint64_t args[2] = { eff[k], ptr };
        if (ocerz_vm_call(vm, size_fn, args, 2, (cpu->gpr[OCERZ_RSP] - 256) & ~0xfull))
            return br_answer(vm, cpu, eff[k]);
    }
    return br_answer(vm, cpu, 0);
}

static int br_malloc_get_zone_name(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t zone = cpu->gpr[OCERZ_RDI];
    return br_answer(vm, cpu, zone ? ocerz_ld(zone + BR_ZONE_NAME, 8) : 0);
}

static int br_malloc_set_zone_name(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t zone = cpu->gpr[OCERZ_RDI];
    uint64_t name = cpu->gpr[OCERZ_RSI];
    const BrZoneView *view = br_view_find(zone);
    if (view || br_zone_is_guest(zone)) {
        char *copy = name ? strdup((const char *)ocerz_g2h(name)) : NULL;
        ocerz_st(zone + BR_ZONE_NAME, 8, copy ? ocerz_h2g(copy) : 0);
        if (view)
            malloc_set_zone_name(view->native, copy);
        return br_answer(vm, cpu, 0);
    }
    malloc_set_zone_name((malloc_zone_t *)ocerz_g2h(zone), name ? (const char *)ocerz_g2h(name) : NULL);
    return br_answer(vm, cpu, 0);
}

static void br_return(OcerzCPU *cpu, uint64_t rax)
{
    uint64_t rsp = cpu->gpr[OCERZ_RSP];
    cpu->rip = ocerz_ld(rsp, 8);
    cpu->gpr[OCERZ_RSP] = rsp + 8;
    cpu->gpr[OCERZ_RAX] = rax;
}

static int br_settle(struct OcerzVM *vm, OcerzCPU *cpu)
{
    if (ocerz_peek_pending_async_sig() || (cpu->sig_pending & ~cpu->sig_mask))
        ocerz_guest_deliver_pending(vm, cpu);
    return OCERZ_STEP_OK;
}

/* dyld_stub_binder (ocerz_dyld_lazy_bind): the helper's two pushes come off the stack and the call goes on to the
   function just bound, every register as the caller left it.  An import nothing defines even now ends the program
   with its name, where dyld would abort on the same call. */
static int br_dyld_stub_binder(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t rsp = cpu->gpr[OCERZ_RSP], target = 0;
    char name[512];
    if (!ocerz_dyld_lazy_bind(ocerz_ld(rsp, 8), ocerz_ld(rsp + 8, 8), &target, name, sizeof name)) {
        fprintf(stderr, "ocerz: native: lazy import %s has no definition in any loaded image\n", name);
        ocerz_vm_request_exit(vm, 71);
        return OCERZ_STEP_EXIT;
    }
    cpu->gpr[OCERZ_RSP] = rsp + 16;
    cpu->rip = target;
    return br_settle(vm, cpu);
}

void ocerz_bridge_return(OcerzCPU *cpu, uint64_t rax)
{
    br_return(cpu, rax);
}

int ocerz_bridge_settle(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_settle(vm, cpu);
}

static int br_posix(struct OcerzVM *vm, OcerzCPU *cpu, int err)
{
    if (err) {
        errno = err;
        br_return(cpu, (uint64_t)-1);
    } else {
        br_return(cpu, 0);
    }
    return br_settle(vm, cpu);
}

static int br_sigaction(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_posix(vm, cpu, ocerz_guest_sigaction_user(vm, cpu, (int)cpu->gpr[OCERZ_RDI],
                                                        cpu->gpr[OCERZ_RSI], cpu->gpr[OCERZ_RDX]));
}

static int br_signal(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t old = 0;
    int err = ocerz_guest_signal(vm, cpu, (int)cpu->gpr[OCERZ_RDI], cpu->gpr[OCERZ_RSI], &old);
    if (err) {
        errno = err;
        old = (uint64_t)-1;
    }
    br_return(cpu, old);
    return br_settle(vm, cpu);
}

static int br_sigprocmask(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_posix(vm, cpu, ocerz_guest_sigprocmask(vm, cpu, (int)cpu->gpr[OCERZ_RDI],
                                                     cpu->gpr[OCERZ_RSI], cpu->gpr[OCERZ_RDX]));
}

static int br_pthread_sigmask(struct OcerzVM *vm, OcerzCPU *cpu)
{
    int err = ocerz_guest_sigprocmask(vm, cpu, (int)cpu->gpr[OCERZ_RDI],
                                      cpu->gpr[OCERZ_RSI], cpu->gpr[OCERZ_RDX]);
    br_return(cpu, (uint64_t)(uint32_t)err);
    return br_settle(vm, cpu);
}

/* sigsuspend and pause wait as the guest's own mask says, through ocerz's
   signal state, then answer -1 with EINTR and deliver the signal that ended
   the wait, so its handler runs before the call returns to its caller. */
static int br_suspend(struct OcerzVM *vm, OcerzCPU *cpu, uint64_t mask)
{
    int caught = ocerz_guest_sigsuspend(vm, cpu, mask);
    errno = EINTR;
    br_return(cpu, (uint64_t)-1);
    if (caught)
        ocerz_guest_deliver_now(cpu, caught);
    return br_settle(vm, cpu);
}

/* i386_set_ldt and i386_get_ldt keep the table cache mode's machdep calls do:
   Wine's ntdll.so sets up its 32-bit code and data segments with them. */
static int br_ldt(struct OcerzVM *vm, OcerzCPU *cpu, int num)
{
    long r = ocerz_ldt_call(num, (int32_t)cpu->gpr[OCERZ_RDI], cpu->gpr[OCERZ_RSI],
                            (int32_t)cpu->gpr[OCERZ_RDX]);
    if (r < 0)
        errno = (int)-r;
    br_return(cpu, r < 0 ? (uint64_t)-1 : (uint64_t)(uint32_t)r);
    return br_settle(vm, cpu);
}

static int br_i386_set_ldt(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_ldt(vm, cpu, 5);
}

static int br_i386_get_ldt(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_ldt(vm, cpu, 6);
}

static int br_sigsuspend(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t set = cpu->gpr[OCERZ_RDI];
    return br_suspend(vm, cpu, set ? (uint32_t)ocerz_ld(set, 4) : 0);
}

static int br_pause(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_suspend(vm, cpu, UINT64_MAX);
}

static int br_sigpending(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t set = cpu->gpr[OCERZ_RDI];
    if (set)
        ocerz_st(set, 4, ocerz_guest_sigpending(cpu));
    br_return(cpu, 0);
    return br_settle(vm, cpu);
}

static int br_sigwait(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t set = cpu->gpr[OCERZ_RDI], sigp = cpu->gpr[OCERZ_RSI];
    int got = ocerz_guest_sigwait(vm, cpu, set ? (uint32_t)ocerz_ld(set, 4) : 0);
    if (got && sigp)
        ocerz_st(sigp, 4, (uint32_t)got);
    br_return(cpu, got ? 0 : EINTR);
    return br_settle(vm, cpu);
}

static int br_sigaltstack(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_posix(vm, cpu, ocerz_guest_sigaltstack(vm, cpu, cpu->gpr[OCERZ_RDI],
                                                     cpu->gpr[OCERZ_RSI]));
}

static int br_raise(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_posix(vm, cpu, ocerz_guest_raise(vm, cpu, (int)cpu->gpr[OCERZ_RDI]));
}

static int br_kill(struct OcerzVM *vm, OcerzCPU *cpu)
{
    int pid = (int)cpu->gpr[OCERZ_RDI];
    int sig = (int)cpu->gpr[OCERZ_RSI];
    if (pid == getpid() && sig != 0) {
        if (ocerz_guest_post_to_waiter(sig))
            return br_posix(vm, cpu, 0);
        return br_posix(vm, cpu, ocerz_guest_kill_self(vm, cpu, sig));
    }
    return br_posix(vm, cpu, kill(pid, sig) == 0 ? 0 : errno);
}

static int br_pthread_kill(struct OcerzVM *vm, OcerzCPU *cpu)
{
    int err = ocerz_guest_pthread_kill(vm, cpu, cpu->gpr[OCERZ_RDI], (int)cpu->gpr[OCERZ_RSI]);
    br_return(cpu, (uint64_t)(uint32_t)err);
    return br_settle(vm, cpu);
}

/* readv, writev, preadv, pwritev, sendmsg and recvmsg take arrays of guest
   pointers: in a Wine process a base below the low limit names memory the host
   reaches only through the shadow, and Wine's server requests are gathered
   from the Windows side's buffers, so the kernel failed them with EFAULT and
   Wine reported an access violation.  The array and the msghdr are copied with
   each pointer translated; the two layouts are the same on both sides. */
#define BR_ULF_NO_ERRNO 0x01000000u
#define BR_IOV_MAX 1024

static int br_iov_load(uint64_t giov, int64_t cnt, struct iovec *out)
{
    if (cnt < 0 || cnt > BR_IOV_MAX)
        return EINVAL;
    for (int64_t i = 0; i < cnt; i++) {
        uint64_t base = ocerz_ld(giov + (uint64_t)i * 16, 8);
        out[i].iov_base = base ? ocerz_g2h(base) : NULL;
        out[i].iov_len = (size_t)ocerz_ld(giov + (uint64_t)i * 16 + 8, 8);
    }
    return 0;
}

static int br_iov_call(struct OcerzVM *vm, OcerzCPU *cpu, int kind)
{
    int fd = (int)cpu->gpr[OCERZ_RDI];
    int64_t cnt = (int32_t)cpu->gpr[OCERZ_RDX];
    struct iovec *v = cnt > 0 && cnt <= BR_IOV_MAX ? malloc(sizeof(struct iovec) * (size_t)cnt) : NULL;
    ssize_t r = -1;
    int e = v ? br_iov_load(cpu->gpr[OCERZ_RSI], cnt, v) : EINVAL;
    if (!e) {
        off_t off = (off_t)cpu->gpr[OCERZ_RCX];
        r = kind == 0 ? readv(fd, v, (int)cnt) : kind == 1 ? writev(fd, v, (int)cnt)
          : kind == 2 ? preadv(fd, v, (int)cnt, off) : pwritev(fd, v, (int)cnt, off);
        e = r < 0 ? errno : 0;
    }
    free(v);
    if (e)
        errno = e;
    br_return(cpu, e ? (uint64_t)-1 : (uint64_t)r);
    return br_settle(vm, cpu);
}

extern int __ulock_wait(uint32_t operation, void *addr, uint64_t value, uint32_t timeout_us);
extern int __ulock_wait2(uint32_t operation, void *addr, uint64_t value, uint64_t timeout_ns, uint64_t value2);

/* A guest signal is delivered when the guest next leaves a crossing, so one
   that lands after Wine's msync last looked at its word and before the ulock
   wait reaches the kernel is held until the wait ends, and an APC that would
   have set the word never runs: a service's first RPC reply waited forever and
   services.exe gave up on it.  The wait is marked kickable-if-signalled, the
   unstick monitor (vm.c) interrupts it once a guest signal is pending, and the
   EINTR it returns lets the handler run before msync waits again. */
static int br_ulock(struct OcerzVM *vm, OcerzCPU *cpu, int two)
{
    uint32_t op = (uint32_t)cpu->gpr[OCERZ_RDI];
    void *addr = cpu->gpr[OCERZ_RSI] ? ocerz_g2h(cpu->gpr[OCERZ_RSI]) : NULL;
    uint64_t value = cpu->gpr[OCERZ_RDX], timeout = cpu->gpr[OCERZ_RCX];
    int r, e = 0;
    ocerz_unstick_start();
    cpu->block_sigonly = 1;
    __atomic_store_n(&cpu->block_since_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&cpu->sig_pending, __ATOMIC_SEQ_CST) & ~cpu->sig_mask) {
        r = op & BR_ULF_NO_ERRNO ? -EINTR : -1;
        e = EINTR;
    } else {
        r = two ? __ulock_wait2(op, addr, value, timeout, cpu->gpr[OCERZ_R8])
                : __ulock_wait(op, addr, value, (uint32_t)timeout);
        e = r < 0 ? (op & BR_ULF_NO_ERRNO ? -r : errno) : 0;
    }
    __atomic_store_n(&cpu->block_since_ns, 0, __ATOMIC_SEQ_CST);
    cpu->block_sigonly = 0;
    if (e && !(op & BR_ULF_NO_ERRNO))
        errno = e;
    br_return(cpu, (uint64_t)(int64_t)r);
    return br_settle(vm, cpu);
}

static int br_ulock_wait(struct OcerzVM *vm, OcerzCPU *cpu) { return br_ulock(vm, cpu, 0); }
static int br_ulock_wait2(struct OcerzVM *vm, OcerzCPU *cpu) { return br_ulock(vm, cpu, 1); }

static int br_readv(struct OcerzVM *vm, OcerzCPU *cpu) { return br_iov_call(vm, cpu, 0); }
static int br_writev(struct OcerzVM *vm, OcerzCPU *cpu) { return br_iov_call(vm, cpu, 1); }
static int br_preadv(struct OcerzVM *vm, OcerzCPU *cpu) { return br_iov_call(vm, cpu, 2); }
static int br_pwritev(struct OcerzVM *vm, OcerzCPU *cpu) { return br_iov_call(vm, cpu, 3); }

static int br_msg_call(struct OcerzVM *vm, OcerzCPU *cpu, int recv)
{
    int fd = (int)cpu->gpr[OCERZ_RDI], flags = (int)cpu->gpr[OCERZ_RDX];
    uint64_t gm = cpu->gpr[OCERZ_RSI];
    struct msghdr m;
    memset(&m, 0, sizeof m);
    int e = gm ? 0 : EFAULT;
    struct iovec *v = NULL;
    ssize_t r = -1;
    if (!e) {
        uint64_t name = ocerz_ld(gm, 8), giov = ocerz_ld(gm + 16, 8), control = ocerz_ld(gm + 32, 8);
        int64_t cnt = (int32_t)ocerz_ld(gm + 24, 4);
        m.msg_name = name ? ocerz_g2h(name) : NULL;
        m.msg_namelen = (socklen_t)ocerz_ld(gm + 8, 4);
        m.msg_iovlen = (int)cnt;
        m.msg_control = control ? ocerz_g2h(control) : NULL;
        m.msg_controllen = (socklen_t)ocerz_ld(gm + 40, 4);
        m.msg_flags = (int)ocerz_ld(gm + 44, 4);
        v = cnt > 0 && cnt <= BR_IOV_MAX ? malloc(sizeof(struct iovec) * (size_t)cnt) : NULL;
        e = cnt == 0 ? 0 : v ? br_iov_load(giov, cnt, v) : EINVAL;
        m.msg_iov = v;
    }
    if (!e) {
        r = recv ? recvmsg(fd, &m, flags) : sendmsg(fd, &m, flags);
        e = r < 0 ? errno : 0;
        if (recv && r >= 0) {
            ocerz_st(gm + 8, 4, m.msg_namelen);
            ocerz_st(gm + 40, 4, m.msg_controllen);
            ocerz_st(gm + 44, 4, (uint32_t)m.msg_flags);
        }
    }
    free(v);
    if (e)
        errno = e;
    br_return(cpu, e ? (uint64_t)-1 : (uint64_t)r);
    return br_settle(vm, cpu);
}

static int br_sendmsg(struct OcerzVM *vm, OcerzCPU *cpu) { return br_msg_call(vm, cpu, 0); }
static int br_recvmsg(struct OcerzVM *vm, OcerzCPU *cpu) { return br_msg_call(vm, cpu, 1); }

/* __pthread_kill names its thread by Mach port, wineserver's way of signalling
   its clients' threads: cache mode's system call path routes the caller's own
   thread through the guest's signal state and sends any other a host signal. */
static int br_pthread_kill_port(struct OcerzVM *vm, OcerzCPU *cpu)
{
    int err = 0;
    int r = ocerz_guest_thread_port_kill(vm, cpu, cpu->gpr[OCERZ_RDI], (int)cpu->gpr[OCERZ_RSI], &err);
    if (r)
        errno = err;
    br_return(cpu, r ? (uint64_t)-1 : 0);
    return br_settle(vm, cpu);
}

static int br_nsgetexecutablepath(struct OcerzVM *vm, OcerzCPU *cpu)
{
    const char *path = ocerz_dyld_main_path();
    uint64_t buf = cpu->gpr[OCERZ_RDI];
    uint64_t size_at = cpu->gpr[OCERZ_RSI];
    if (!path || !size_at) {
        br_return(cpu, (uint64_t)(uint32_t)-1);
        return br_settle(vm, cpu);
    }
    uint32_t need = (uint32_t)strlen(path) + 1;
    if ((uint32_t)ocerz_ld(size_at, 4) < need) {
        ocerz_st(size_at, 4, need);
        br_return(cpu, (uint64_t)(uint32_t)-1);
    } else {
        memcpy(ocerz_g2h(buf), path, need);
        br_return(cpu, 0);
    }
    return br_settle(vm, cpu);
}

static int br_nsgetmachexecuteheader(struct OcerzVM *vm, OcerzCPU *cpu)
{
    br_return(cpu, ocerz_main_mh);
    return br_settle(vm, cpu);
}

void ocerz_bridge_set_process_args(int argc, char **argv)
{
    *_NSGetArgc() = argc;
    *_NSGetArgv() = argv;
    if (argc > 0 && argv && argv[0])
        setprogname(argv[0]);
}

static int g_br_cf_identified;

/*
 * A program that embeds ocerz may decide which library answers for a macOS
 * install name: MacShack, which runs these games on iOS, maps each to its own
 * shim or to the iOS framework of the same name.  NULL from the hook falls
 * back to dlopen of the name itself, and with no hook nothing changes.
 */
static void *(*g_br_host_open)(const char *install_name);

void ocerz_bridge_set_host_open(void *(*open)(const char *install_name))
{
    g_br_host_open = open;
}

static void br_identify_corefoundation(void)
{
    const char *path = ocerz_dyld_main_path();
    if (g_br_cf_identified || !path)
        return;
    g_br_cf_identified = 1;
    const char *prev = getenv(OCERZ_BRIDGE_PROCESS_PATH_VAR);
    char *saved = prev ? strdup(prev) : NULL;
    setenv(OCERZ_BRIDGE_PROCESS_PATH_VAR, path, 1);
    void *h = dlopen(OCERZ_BRIDGE_COREFOUNDATION, RTLD_LAZY | RTLD_LOCAL | RTLD_NOLOAD);
    if (!h)
        h = dlopen(OCERZ_BRIDGE_COREFOUNDATION, RTLD_LAZY | RTLD_LOCAL);
    if (saved)
        setenv(OCERZ_BRIDGE_PROCESS_PATH_VAR, saved, 1);
    else
        unsetenv(OCERZ_BRIDGE_PROCESS_PATH_VAR);
    free(saved);
    if (h)
        OCERZ_LOG("bridge: CoreFoundation initialized with the process path %s\n", path);
    else
        OCERZ_LOG("bridge: CoreFoundation will not open to take the guest's identity: %s\n", dlerror());
}

/*
 * AppKit keys its behavior to the SDK the process was linked with, and
 * in native mode that process is ocerz, linked with a current SDK.  So AppKit
 * layer-backs every view, as it never did for the older SDKs Intel games were
 * built with, and traps on "nil return from -makeBackingLayer" when a view that
 * never expected to be layer-backed returns nil (Unity's PlayerWindowView under
 * OpenGL).  NSViewFixupNilFromMakeBackingLayer is AppKit's own switch for that
 * case: it gives such a view a default layer instead.  Registered once, as a
 * registration-domain default, when AppKit first opens.
 */
static void br_appkit_compat(void)
{
    /* objc_msgSend takes its arguments in registers: exact prototypes, never variadic */
    typedef void *(*Send0)(void *, void *);
    typedef void *(*Send1)(void *, void *, const void *);
    typedef void *(*Send2)(void *, void *, const void *, const void *);
    void *(*getClass)(const char *) = dlsym(RTLD_DEFAULT, "objc_getClass");
    void *(*selName)(const char *) = dlsym(RTLD_DEFAULT, "sel_registerName");
    void *send = dlsym(RTLD_DEFAULT, "objc_msgSend");
    const void *(*cfstr)(const void *, const char *, uint32_t) = dlsym(RTLD_DEFAULT, "CFStringCreateWithCString");
    const void **yes = dlsym(RTLD_DEFAULT, "kCFBooleanTrue");
    if (!getClass || !selName || !send || !cfstr || !yes)
        return;
    void *defaults = ((Send0)send)(getClass("NSUserDefaults"), selName("standardUserDefaults"));
    const void *key = cfstr(NULL, "NSViewFixupNilFromMakeBackingLayer", 0x08000100 /* UTF-8 */);
    void *dict = ((Send2)send)(getClass("NSDictionary"), selName("dictionaryWithObject:forKey:"), *yes, key);
    if (defaults && dict)
        ((Send1)send)(defaults, selName("registerDefaults:"), dict);
}

static uint64_t br_stack_below(const OcerzCPU *cpu)
{
    return (cpu->gpr[OCERZ_RSP] - 128) & ~15ull;
}

static uint64_t br_caller(const OcerzCPU *cpu)
{
    return ocerz_ld(cpu->gpr[OCERZ_RSP], 8);
}

static const char *br_guest_path(uint64_t g, char *buf, size_t n)
{
    if (!g)
        return NULL;
    snprintf(buf, n, "%s", (const char *)ocerz_g2h(g));
    return buf;
}

static int br_answer(struct OcerzVM *vm, OcerzCPU *cpu, uint64_t rax)
{
    br_return(cpu, rax);
    return br_settle(vm, cpu);
}

static int br_dlopen_at(struct OcerzVM *vm, OcerzCPU *cpu, uint64_t caller)
{
    char path[4096];
    const char *p = br_guest_path(cpu->gpr[OCERZ_RDI], path, sizeof path);
    uint64_t h = ocerz_dyld_native_dlopen(vm, p, (int)cpu->gpr[OCERZ_RSI], caller, br_stack_below(cpu));
    return br_answer(vm, cpu, h);
}

static int br_dlopen(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_dlopen_at(vm, cpu, br_caller(cpu));
}

static int br_dlopen_from(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_dlopen_at(vm, cpu, cpu->gpr[OCERZ_RDX]);
}

static int br_dlopen_preflight(struct OcerzVM *vm, OcerzCPU *cpu)
{
    char path[4096];
    const char *p = br_guest_path(cpu->gpr[OCERZ_RDI], path, sizeof path);
    return br_answer(vm, cpu, (uint64_t)ocerz_dyld_native_dlopen_preflight(p, br_caller(cpu)));
}

static int br_dlsym(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t name = cpu->gpr[OCERZ_RSI];
    return br_answer(vm, cpu, ocerz_dyld_native_dlsym(cpu->gpr[OCERZ_RDI],
                                                      name ? (const char *)ocerz_g2h(name) : NULL,
                                                      br_caller(cpu)));
}

static int br_dladdr(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_answer(vm, cpu, (uint64_t)ocerz_dyld_native_dladdr(cpu->gpr[OCERZ_RDI], cpu->gpr[OCERZ_RSI]));
}

static int br_dyld_unwind_sections(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_answer(vm, cpu, ocerz_dyld_unwind_sections(cpu->gpr[OCERZ_RDI], cpu->gpr[OCERZ_RSI]));
}

static struct {
    uint32_t task;
    uint32_t mask;
    uint32_t port;
    int behavior;
    int flavor;
    int valid;
} g_br_exc_ports[8];

static int br_task_set_exception_ports(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint32_t task = (uint32_t)cpu->gpr[OCERZ_RDI];
    uint32_t mask = (uint32_t)cpu->gpr[OCERZ_RSI];
    uint32_t port = (uint32_t)cpu->gpr[OCERZ_RDX];
    int behavior = (int)cpu->gpr[OCERZ_RCX];
    int flavor = (int)cpu->gpr[OCERZ_R8];
    OCERZ_LOG("bridge: task_set_exception_ports task=%u mask=%#x port=%u behavior=%d flavor=%d recorded, faults stay with translated code\n",
              task, mask, port, behavior, flavor);
    int slot = -1;
    for (int k = 0; k < 8; k++)
        if (g_br_exc_ports[k].valid && g_br_exc_ports[k].task == task)
            slot = k;
    if (slot < 0)
        for (int k = 0; k < 8 && slot < 0; k++)
            if (!g_br_exc_ports[k].valid)
                slot = k;
    if (slot < 0)
        slot = 0;
    g_br_exc_ports[slot].task = task;
    g_br_exc_ports[slot].mask = mask;
    g_br_exc_ports[slot].port = port;
    g_br_exc_ports[slot].behavior = behavior;
    g_br_exc_ports[slot].flavor = flavor;
    g_br_exc_ports[slot].valid = 1;
    return br_answer(vm, cpu, 0);
}

static int br_swap_exception_ports(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t count_at = ocerz_ld(cpu->gpr[OCERZ_RSP] + 8, 8);
    if (count_at)
        ocerz_st(count_at, 4, 0);
    return br_task_set_exception_ports(vm, cpu);
}

static int br_abort_report(struct OcerzVM *vm, OcerzCPU *cpu)
{
    const char *fmt = cpu->gpr[OCERZ_RDI] ? ocerz_g2h(cpu->gpr[OCERZ_RDI]) : "(no message)";
    fprintf(stderr, "ocerz: bridge: the guest called abort_report_np: %s\n", fmt);
    return br_abort(vm, cpu);
}

static int br_susp_logging(void)
{
    static int en = -1;
    if (en < 0) en = getenv("OCERZ_SUSPLOG") ? 1 : 0;
    return en;
}

static int br_thread_suspend(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint32_t port = (uint32_t)cpu->gpr[OCERZ_RDI];
    int kr = ocerz_vm_thread_suspend_native(port);
    if (br_susp_logging())
        fprintf(stderr, "ocerz: SUSPLOG[%d] suspend port=%#x answer=%d\n", (int)getpid(), port, kr);
    return br_answer(vm, cpu, (uint64_t)(uint32_t)kr);
}

static int br_thread_resume(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint32_t port = (uint32_t)cpu->gpr[OCERZ_RDI];
    int kr = ocerz_vm_thread_resume_native(port);
    if (br_susp_logging())
        fprintf(stderr, "ocerz: SUSPLOG[%d] resume port=%#x answer=%d\n", (int)getpid(), port, kr);
    return br_answer(vm, cpu, (uint64_t)(uint32_t)kr);
}

/* The x86 debug-register flavors: 32-bit, 64-bit, and the one that carries a
   {flavor, count} header ahead of either.  Translated code has no hardware
   breakpoints, so every guest thread's debug registers are zero; Wine's
   macOS wineserver asks for them on every context request with debug
   registers, for threads of other processes too, and checks the header. */
#define BR_X86_DEBUG_STATE32 10
#define BR_X86_DEBUG_STATE64 11
#define BR_X86_DEBUG_STATE   12

static unsigned br_debug_state_count(uint32_t flavor)
{
    return flavor == BR_X86_DEBUG_STATE32 ? 8 : flavor == BR_X86_DEBUG_STATE64 ? 16
         : flavor == BR_X86_DEBUG_STATE ? 18 : 0;
}

static int br_debug_state_get(struct OcerzVM *vm, OcerzCPU *cpu, uint32_t flavor, uint64_t state, uint64_t countp)
{
    unsigned need = br_debug_state_count(flavor);
    if (!state || !countp || (uint32_t)ocerz_ld(countp, 4) < need)
        return br_answer(vm, cpu, KERN_INVALID_ARGUMENT);
    for (unsigned k = 0; k < need; k++)
        ocerz_st(state + 4 * (uint64_t)k, 4, 0);
    if (flavor == BR_X86_DEBUG_STATE) {
        ocerz_st(state, 4, BR_X86_DEBUG_STATE64);
        ocerz_st(state + 4, 4, 16);
    }
    ocerz_st(countp, 4, need);
    return br_answer(vm, cpu, KERN_SUCCESS);
}

/* Setting them is accepted while every register stays zero, which is what a
   context restore or a debugger clearing its breakpoints writes; a breakpoint
   ocerz cannot raise is refused rather than dropped. */
static int br_thread_set_state(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint32_t flavor = (uint32_t)cpu->gpr[OCERZ_RSI];
    uint64_t state = cpu->gpr[OCERZ_RDX];
    uint32_t count = (uint32_t)cpu->gpr[OCERZ_RCX];
    unsigned need = br_debug_state_count(flavor);
    if (!need) {
        fprintf(stderr, "ocerz: bridge: _thread_set_state takes flavor %u, which has no x86 register mapping here\n",
                flavor);
        exit(OCERZ_BRIDGE_UNIMPL_EXIT);
    }
    if (!state || count < need)
        return br_answer(vm, cpu, KERN_INVALID_ARGUMENT);
    for (unsigned k = flavor == BR_X86_DEBUG_STATE ? 2 : 0; k < need; k++)
        if (ocerz_ld(state + 4 * (uint64_t)k, 4))
            return br_answer(vm, cpu, KERN_INVALID_ARGUMENT);
    return br_answer(vm, cpu, KERN_SUCCESS);
}

static int br_thread_get_state(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint32_t port = (uint32_t)cpu->gpr[OCERZ_RDI];
    uint32_t flavor = (uint32_t)cpu->gpr[OCERZ_RSI];
    uint64_t state = cpu->gpr[OCERZ_RDX];
    uint64_t countp = cpu->gpr[OCERZ_RCX];
    if (br_debug_state_count(flavor))
        return br_debug_state_get(vm, cpu, flavor, state, countp);
    /* x86_FLOAT_STATE64: Mono asks for it beside the registers when it
       suspends a thread for its GC, which scans only the integer registers.
       A suspended thread's xmm live in pinned host registers with no accessor
       here, so the answer is the default x87 and SSE state: control 0x37f,
       MXCSR 0x1f80, the rest zero.  A caller that restored a thread's FP state
       from it would lose its xmm; none has been seen. */
    if (flavor == 5) {
        if (!state || !countp || (uint32_t)ocerz_ld(countp, 4) < 131)
            return br_answer(vm, cpu, KERN_INVALID_ARGUMENT);
        for (uint64_t k = 0; k < 524; k += 4)
            ocerz_st(state + k, 4, 0);
        ocerz_st(state + 8, 2, 0x37f);
        ocerz_st(state + 32, 4, 0x1f80);
        ocerz_st(state + 36, 4, 0xffbf);
        ocerz_st(countp, 4, 131);
        return br_answer(vm, cpu, 0);
    }
    if (flavor != 4) {
        fprintf(stderr, "ocerz: bridge: _thread_get_state takes flavor %u, which has no x86 register mapping here\n",
                flavor);
        exit(OCERZ_BRIDGE_UNIMPL_EXIT);
    }
    if (!state || !countp)
        return br_answer(vm, cpu, KERN_FAILURE);
    uint64_t g[16], rip, rfl;
    if (ocerz_vm_thread_regs(port, g, &rip, &rfl) < 0)
        return br_answer(vm, cpu, KERN_INVALID_ARGUMENT);
    uint32_t want = (uint32_t)ocerz_ld(countp, 4);
    if (want < 42)
        return br_answer(vm, cpu, KERN_INVALID_ARGUMENT);
    uint64_t s[21] = { g[OCERZ_RAX], g[OCERZ_RBX], g[OCERZ_RCX], g[OCERZ_RDX],
                       g[OCERZ_RDI], g[OCERZ_RSI], g[OCERZ_RBP], g[OCERZ_RSP],
                       g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15],
                       rip, rfl | OCERZ_FLAG_FIXED1, 0x2b, 0, 0 };
    for (int k = 0; k < 21; k++)
        ocerz_st(state + 8 * (uint64_t)k, 8, s[k]);
    ocerz_st(countp, 4, 42);
    return br_answer(vm, cpu, 0);
}

static int br_cf_calendar(struct OcerzVM *vm, OcerzCPU *cpu, const char *name, const char *notation, char comp)
{
    static void *_Atomic fns[4];
    static const char *const names[4] = { "CFCalendarComposeAbsoluteTime", "CFCalendarDecomposeAbsoluteTime",
                                          "CFCalendarAddComponents", "CFCalendarGetComponentDifference" };
    int which = 0;
    while (which < 3 && strcmp(names[which], name) != 0)
        which++;
    void *fn = fns[which];
    if (!fn) {
        fn = ocerz_bridge_host_symbol(OCERZ_BRIDGE_COREFOUNDATION, name);
        if (!fn) {
            fprintf(stderr, "ocerz: bridge: _%s has no host symbol\n", name);
            exit(OCERZ_BRIDGE_UNIMPL_EXIT);
        }
        fns[which] = fn;
    }
    OcerzAbiSig named;
    OcerzAbiCall call;
    OcerzAbiVaList va;
    if (ocerz_abi_parse(notation, &named) != OCERZ_OK || ocerz_abi_read_guest(&named, cpu, &call) != OCERZ_OK ||
        call.nx < 1 || ocerz_abi_va_start(&named, cpu, &va) != OCERZ_OK)
        return br_answer(vm, cpu, 0);
    const char *desc = (const char *)(uintptr_t)call.x[call.nx - 1];
    size_t n = desc ? strlen(desc) : 0;
    uint64_t slots[32];
    if (n > sizeof slots / sizeof slots[0]) {
        fprintf(stderr, "ocerz: bridge: _%s was given %zu components, more than ocerz carries\n", name, n);
        exit(OCERZ_BRIDGE_UNIMPL_EXIT);
    }
    for (size_t k = 0; k < n; k++) {
        uint64_t w = 0;
        ocerz_abi_va_arg(&va, cpu, comp, &w);
        slots[k] = comp == 'p' ? (uint64_t)(uintptr_t)(w ? ocerz_g2h(w) : NULL) : (uint64_t)(int64_t)(int32_t)w;
    }
    struct OcerzBridgeFrame outer;
    ocerz_bridge_raise(&outer, OCERZ_BRIDGE_COREFOUNDATION, name, notation, fn);
    ocerz_abi_call_native(fn, call.x, call.v, slots, 8 * (uint64_t)n, NULL, call.rx, call.rv);
    ocerz_bridge_lower(&outer);
    ocerz_abi_write_result(&named, cpu, &call);
    return br_settle(vm, cpu);
}

static int br_cf_calendar_compose(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_cf_calendar(vm, cpu, "CFCalendarComposeAbsoluteTime", "B(ppp)", 'i');
}

static int br_cf_calendar_decompose(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_cf_calendar(vm, cpu, "CFCalendarDecomposeAbsoluteTime", "B(pdp)", 'p');
}

static int br_cf_calendar_add(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_cf_calendar(vm, cpu, "CFCalendarAddComponents", "B(ppLp)", 'i');
}

static int br_cf_calendar_difference(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_cf_calendar(vm, cpu, "CFCalendarGetComponentDifference", "B(pddLp)", 'p');
}

/* sqlite3_config and sqlite3_db_config take the arguments their op names, as
   sqlite3.h lists them: none, integers, 64-bit integers, pointers, or a log
   callback and its context.  Each op's classes are read from the guest in
   order and handed to the host on arm64's stack, where its variadic
   arguments go.  The ops that install a table of functions, the allocator,
   mutex and page-cache methods, are refused by name. */
#define BR_SQLITE "/usr/lib/libsqlite3.dylib"

static const char *br_sqlite_config_args(int op, const char **callback)
{
    *callback = NULL;
    switch (op) {
    case 1: case 2: case 3: case 14: case 15:
        return "";
    case 6: case 7: case 8:
        return "pii";
    case 9: case 17: case 20: case 23: case 26: case 27: case 28:
        return "i";
    case 13:
        return "ii";
    case 16:
        *callback = "v(pip)";
        return "cp";
    case 21:
        *callback = "v(pppi)";
        return "cp";
    case 22:
        return "ll";
    case 24: case 30:
        return "p";
    case 25:
        return "u";
    case 29:
        return "l";
    case 4: case 5: case 10: case 11: case 18: case 19:
        return NULL;
    default:
        return "";
    }
}

static const char *br_sqlite_db_config_args(int op, const char **callback)
{
    *callback = NULL;
    if (op == 1000)
        return "p";
    if (op == 1001)
        return "pii";
    if (op > 1001 && op <= 1023)
        return "ip";
    return "";
}

/* A variadic function whose named argument op_index says what follows it: classes_of gives the classes, c for a
   function that crosses as a native trampoline with the prototype it sets in *callback, or NULL for an op that does
   not cross, which is refused with what refused says. */
static int br_op_variadic(struct OcerzVM *vm, OcerzCPU *cpu, void *_Atomic *cache, const char *lib, const char *name,
                          const char *named_notation, int op_index,
                          const char *(*classes_of)(int, const char **), const char *refused)
{
    void *fn = *cache;
    if (!fn) {
        fn = ocerz_bridge_host_symbol(lib, name);
        if (!fn) {
            fprintf(stderr, "ocerz: bridge: _%s has no host symbol\n", name);
            exit(OCERZ_BRIDGE_UNIMPL_EXIT);
        }
        *cache = fn;
    }
    OcerzAbiSig named;
    OcerzAbiCall call;
    OcerzAbiVaList va;
    if (ocerz_abi_parse(named_notation, &named) != OCERZ_OK || ocerz_abi_read_guest(&named, cpu, &call) != OCERZ_OK ||
        ocerz_abi_va_start(&named, cpu, &va) != OCERZ_OK)
        return br_answer(vm, cpu, 1);
    int op = (int)call.x[op_index];
    const char *callback = NULL;
    const char *classes = classes_of(op, &callback);
    if (!classes) {
        fprintf(stderr, "ocerz: bridge: %s _%s op %d %s, which does not cross\n", lib, name, op, refused);
        exit(OCERZ_BRIDGE_UNIMPL_EXIT);
    }
    uint64_t slots[4] = { 0 };
    int n = 0;
    for (const char *c = classes; *c; c++) {
        uint64_t w = 0;
        ocerz_abi_va_arg(&va, cpu, *c == 'c' ? 'p' : *c, &w);
        if (*c == 'c' && w && ocerz_abi_callback_convert(w, callback, &w) != OCERZ_OK) {
            fprintf(stderr, "ocerz: bridge: _%s op %d could not bind guest function %#llx\n", name, op,
                    (unsigned long long)w);
            exit(OCERZ_BRIDGE_UNIMPL_EXIT);
        }
        if (*c == 'p' || *c == 'c')
            w = (uint64_t)(uintptr_t)(w ? ocerz_g2h(w) : NULL);
        else if (*c == 'i')
            w = (uint64_t)(int64_t)(int32_t)w;
        else if (*c == 'u')
            w = (uint32_t)w;
        slots[n++] = w;
    }
    struct OcerzBridgeFrame outer;
    ocerz_bridge_raise(&outer, lib, name, named_notation, fn);
    ocerz_abi_call_native(fn, call.x, call.v, slots, 8 * (uint64_t)n, NULL, call.rx, call.rv);
    ocerz_bridge_lower(&outer);
    ocerz_abi_write_result(&named, cpu, &call);
    return br_settle(vm, cpu);
}

static int br_sqlite3_config(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic fn;
    return br_op_variadic(vm, cpu, &fn, BR_SQLITE, "sqlite3_config", "i(i)", 0, br_sqlite_config_args,
                          "installs a table of functions");
}

static int br_sqlite3_db_config(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic fn;
    return br_op_variadic(vm, cpu, &fn, BR_SQLITE, "sqlite3_db_config", "i(pi)", 1, br_sqlite_db_config_args,
                          "installs a table of functions");
}

/* libcurl's setters take one argument after the option, and the option's number says its type by the range it is in
   (curl.h, CURLOPTTYPE_*): a long below 10000; an object, string, list or callback-data pointer below 20000; a
   function below 30000; a curl_off_t below 40000; a struct curl_blob pointer below 50000.  A function crosses as a
   native trampoline with the prototype curl.h gives that option's callback; an option whose callback is not listed
   here is refused.  curl_easy_getinfo's one argument is always a pointer to the answer.  Hearts of Iron IV's
   libPDXSDK.dylib sets up its transfers with them. */
#define BR_CURL "/usr/lib/libcurl.4.dylib"

static const char *br_curl_easy_callback(int op)
{
    switch (op) {
    case 20011: case 20012: case 20079: case 20196:  /* WRITE, READ, HEADER, INTERLEAVE: curl_write_callback */
        return "L(pLLp)";
    case 20056: return "i(pdddd)";        /* PROGRESS: curl_progress_callback */
    case 20094: return "i(pipLp)";        /* DEBUG: curl_debug_callback */
    case 20108: return "i(ppp)";          /* SSL_CTX: curl_ssl_ctx_callback */
    case 20130: return "i(pip)";          /* IOCTL: curl_ioctl_callback */
    case 20148: return "i(pii)";          /* SOCKOPT: curl_sockopt_callback */
    case 20163: return "i(pip)";          /* OPENSOCKET: curl_opensocket_callback */
    case 20167: return "i(pli)";          /* SEEK: curl_seek_callback */
    case 20184: return "i(pppip)";        /* SSH_KEY: curl_sshkeycallback */
    case 20198: return "l(ppi)";          /* CHUNK_BGN: curl_chunk_bgn_callback */
    case 20199: return "l(p)";            /* CHUNK_END: curl_chunk_end_callback */
    case 20200: return "i(ppp)";          /* FNMATCH: curl_fnmatch_callback */
    case 20208: return "i(pi)";           /* CLOSESOCKET: curl_closesocket_callback */
    case 20219: return "i(pllll)";        /* XFERINFO: curl_xferinfo_callback */
    case 20272: return "i(ppp)";          /* RESOLVER_START: curl_resolver_start_callback */
    case 20283: return "i(pp)";           /* TRAILER: curl_trailer_callback */
    case 20301: return "i(ppp)";          /* HSTSREAD: curl_hstsread_callback */
    case 20303: return "i(pppp)";         /* HSTSWRITE: curl_hstswrite_callback */
    case 20312: return "i(pppii)";        /* PREREQ: curl_prereq_callback */
    case 20316: return "i(pipL)";         /* SSH_HOSTKEY: curl_sshhostkeycallback */
    default: return NULL;
    }
}

static const char *br_curl_multi_callback(int op)
{
    switch (op) {
    case 20001: return "i(piipp)";        /* SOCKETFUNCTION: curl_socket_callback */
    case 20004: return "i(plp)";          /* TIMERFUNCTION: curl_multi_timer_callback */
    case 20014: return "i(ppLpp)";        /* PUSHFUNCTION: curl_push_callback */
    default: return NULL;
    }
}

static const char *br_curl_by_range(int op, const char **callback, const char *(*callback_of)(int))
{
    *callback = NULL;
    if (op < 0)
        return NULL;
    if (op < 10000 || (op >= 30000 && op < 40000))
        return "l";
    if (op < 20000 || (op >= 40000 && op < 50000))
        return "p";
    if (op < 30000)
        return (*callback = callback_of(op)) ? "c" : NULL;
    return NULL;
}

static const char *br_curl_easy_args(int op, const char **callback)
{
    return br_curl_by_range(op, callback, br_curl_easy_callback);
}

static const char *br_curl_multi_args(int op, const char **callback)
{
    return br_curl_by_range(op, callback, br_curl_multi_callback);
}

static const char *br_curl_getinfo_args(int op, const char **callback)
{
    (void)op;
    *callback = NULL;
    return "p";
}

/* CURLSHOPT_SHARE and _UNSHARE take a curl_lock_data, _LOCKFUNC and _UNLOCKFUNC the lock functions, _USERDATA a
   pointer. */
static const char *br_curl_share_args(int op, const char **callback)
{
    *callback = NULL;
    switch (op) {
    case 1: case 2: return "i";
    case 3: *callback = "v(piip)"; return "c";
    case 4: *callback = "v(pip)"; return "c";
    case 5: return "p";
    default: return NULL;
    }
}

static int br_curl_easy_setopt(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic fn;
    return br_op_variadic(vm, cpu, &fn, BR_CURL, "curl_easy_setopt", "i(pi)", 1, br_curl_easy_args,
                          "is not an option this bridge knows the argument of");
}

static int br_curl_easy_getinfo(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic fn;
    return br_op_variadic(vm, cpu, &fn, BR_CURL, "curl_easy_getinfo", "i(pi)", 1, br_curl_getinfo_args, "");
}

static int br_curl_multi_setopt(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic fn;
    return br_op_variadic(vm, cpu, &fn, BR_CURL, "curl_multi_setopt", "i(pi)", 1, br_curl_multi_args,
                          "is not an option this bridge knows the argument of");
}

static int br_curl_share_setopt(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic fn;
    return br_op_variadic(vm, cpu, &fn, BR_CURL, "curl_share_setopt", "i(pi)", 1, br_curl_share_args,
                          "is not an option this bridge knows the argument of");
}

#define BR_COREGRAPHICS "/System/Library/Frameworks/CoreGraphics.framework/Versions/A/CoreGraphics"

/* A constructor whose callback structure no shape can describe, having no
   version word or arriving where no struct record looks: a copy of the
   guest's structure on this stack, each function word bound to a callback,
   goes to the host in its place, which the constructor copies in turn. */
static int br_struct_cross(struct OcerzVM *vm, OcerzCPU *cpu, const char *lib, void *_Atomic *cache,
                           const char *name, const char *notation, int reg, const char *const *words, int nwords)
{
    void *fn = *cache;
    if (!fn) {
        fn = ocerz_bridge_host_symbol(lib, name);
        if (!fn) {
            fprintf(stderr, "ocerz: bridge: _%s has no host symbol\n", name);
            exit(OCERZ_BRIDGE_UNIMPL_EXIT);
        }
        *cache = fn;
    }
    OcerzAbiSig sig;
    if (ocerz_abi_parse(notation, &sig) != OCERZ_OK) {
        fprintf(stderr, "ocerz: bridge: _%s has a notation ocerz cannot parse\n", name);
        exit(OCERZ_BRIDGE_UNIMPL_EXIT);
    }
    uint64_t copy[8] = { 0 };
    uint64_t at = cpu->gpr[reg];
    if (at) {
        for (int w = 0; w < nwords; w++) {
            uint64_t v = ocerz_ld(at + 8 * (uint64_t)w, 8);
            if (words[w] && v && ocerz_abi_is_guest_code(v) && ocerz_abi_callback_convert(v, words[w], &v) != OCERZ_OK) {
                fprintf(stderr, "ocerz: bridge: _%s could not bind guest function %#llx in word %d of its callbacks\n",
                        name, (unsigned long long)ocerz_ld(at + 8 * (uint64_t)w, 8), w);
                exit(OCERZ_BRIDGE_UNIMPL_EXIT);
            }
            copy[w] = v;
        }
        cpu->gpr[reg] = ocerz_h2g(copy);
    }
    struct OcerzBridgeFrame outer;
    ocerz_bridge_raise(&outer, lib, name, notation, fn);
    int rc = ocerz_abi_perform(&sig, fn, cpu);
    ocerz_bridge_lower(&outer);
    if (rc != OCERZ_STEP_OK)
        return rc;
    return br_settle(vm, cpu);
}

static int br_cg_data_consumer_create(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic fn;
    static const char *const words[2] = { "L(ppL)", "v(p)" };
    return br_struct_cross(vm, cpu, BR_COREGRAPHICS, &fn, "CGDataConsumerCreate", "p(pp)", OCERZ_RSI, words, 2);
}

static int br_cg_pattern_create(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic fn;
    static const char *const words[3] = { NULL, "v(pp)", "v(p)" };
    return br_struct_cross(vm, cpu, BR_COREGRAPHICS, &fn, "CGPatternCreate", "p(p{{dd}{dd}}{dddddd}ddiBp)",
                           OCERZ_RCX, words, 3);
}

#define BR_FOUNDATION "/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation"

/* NSCreateMapTable and NSCreateHashTable take their callback structures by
   value, which System V passes in memory above the return address and Apple's
   arm64 as a pointer to a copy, so the C compiler makes the host's call from
   copies of the guest's words, each guest function bound to a callback as
   br_struct_cross binds one.  A word that is host code already, read out of
   Foundation's NSObjectMapKeyCallBacks and the like, goes as it is, and so does
   a map key's notAKeyMarker, which is data.  VLC's interface creates its
   tables this way. */
typedef struct { uint64_t w[6]; } BrMapKeyCallBacks;
typedef struct { uint64_t w[3]; } BrMapValueCallBacks;
typedef struct { uint64_t w[5]; } BrHashCallBacks;

static void br_ns_table_words(const char *name, uint64_t at, const char *const *words, int n, uint64_t *out)
{
    for (int w = 0; w < n; w++) {
        uint64_t v = ocerz_ld(at + 8 * (uint64_t)w, 8);
        if (words[w] && v && ocerz_abi_is_guest_code(v) && ocerz_abi_callback_convert(v, words[w], &v) != OCERZ_OK) {
            fprintf(stderr, "ocerz: bridge: _%s could not bind guest function %#llx in word %d of its callbacks\n",
                    name, (unsigned long long)ocerz_ld(at + 8 * (uint64_t)w, 8), w);
            exit(OCERZ_BRIDGE_UNIMPL_EXIT);
        }
        out[w] = v;
    }
}

static void *br_foundation_fn(void *_Atomic *cache, const char *name)
{
    void *fn = *cache;
    if (!fn) {
        fn = ocerz_bridge_host_symbol(BR_FOUNDATION, name);
        if (!fn) {
            fprintf(stderr, "ocerz: bridge: _%s has no host symbol\n", name);
            exit(OCERZ_BRIDGE_UNIMPL_EXIT);
        }
        *cache = fn;
    }
    return fn;
}

static const char *const br_map_key_words[6] = { "L(pp)", "b(ppp)", "v(pp)", "v(pp)", "p(pp)", NULL };
static const char *const br_map_value_words[3] = { "v(pp)", "v(pp)", "p(pp)" };
static const char *const br_hash_words[5] = { "L(pp)", "b(ppp)", "v(pp)", "v(pp)", "p(pp)" };

static int br_ns_create_map_table_at(struct OcerzVM *vm, OcerzCPU *cpu, int zoned)
{
    static void *_Atomic fns[2];
    const char *name = zoned ? "NSCreateMapTableWithZone" : "NSCreateMapTable";
    void *fn = br_foundation_fn(&fns[zoned], name);
    BrMapKeyCallBacks k;
    BrMapValueCallBacks v;
    uint64_t sp = cpu->gpr[OCERZ_RSP];
    br_ns_table_words(name, sp + 8, br_map_key_words, 6, k.w);
    br_ns_table_words(name, sp + 8 + sizeof k, br_map_value_words, 3, v.w);
    uint64_t capacity = cpu->gpr[OCERZ_RDI], zone = cpu->gpr[OCERZ_RSI];
    struct OcerzBridgeFrame outer;
    ocerz_bridge_raise(&outer, BR_FOUNDATION, name, "p({LbvvpP}{vvp}Lp)", fn);
    void *t = zoned ? ((void *(*)(BrMapKeyCallBacks, BrMapValueCallBacks, uint64_t, void *))fn)(
                          k, v, capacity, zone ? ocerz_g2h(zone) : NULL)
                    : ((void *(*)(BrMapKeyCallBacks, BrMapValueCallBacks, uint64_t))fn)(k, v, capacity);
    ocerz_bridge_lower(&outer);
    return br_answer(vm, cpu, t ? ocerz_h2g(t) : 0);
}

static int br_ns_create_hash_table_at(struct OcerzVM *vm, OcerzCPU *cpu, int zoned)
{
    static void *_Atomic fns[2];
    const char *name = zoned ? "NSCreateHashTableWithZone" : "NSCreateHashTable";
    void *fn = br_foundation_fn(&fns[zoned], name);
    BrHashCallBacks c;
    br_ns_table_words(name, cpu->gpr[OCERZ_RSP] + 8, br_hash_words, 5, c.w);
    uint64_t capacity = cpu->gpr[OCERZ_RDI], zone = cpu->gpr[OCERZ_RSI];
    struct OcerzBridgeFrame outer;
    ocerz_bridge_raise(&outer, BR_FOUNDATION, name, "p({Lbvvp}Lp)", fn);
    void *t = zoned ? ((void *(*)(BrHashCallBacks, uint64_t, void *))fn)(c, capacity, zone ? ocerz_g2h(zone) : NULL)
                    : ((void *(*)(BrHashCallBacks, uint64_t))fn)(c, capacity);
    ocerz_bridge_lower(&outer);
    return br_answer(vm, cpu, t ? ocerz_h2g(t) : 0);
}

static int br_ns_create_map_table(struct OcerzVM *vm, OcerzCPU *cpu) { return br_ns_create_map_table_at(vm, cpu, 0); }
static int br_ns_create_map_table_with_zone(struct OcerzVM *vm, OcerzCPU *cpu) { return br_ns_create_map_table_at(vm, cpu, 1); }
static int br_ns_create_hash_table(struct OcerzVM *vm, OcerzCPU *cpu) { return br_ns_create_hash_table_at(vm, cpu, 0); }
static int br_ns_create_hash_table_with_zone(struct OcerzVM *vm, OcerzCPU *cpu) { return br_ns_create_hash_table_at(vm, cpu, 1); }

/* CoreMedia's CMBlockBufferCustomBlockSource is under pack(4) on both
   architectures: a 32-bit version, then AllocateBlock at offset 4 and
   FreeBlock at 12, so its function pointers are at no word boundary a shape
   names.  The copy keeps that layout and binds the two by offset. */
#define BR_COREMEDIA "/System/Library/Frameworks/CoreMedia.framework/Versions/A/CoreMedia"
#define BR_BLOCK_SOURCE_BYTES 28

static int br_block_source_cross(struct OcerzVM *vm, OcerzCPU *cpu, void *_Atomic *cache, const char *name,
                                 const char *notation, int reg)
{
    void *fn = *cache;
    if (!fn) {
        fn = ocerz_bridge_host_symbol(BR_COREMEDIA, name);
        if (!fn) {
            fprintf(stderr, "ocerz: bridge: _%s has no host symbol\n", name);
            exit(OCERZ_BRIDGE_UNIMPL_EXIT);
        }
        *cache = fn;
    }
    OcerzAbiSig sig;
    if (ocerz_abi_parse(notation, &sig) != OCERZ_OK) {
        fprintf(stderr, "ocerz: bridge: _%s has a notation ocerz cannot parse\n", name);
        exit(OCERZ_BRIDGE_UNIMPL_EXIT);
    }
    static const struct {
        unsigned at;
        const char *notation;
    } fields[2] = { { 4, "p(pL)" }, { 12, "v(ppL)" } };
    uint8_t copy[BR_BLOCK_SOURCE_BYTES + 4];
    uint64_t at = cpu->gpr[reg];
    if (at) {
        memcpy(copy, ocerz_g2h(at), BR_BLOCK_SOURCE_BYTES);
        for (int k = 0; k < 2; k++) {
            uint64_t v;
            memcpy(&v, copy + fields[k].at, sizeof v);
            if (v && ocerz_abi_is_guest_code(v) && ocerz_abi_callback_convert(v, fields[k].notation, &v) != OCERZ_OK) {
                fprintf(stderr, "ocerz: bridge: _%s could not bind a guest function of its custom block source\n",
                        name);
                exit(OCERZ_BRIDGE_UNIMPL_EXIT);
            }
            memcpy(copy + fields[k].at, &v, sizeof v);
        }
        cpu->gpr[reg] = ocerz_h2g(copy);
    }
    struct OcerzBridgeFrame outer;
    ocerz_bridge_raise(&outer, BR_COREMEDIA, name, notation, fn);
    int rc = ocerz_abi_perform(&sig, fn, cpu);
    ocerz_bridge_lower(&outer);
    if (rc != OCERZ_STEP_OK)
        return rc;
    return br_settle(vm, cpu);
}

static int br_cm_block_buffer_create_with_memory_block(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic fn;
    return br_block_source_cross(vm, cpu, &fn, "CMBlockBufferCreateWithMemoryBlock", "i(ppLppLLup)", OCERZ_R8);
}

static int br_cm_block_buffer_append_memory_block(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic fn;
    return br_block_source_cross(vm, cpu, &fn, "CMBlockBufferAppendMemoryBlock", "i(ppLppLLu)", OCERZ_R8);
}

static int br_cm_block_buffer_create_contiguous(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic fn;
    return br_block_source_cross(vm, cpu, &fn, "CMBlockBufferCreateContiguous", "i(ppppLLup)", OCERZ_RCX);
}

#define BR_AUDIO_TOOLBOX "/System/Library/Frameworks/AudioToolbox.framework/Versions/A/AudioToolbox"
#define BR_AU_SET_RENDER_CALLBACK 23
#define BR_AU_HOST_CALLBACKS 27
#define BR_AU_MIDI_OUTPUT_CALLBACK 48
#define BR_AU_INPUT_SAMPLES_IN_OUTPUT 49
#define BR_AU_SET_INPUT_CALLBACK 2005

#define BR_AU_INSTANCE_SLOTS 128
typedef struct {
    int used;
    void *instance;
    void *self;
    uint64_t sequence;
} BrAuInstance;
static BrAuInstance br_au_instances[BR_AU_INSTANCE_SLOTS];
static uint64_t br_au_instance_sequence;
static pthread_mutex_t br_au_lock = PTHREAD_MUTEX_INITIALIZER;

static void br_au_instance_add_locked(void *host, void *self)
{
    if (!host)
        return;
    int free_slot = -1;
    for (int i = 0; i < BR_AU_INSTANCE_SLOTS; i++) {
        if (br_au_instances[i].used && br_au_instances[i].instance == host) {
            br_au_instances[i].self = self;
            br_au_instances[i].sequence = ++br_au_instance_sequence;
            return;
        }
        if (!br_au_instances[i].used && free_slot < 0)
            free_slot = i;
    }
    if (free_slot >= 0) {
        br_au_instances[free_slot].used = 1;
        br_au_instances[free_slot].instance = host;
        br_au_instances[free_slot].self = self;
        br_au_instances[free_slot].sequence = ++br_au_instance_sequence;
    }
}

static void br_au_instance_remove_locked(void *host)
{
    for (int i = 0; i < BR_AU_INSTANCE_SLOTS; i++)
        if (br_au_instances[i].used && br_au_instances[i].instance == host) {
            br_au_instances[i].used = 0;
            br_au_instances[i].instance = NULL;
            br_au_instances[i].self = NULL;
            br_au_instances[i].sequence = 0;
        }
}

static void br_au_instance_remove_latest_locked(void *self)
{
    int latest = -1;
    for (int i = 0; i < BR_AU_INSTANCE_SLOTS; i++)
        if (br_au_instances[i].used && br_au_instances[i].self == self &&
            (latest < 0 || br_au_instances[i].sequence > br_au_instances[latest].sequence))
            latest = i;
    if (latest >= 0) {
        br_au_instances[latest].used = 0;
        br_au_instances[latest].instance = NULL;
        br_au_instances[latest].self = NULL;
        br_au_instances[latest].sequence = 0;
    }
}

static int br_au_instance_is_guest(void *host)
{
    int found = 0;
    if (host) {
        pthread_mutex_lock(&br_au_lock);
        for (int i = 0; i < BR_AU_INSTANCE_SLOTS; i++)
            if (br_au_instances[i].used && br_au_instances[i].instance == host) {
                found = 1;
                break;
            }
        pthread_mutex_unlock(&br_au_lock);
    }
    return found;
}

/* AudioUnitSetProperty takes its value as bytes, and for two properties the
   bytes are an AURenderCallbackStruct, the function an output unit's I/O
   thread calls for every buffer and its refCon.  Passed as they came,
   CoreAudio called Wine's winecoreaudio.so render callback as arm64 code; the
   function goes through the callback bank under the AURenderCallback
   signature, and the unit gets a copy of the structure holding the slot.  The
   properties whose bytes hold other callbacks are refused. */
static int br_audio_unit_set_property(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic fn;
    void *f = atomic_load(&fn);
    if (!f) {
        f = ocerz_bridge_host_symbol(BR_AUDIO_TOOLBOX, "AudioUnitSetProperty");
        if (!f) {
            fprintf(stderr, "ocerz: bridge: _AudioUnitSetProperty has no host symbol\n");
            exit(OCERZ_BRIDGE_UNIMPL_EXIT);
        }
        atomic_store(&fn, f);
    }
    uint64_t unit = cpu->gpr[OCERZ_RDI], data = cpu->gpr[OCERZ_R8];
    uint32_t id = (uint32_t)cpu->gpr[OCERZ_RSI], scope = (uint32_t)cpu->gpr[OCERZ_RDX];
    uint32_t element = (uint32_t)cpu->gpr[OCERZ_RCX], size = (uint32_t)cpu->gpr[OCERZ_R9];
    void *host_unit = unit ? ocerz_g2h(unit) : NULL;
    const void *bytes = data ? ocerz_g2h(data) : NULL;
    struct { uint64_t proc, refcon; } cb;
    if ((id == BR_AU_SET_RENDER_CALLBACK || id == BR_AU_SET_INPUT_CALLBACK) && data && size >= sizeof cb &&
        !br_au_instance_is_guest(host_unit)) {
        uint64_t proc;
        if (ocerz_abi_callback_convert(ocerz_ld(data, 8), "i(pppuup)", &proc) != OCERZ_OK) {
            fprintf(stderr, "ocerz: bridge: _AudioUnitSetProperty: no callback slot is left for property %u\n", id);
            exit(OCERZ_BRIDGE_UNIMPL_EXIT);
        }
        cb.proc = proc ? (uint64_t)(uintptr_t)ocerz_g2h(proc) : 0;
        cb.refcon = ocerz_ld(data + 8, 8);
        bytes = &cb;
    } else if (id == BR_AU_HOST_CALLBACKS || id == BR_AU_MIDI_OUTPUT_CALLBACK || id == BR_AU_INPUT_SAMPLES_IN_OUTPUT) {
        fprintf(stderr, "ocerz: bridge: _AudioUnitSetProperty: property %u holds callbacks ocerz does not convert\n",
                id);
        exit(OCERZ_BRIDGE_UNIMPL_EXIT);
    }
    struct OcerzBridgeFrame outer;
    ocerz_bridge_raise(&outer, BR_AUDIO_TOOLBOX, "_AudioUnitSetProperty", "i(puuupu)", f);
    int32_t st = ((int32_t (*)(void *, uint32_t, uint32_t, uint32_t, const void *, uint32_t))f)(
        unit ? ocerz_g2h(unit) : NULL, id, scope, element, bytes, size);
    ocerz_bridge_lower(&outer);
    return br_answer(vm, cpu, (uint64_t)(int64_t)st);
}

#define BR_AU_COMPONENT_SLOTS 32
#define BR_AU_INTERFACE_SLOTS 64

typedef struct {
    int used;
    uint32_t desc[5];
    void *factory;
} BrAuComponent;

typedef struct {
    int used;
    int converted;
    int component;
    int instances;
    int pending;                  /* handed out by the factory and not yet opened */
    void *self;
    void *open;
    void *close;
    void *lookup;
    uint64_t guest_open;
    uint64_t guest_close;
    uint64_t guest_lookup;
} BrAuInterface;

static BrAuComponent br_au_components[BR_AU_COMPONENT_SLOTS];
static BrAuInterface br_au_interfaces[BR_AU_INTERFACE_SLOTS];

static void *br_au_callback(uint64_t guest_fn, const char *notation)
{
    if (!guest_fn)
        return NULL;
    uint64_t slot = 0;
    if (ocerz_abi_callback_convert(guest_fn, notation, &slot) != OCERZ_OK || !slot) {
        fprintf(stderr, "ocerz: bridge: AudioComponentRegister: no callback slot is left for %s\n", notation);
        return NULL;
    }
    return ocerz_g2h(slot);
}

static const char *br_au_method_sig(int selector)
{
    switch (selector) {
    case 1: return "i(p)";
    case 2: return "i(p)";
    case 3: return "i(puuupp)";
    case 4: return "i(puuupp)";
    case 5: return "i(puuupu)";
    case 6: return "i(puuup)";
    case 7: return "i(puuufu)";
    case 9: return "i(puu)";
    case 14: return "i(pppuup)";
    case 20: return "i(pppup)";
    default: return NULL;
    }
}

static void *br_au_iface_lookup_call(int index, int16_t selector)
{
    void *lookup = NULL;
    pthread_mutex_lock(&br_au_lock);
    if (index >= 0 && index < BR_AU_INTERFACE_SLOTS && br_au_interfaces[index].used)
        lookup = br_au_interfaces[index].lookup;
    pthread_mutex_unlock(&br_au_lock);
    if (!lookup)
        return NULL;
    void *returned = ((void *(*)(int16_t))lookup)(selector);
    uint64_t guest_fn = returned ? ocerz_h2g(returned) : 0;
    if (!guest_fn)
        return NULL;
    const char *sig = br_au_method_sig(selector);
    return sig ? br_au_callback(guest_fn, sig) : NULL;
}

#define BR_AU_IFACE_LOOKUP_FN(n) \
    static void *br_au_iface_lookup_##n(int16_t selector) { return br_au_iface_lookup_call(n, selector); }
BR_AU_IFACE_LOOKUP_FN(0) BR_AU_IFACE_LOOKUP_FN(1) BR_AU_IFACE_LOOKUP_FN(2) BR_AU_IFACE_LOOKUP_FN(3)
BR_AU_IFACE_LOOKUP_FN(4) BR_AU_IFACE_LOOKUP_FN(5) BR_AU_IFACE_LOOKUP_FN(6) BR_AU_IFACE_LOOKUP_FN(7)
BR_AU_IFACE_LOOKUP_FN(8) BR_AU_IFACE_LOOKUP_FN(9) BR_AU_IFACE_LOOKUP_FN(10) BR_AU_IFACE_LOOKUP_FN(11)
BR_AU_IFACE_LOOKUP_FN(12) BR_AU_IFACE_LOOKUP_FN(13) BR_AU_IFACE_LOOKUP_FN(14) BR_AU_IFACE_LOOKUP_FN(15)
BR_AU_IFACE_LOOKUP_FN(16) BR_AU_IFACE_LOOKUP_FN(17) BR_AU_IFACE_LOOKUP_FN(18) BR_AU_IFACE_LOOKUP_FN(19)
BR_AU_IFACE_LOOKUP_FN(20) BR_AU_IFACE_LOOKUP_FN(21) BR_AU_IFACE_LOOKUP_FN(22) BR_AU_IFACE_LOOKUP_FN(23)
BR_AU_IFACE_LOOKUP_FN(24) BR_AU_IFACE_LOOKUP_FN(25) BR_AU_IFACE_LOOKUP_FN(26) BR_AU_IFACE_LOOKUP_FN(27)
BR_AU_IFACE_LOOKUP_FN(28) BR_AU_IFACE_LOOKUP_FN(29) BR_AU_IFACE_LOOKUP_FN(30) BR_AU_IFACE_LOOKUP_FN(31)
BR_AU_IFACE_LOOKUP_FN(32) BR_AU_IFACE_LOOKUP_FN(33) BR_AU_IFACE_LOOKUP_FN(34) BR_AU_IFACE_LOOKUP_FN(35)
BR_AU_IFACE_LOOKUP_FN(36) BR_AU_IFACE_LOOKUP_FN(37) BR_AU_IFACE_LOOKUP_FN(38) BR_AU_IFACE_LOOKUP_FN(39)
BR_AU_IFACE_LOOKUP_FN(40) BR_AU_IFACE_LOOKUP_FN(41) BR_AU_IFACE_LOOKUP_FN(42) BR_AU_IFACE_LOOKUP_FN(43)
BR_AU_IFACE_LOOKUP_FN(44) BR_AU_IFACE_LOOKUP_FN(45) BR_AU_IFACE_LOOKUP_FN(46) BR_AU_IFACE_LOOKUP_FN(47)
BR_AU_IFACE_LOOKUP_FN(48) BR_AU_IFACE_LOOKUP_FN(49) BR_AU_IFACE_LOOKUP_FN(50) BR_AU_IFACE_LOOKUP_FN(51)
BR_AU_IFACE_LOOKUP_FN(52) BR_AU_IFACE_LOOKUP_FN(53) BR_AU_IFACE_LOOKUP_FN(54) BR_AU_IFACE_LOOKUP_FN(55)
BR_AU_IFACE_LOOKUP_FN(56) BR_AU_IFACE_LOOKUP_FN(57) BR_AU_IFACE_LOOKUP_FN(58) BR_AU_IFACE_LOOKUP_FN(59)
BR_AU_IFACE_LOOKUP_FN(60) BR_AU_IFACE_LOOKUP_FN(61) BR_AU_IFACE_LOOKUP_FN(62) BR_AU_IFACE_LOOKUP_FN(63)

static void *(*const br_au_iface_lookups[BR_AU_INTERFACE_SLOTS])(int16_t) = {
    br_au_iface_lookup_0, br_au_iface_lookup_1, br_au_iface_lookup_2, br_au_iface_lookup_3,
    br_au_iface_lookup_4, br_au_iface_lookup_5, br_au_iface_lookup_6, br_au_iface_lookup_7,
    br_au_iface_lookup_8, br_au_iface_lookup_9, br_au_iface_lookup_10, br_au_iface_lookup_11,
    br_au_iface_lookup_12, br_au_iface_lookup_13, br_au_iface_lookup_14, br_au_iface_lookup_15,
    br_au_iface_lookup_16, br_au_iface_lookup_17, br_au_iface_lookup_18, br_au_iface_lookup_19,
    br_au_iface_lookup_20, br_au_iface_lookup_21, br_au_iface_lookup_22, br_au_iface_lookup_23,
    br_au_iface_lookup_24, br_au_iface_lookup_25, br_au_iface_lookup_26, br_au_iface_lookup_27,
    br_au_iface_lookup_28, br_au_iface_lookup_29, br_au_iface_lookup_30, br_au_iface_lookup_31,
    br_au_iface_lookup_32, br_au_iface_lookup_33, br_au_iface_lookup_34, br_au_iface_lookup_35,
    br_au_iface_lookup_36, br_au_iface_lookup_37, br_au_iface_lookup_38, br_au_iface_lookup_39,
    br_au_iface_lookup_40, br_au_iface_lookup_41, br_au_iface_lookup_42, br_au_iface_lookup_43,
    br_au_iface_lookup_44, br_au_iface_lookup_45, br_au_iface_lookup_46, br_au_iface_lookup_47,
    br_au_iface_lookup_48, br_au_iface_lookup_49, br_au_iface_lookup_50, br_au_iface_lookup_51,
    br_au_iface_lookup_52, br_au_iface_lookup_53, br_au_iface_lookup_54, br_au_iface_lookup_55,
    br_au_iface_lookup_56, br_au_iface_lookup_57, br_au_iface_lookup_58, br_au_iface_lookup_59,
    br_au_iface_lookup_60, br_au_iface_lookup_61, br_au_iface_lookup_62, br_au_iface_lookup_63,
};

/*
 * The life of an interface slot.  The factory hands the plugin's interface to the host with its three functions
 * replaced by native ones, and the slot keeps the plugin's own beside the callbacks made from them.  Two kinds of
 * plugin exist: one keeps a single interface for every instance, another allocates one per instance and frees it
 * in Close, which is what Apple's own AUPlugInDispatch does.  So:
 * - a slot is released, and the plugin's functions put back, when its last instance closes, BEFORE the plugin's
 *   Close runs: afterwards the memory may no longer be the interface.  Writing them back after it corrupted the
 *   heap of a plugin of the second kind.
 * - an interface the factory has returned and the host has not opened yet counts as pending, and a slot with one
 *   pending is not released: the host is about to call the native functions in it.
 * - a slot is found again by address, and an address can come back as another interface, after an Open that
 *   failed (nothing closes that one) or a free and a malloc.  The slot is the same interface only while the three
 *   words still hold the native functions this slot put there; otherwise it is taken as new, where it used to
 *   keep the first interface's callbacks for the second.
 * - when every slot is taken, one with no instance and nothing pending is given up without a write to memory
 *   that may be gone.
 */
static int32_t br_au_open(void *self, void *instance)
{
    void *open = NULL;
    int slot = -1;
    pthread_mutex_lock(&br_au_lock);
    for (int i = 0; i < BR_AU_INTERFACE_SLOTS; i++)
        if (br_au_interfaces[i].used && br_au_interfaces[i].self == self) {
            slot = i;
            open = br_au_interfaces[i].open;
            break;
        }
    if (slot >= 0 && br_au_interfaces[slot].pending > 0)
        br_au_interfaces[slot].pending--;
    if (open) {
        br_au_interfaces[slot].instances++;
        br_au_instance_add_locked(instance, self);
    }
    pthread_mutex_unlock(&br_au_lock);
    if (!open)
        return -1;
    int32_t st = ((int32_t (*)(void *, void *))open)(self, instance);
    if (st) {
        pthread_mutex_lock(&br_au_lock);
        br_au_instance_remove_locked(instance);
        if (slot >= 0 && br_au_interfaces[slot].used && br_au_interfaces[slot].self == self &&
            br_au_interfaces[slot].instances > 0)
            br_au_interfaces[slot].instances--;
        pthread_mutex_unlock(&br_au_lock);
    }
    return st;
}

static int32_t br_au_close(void *self);
/* The words of an interface still hold what this slot wrote there. */
static int br_au_interface_ours_locked(int slot, const void *interface)
{
    const uint64_t *words = interface;
    return words[0] == (uint64_t)(uintptr_t)br_au_open && words[1] == (uint64_t)(uintptr_t)br_au_close &&
           words[2] == (uint64_t)(uintptr_t)br_au_iface_lookups[slot];
}

/* Only while the interface is known to be alive: the plugin's own functions go back into it. */
static void br_au_interface_release_locked(int slot)
{
    BrAuInterface *iface = &br_au_interfaces[slot];
    if (iface->self && br_au_interface_ours_locked(slot, iface->self)) {
        uint64_t *words = (uint64_t *)iface->self;
        words[0] = iface->guest_open;
        words[1] = iface->guest_close;
        words[2] = iface->guest_lookup;
    }
    memset(iface, 0, sizeof *iface);
}

static int32_t br_au_close(void *self)
{
    void *close = NULL;
    pthread_mutex_lock(&br_au_lock);
    for (int i = 0; i < BR_AU_INTERFACE_SLOTS; i++)
        if (br_au_interfaces[i].used && br_au_interfaces[i].self == self) {
            BrAuInterface *iface = &br_au_interfaces[i];
            close = iface->close;
            br_au_instance_remove_latest_locked(self);
            if (iface->instances > 0)
                iface->instances--;
            if (iface->instances == 0 && iface->pending == 0)
                br_au_interface_release_locked(i);
            break;
        }
    pthread_mutex_unlock(&br_au_lock);
    return close ? ((int32_t (*)(void *))close)(self) : -1;
}

static void *br_au_factory(const void *desc)
{
    const uint32_t *wanted = desc;
    int index = -1;
    void *factory = NULL;
    pthread_mutex_lock(&br_au_lock);
    /* The description is the host's own, which is not always the one registered: AudioToolbox drops the
       IsV3AudioUnit and CanLoadInProcess flags from it.  The record holds the host's once the registration has
       returned; until then, and for whatever else the host may change, type, subtype and manufacturer decide. */
    for (int i = 0; i < BR_AU_COMPONENT_SLOTS; i++) {
        BrAuComponent *component = &br_au_components[i];
        if (component->used && memcmp(component->desc, wanted, sizeof component->desc) == 0) {
            index = i;
            factory = component->factory;
            break;
        }
    }
    for (int i = 0; index < 0 && i < BR_AU_COMPONENT_SLOTS; i++) {
        BrAuComponent *component = &br_au_components[i];
        if (component->used && memcmp(component->desc, wanted, 3 * sizeof component->desc[0]) == 0) {
            index = i;
            factory = component->factory;
        }
    }
    pthread_mutex_unlock(&br_au_lock);
    if (index < 0 || !factory)
        return NULL;
    void *interface = ((void *(*)(const void *))factory)(desc);
    if (!interface)
        return NULL;
    pthread_mutex_lock(&br_au_lock);
    int slot = -1;
    for (int i = 0; i < BR_AU_INTERFACE_SLOTS; i++)
        if (br_au_interfaces[i].used && br_au_interfaces[i].self == interface) {
            slot = i;
            break;
        }
    if (slot >= 0 && !br_au_interface_ours_locked(slot, interface))
        memset(&br_au_interfaces[slot], 0, sizeof br_au_interfaces[slot]);   /* another interface at that address */
    for (int i = 0; slot < 0 && i < BR_AU_INTERFACE_SLOTS; i++)
        if (!br_au_interfaces[i].used)
            slot = i;
    for (int i = 0; slot < 0 && i < BR_AU_INTERFACE_SLOTS; i++)
        if (br_au_interfaces[i].instances == 0 && br_au_interfaces[i].pending == 0) {
            memset(&br_au_interfaces[i], 0, sizeof br_au_interfaces[i]);
            slot = i;
        }
    if (slot < 0) {
        pthread_mutex_unlock(&br_au_lock);
        fprintf(stderr, "ocerz: bridge: AudioComponentRegister: no plugin interface slot is left\n");
        return NULL;
    }
    BrAuInterface *iface = &br_au_interfaces[slot];
    uint64_t *words = interface;
    if (!iface->converted) {
        if (words[0] == (uint64_t)(uintptr_t)br_au_open) {
            /* native functions and no slot that knows whose: its slot was given up while it was still alive */
            pthread_mutex_unlock(&br_au_lock);
            fprintf(stderr, "ocerz: bridge: AudioComponentRegister: a plugin interface outlived its slot\n");
            return NULL;
        }
        iface->guest_open = words[0];
        iface->guest_close = words[1];
        iface->guest_lookup = words[2];
        iface->open = br_au_callback(words[0], "i(pp)");
        iface->close = br_au_callback(words[1], "i(p)");
        iface->lookup = br_au_callback(words[2], "p(h)");
        iface->converted = 1;
    }
    iface->used = 1;
    iface->component = index;
    iface->self = interface;
    iface->pending++;
    words[0] = (uint64_t)(uintptr_t)br_au_open;
    words[1] = (uint64_t)(uintptr_t)br_au_close;
    words[2] = (uint64_t)(uintptr_t)br_au_iface_lookups[slot];
    pthread_mutex_unlock(&br_au_lock);
    return interface;
}

static int br_audio_component_register(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic fn;
    void *f = atomic_load(&fn);
    if (!f) {
        f = ocerz_bridge_host_symbol(BR_AUDIO_TOOLBOX, "AudioComponentRegister");
        if (!f) {
            fprintf(stderr, "ocerz: bridge: _AudioComponentRegister has no host symbol\n");
            exit(OCERZ_BRIDGE_UNIMPL_EXIT);
        }
        atomic_store(&fn, f);
    }
    uint64_t guest_desc = cpu->gpr[OCERZ_RDI], guest_name = cpu->gpr[OCERZ_RSI];
    uint32_t version = (uint32_t)cpu->gpr[OCERZ_RDX];
    uint64_t guest_factory = cpu->gpr[OCERZ_RCX];
    uint32_t desc[5];
    if (!guest_desc)
        return br_answer(vm, cpu, 0);
    memcpy(desc, ocerz_g2h(guest_desc), sizeof desc);
    BrAuComponent *component = NULL;
    uint64_t slot = 0;
    pthread_mutex_lock(&br_au_lock);
    for (int i = 0; i < BR_AU_COMPONENT_SLOTS; i++)
        if (!br_au_components[i].used) {
            component = &br_au_components[i];
            break;
        }
    if (component && guest_factory && ocerz_abi_is_guest_code(guest_factory) &&
        ocerz_abi_callback_convert(guest_factory, "p(p)", &slot) == OCERZ_OK && slot) {
        memcpy(component->desc, desc, sizeof component->desc);
        component->used = 1;
        component->factory = ocerz_g2h(slot);
    } else {
        component = NULL;
    }
    pthread_mutex_unlock(&br_au_lock);
    if (!component) {
        fprintf(stderr, "ocerz: bridge: _AudioComponentRegister: no guest component slot or factory is left\n");
        return br_answer(vm, cpu, 0);
    }
    void *name = guest_name ? ocerz_g2h(guest_name) : NULL;
    struct OcerzBridgeFrame outer;
    ocerz_bridge_raise(&outer, BR_AUDIO_TOOLBOX, "_AudioComponentRegister", "p(pPup)", f);
    void *registered = ((void *(*)(const void *, void *, uint32_t, void *))f)(
        desc, name, version, br_au_factory);
    uint32_t hosts[5];
    int32_t (*describe)(void *, void *) =
        registered ? ocerz_bridge_host_symbol(BR_AUDIO_TOOLBOX, "AudioComponentGetDescription") : NULL;
    int described = describe && describe(registered, hosts) == 0;
    ocerz_bridge_lower(&outer);
    pthread_mutex_lock(&br_au_lock);
    if (!registered) {
        component->used = 0;
        component->factory = NULL;
    } else if (described) {
        memcpy(component->desc, hosts, sizeof component->desc);   /* what the factory will be asked for */
    }
    pthread_mutex_unlock(&br_au_lock);
    return br_answer(vm, cpu, registered ? ocerz_h2g(registered) : 0);
}

static int br_vt_decompression_session_create(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic fn;
    static const char *const words[2] = { "v(ppiup{liul}{liul})", NULL };
    return br_struct_cross(vm, cpu, "/System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolbox", &fn,
                           "VTDecompressionSessionCreate", "i(pppppp)", OCERZ_R8, words, 2);
}

#define BR_SECURITY "/System/Library/Frameworks/Security.framework/Versions/A/Security"

static void *br_security_symbol(const char *name)
{
    void *fn = ocerz_bridge_host_symbol(BR_SECURITY, name);
    if (!fn) {
        fprintf(stderr, "ocerz: bridge: _%s has no host symbol\n", name);
        exit(OCERZ_BRIDGE_UNIMPL_EXIT);
    }
    return fn;
}

static int br_ssl_ciphers_out(struct OcerzVM *vm, OcerzCPU *cpu, const char *name)
{
    int32_t (*fn)(void *, uint16_t *, size_t *) = (int32_t (*)(void *, uint16_t *, size_t *))br_security_symbol(name);
    uint64_t ctx = cpu->gpr[OCERZ_RDI], ciphers = cpu->gpr[OCERZ_RSI], nump = cpu->gpr[OCERZ_RDX];
    size_t cap = nump ? (size_t)ocerz_ld(nump, 8) : 0, n = cap;
    uint16_t *buf = ciphers && cap ? calloc(cap, sizeof *buf) : NULL;
    if (ciphers && cap && !buf)
        return br_answer(vm, cpu, (uint64_t)(int64_t)-108);
    struct OcerzBridgeFrame outer;
    ocerz_bridge_raise(&outer, BR_SECURITY, name, "i(ppp)", (const void *)fn);
    int32_t st = fn(ctx ? ocerz_g2h(ctx) : NULL, ciphers ? buf : NULL, nump ? &n : NULL);
    ocerz_bridge_lower(&outer);
    for (size_t k = 0; buf && k < n && k < cap; k++)
        ocerz_st(ciphers + 4 * (uint64_t)k, 4, buf[k]);
    if (nump)
        ocerz_st(nump, 8, n);
    free(buf);
    return br_answer(vm, cpu, (uint64_t)(int64_t)st);
}

static int br_ssl_get_supported_ciphers(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_ssl_ciphers_out(vm, cpu, "SSLGetSupportedCiphers");
}

static int br_ssl_get_enabled_ciphers(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_ssl_ciphers_out(vm, cpu, "SSLGetEnabledCiphers");
}

static int br_ssl_set_enabled_ciphers(struct OcerzVM *vm, OcerzCPU *cpu)
{
    int32_t (*fn)(void *, const uint16_t *, size_t) =
        (int32_t (*)(void *, const uint16_t *, size_t))br_security_symbol("SSLSetEnabledCiphers");
    uint64_t ctx = cpu->gpr[OCERZ_RDI], ciphers = cpu->gpr[OCERZ_RSI];
    size_t n = (size_t)cpu->gpr[OCERZ_RDX];
    uint16_t *buf = ciphers && n ? calloc(n, sizeof *buf) : NULL;
    if (ciphers && n && !buf)
        return br_answer(vm, cpu, (uint64_t)(int64_t)-108);
    for (size_t k = 0; buf && k < n; k++)
        buf[k] = (uint16_t)ocerz_ld(ciphers + 4 * (uint64_t)k, 4);
    struct OcerzBridgeFrame outer;
    ocerz_bridge_raise(&outer, BR_SECURITY, "SSLSetEnabledCiphers", "i(ppL)", (const void *)fn);
    int32_t st = fn(ctx ? ocerz_g2h(ctx) : NULL, ciphers ? buf : NULL, n);
    ocerz_bridge_lower(&outer);
    free(buf);
    return br_answer(vm, cpu, (uint64_t)(int64_t)st);
}

static int br_ssl_get_negotiated_cipher(struct OcerzVM *vm, OcerzCPU *cpu)
{
    int32_t (*fn)(void *, uint16_t *) = (int32_t (*)(void *, uint16_t *))br_security_symbol("SSLGetNegotiatedCipher");
    uint64_t ctx = cpu->gpr[OCERZ_RDI], out = cpu->gpr[OCERZ_RSI];
    uint16_t v = 0;
    struct OcerzBridgeFrame outer;
    ocerz_bridge_raise(&outer, BR_SECURITY, "SSLGetNegotiatedCipher", "i(pp)", (const void *)fn);
    int32_t st = fn(ctx ? ocerz_g2h(ctx) : NULL, out ? &v : NULL);
    ocerz_bridge_lower(&outer);
    if (out)
        ocerz_st(out, 4, v);
    return br_answer(vm, cpu, (uint64_t)(int64_t)st);
}

/* UInt8, as CFUUID.h declares them: Apple's arm64 ABI packs stack arguments at their own size, so bytes 7-15
   (on the stack) came out wrong when passed as unsigned. */
typedef const void *(*BrCFUUIDFn)(const void *, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t,
                                  uint8_t, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t,
                                  uint8_t, uint8_t, uint8_t, uint8_t, uint8_t);

/* CFUUIDGetConstantUUIDWithBytes and CFUUIDCreateWithBytes: an allocator and sixteen bytes, each its own argument. */
static int br_cfuuid_bytes(struct OcerzVM *vm, OcerzCPU *cpu, void *_Atomic *cache, const char *sym)
{
    void *fn = *cache;
    if (!fn) {
        fn = ocerz_bridge_host_symbol(OCERZ_BRIDGE_COREFOUNDATION, sym);
        if (!fn) {
            fprintf(stderr, "ocerz: bridge: _%s has no host symbol\n", sym);
            exit(OCERZ_BRIDGE_UNIMPL_EXIT);
        }
        *cache = fn;
    }
    OcerzAbiSig named;
    if (ocerz_abi_parse("p(p)", &named) != OCERZ_OK)   /* "p" alone has no argument list and never parsed */
        return br_answer(vm, cpu, 0);
    OcerzAbiVaList va;
    if (ocerz_abi_va_start(&named, cpu, &va) != OCERZ_OK)
        return br_answer(vm, cpu, 0);
    uint64_t raw = cpu->gpr[OCERZ_RDI];
    const void *alloc = raw ? ocerz_g2h(raw) : NULL;
    uint8_t b[16];
    for (int k = 0; k < 16; k++) {
        uint64_t v = 0;
        if (ocerz_abi_va_arg(&va, cpu, 'u', &v) != OCERZ_OK)
            return br_answer(vm, cpu, 0);
        b[k] = (uint8_t)v;
    }
    const void *r = ((BrCFUUIDFn)fn)(alloc, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
                                     b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return br_answer(vm, cpu, r ? ocerz_h2g(r) : 0);
}
static int br_cfuuid_constant(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL;
    return br_cfuuid_bytes(vm, cpu, &cached, "CFUUIDGetConstantUUIDWithBytes");
}
static int br_cfuuid_create(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL;
    return br_cfuuid_bytes(vm, cpu, &cached, "CFUUIDCreateWithBytes");
}

/*
 * xmlCreatePushParserCtxt and htmlCreatePushParserCtxt take a SAX handler, a structure of callbacks the program
 * builds, three of them variadic, which no shape describes.  Most callers pass none and let libxml2 build the
 * document, and those cross here.  With a handler the call is refused by name, as the stub refused every call:
 * handed on as it stands, native code would call the program's x86 functions.
 */
#define BR_LIBXML2 "/usr/lib/libxml2.2.dylib"
static int br_xml_push_ctxt(struct OcerzVM *vm, OcerzCPU *cpu, void *_Atomic *cache, const char *sym, int html)
{
    void *fn = *cache;
    if (!fn) {
        fn = ocerz_bridge_host_symbol(BR_LIBXML2, sym);
        if (!fn) {
            fprintf(stderr, "ocerz: bridge: _%s has no host symbol\n", sym);
            exit(OCERZ_BRIDGE_UNIMPL_EXIT);
        }
        *cache = fn;
    }
    uint64_t user = cpu->gpr[OCERZ_RSI], chunk = cpu->gpr[OCERZ_RDX], name = cpu->gpr[OCERZ_R8];
    int size = (int)cpu->gpr[OCERZ_RCX];
    if (cpu->gpr[OCERZ_RDI]) {
        fprintf(stderr, "ocerz: bridge: " BR_LIBXML2 " _%s was given a SAX handler of the program's own, whose"
                        " callbacks native code would call as x86; not implemented\n", sym);
        exit(OCERZ_BRIDGE_UNIMPL_EXIT);
    }
    void *u = user ? ocerz_g2h(user) : NULL;
    const char *c = chunk ? (const char *)ocerz_g2h(chunk) : NULL, *f = name ? (const char *)ocerz_g2h(name) : NULL;
    struct OcerzBridgeFrame outer;
    void *r;
    if (html) {
        ocerz_bridge_raise(&outer, BR_LIBXML2, sym, "p(pppipi)", (const void *)fn);
        r = ((void *(*)(void *, void *, const char *, int, const char *, int))fn)(NULL, u, c, size, f,
                                                                                (int)cpu->gpr[OCERZ_R9]);
    } else {
        ocerz_bridge_raise(&outer, BR_LIBXML2, sym, "p(pppip)", (const void *)fn);
        r = ((void *(*)(void *, void *, const char *, int, const char *))fn)(NULL, u, c, size, f);
    }
    ocerz_bridge_lower(&outer);
    return br_answer(vm, cpu, r ? ocerz_h2g(r) : 0);
}
static int br_xml_create_push_parser_ctxt(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL;
    return br_xml_push_ctxt(vm, cpu, &cached, "xmlCreatePushParserCtxt", 0);
}
static int br_html_create_push_parser_ctxt(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL;
    return br_xml_push_ctxt(vm, cpu, &cached, "htmlCreatePushParserCtxt", 1);
}

/*
 * LSOpenCFURLRef and LSOpenFromURLSpec ask LaunchServices to open something: a web page in the browser, a document
 * in its application, an application.  Every LSOpen export was a stub, because a guest must not start an Intel
 * program outside ocerz, where nothing translates it.  But what a program opens this way is seldom a program: it
 * is the page it signs in on, its help, a folder in the Finder, and those start none of the guest's code.  So
 * these two cross, and are refused by name only when what they would start is a program, or an application whose
 * program is, with x86 code and no arm64 code in it; that one LaunchServices would hand to Rosetta or to nothing.
 */
#define BR_CORESERVICES "/System/Library/Frameworks/CoreServices.framework/Versions/A/CoreServices"
static uint32_t br_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static int br_intel_only(const char *path)
{
    char exe[PATH_MAX];
    if (ocerz_bundle_executable(path, exe, sizeof exe))
        path = exe;
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    uint8_t h[4096];
    ssize_t n = read(fd, h, sizeof h);
    close(fd);
    if (n < 8)
        return 0;
    uint32_t magic = br_be32(h);
    int x86 = 0, arm = 0;
    if (magic == 0xcafebabeu || magic == 0xcafebabfu) {
        size_t step = magic == 0xcafebabeu ? 20 : 32;
        uint32_t count = br_be32(h + 4);
        for (uint32_t k = 0; k < count && 8 + (k + 1) * step <= (size_t)n; k++) {
            uint32_t cpu = br_be32(h + 8 + k * step);
            x86 |= cpu == 7 || cpu == 0x01000007u;
            arm |= cpu == 0x0100000cu;
        }
    } else if (magic == 0xcffaedfeu || magic == 0xcefaedfeu) {
        uint32_t cpu = (uint32_t)h[4] | ((uint32_t)h[5] << 8) | ((uint32_t)h[6] << 16) | ((uint32_t)h[7] << 24);
        x86 = cpu == 7 || cpu == 0x01000007u;
        arm = cpu == 0x0100000cu;
    }
    return x86 && !arm;
}
static void *br_cf_symbol(void *_Atomic *cache, const char *sym)
{
    void *fn = *cache;
    if (!fn) {
        fn = ocerz_bridge_host_symbol(OCERZ_BRIDGE_COREFOUNDATION, sym);
        if (!fn) {
            fprintf(stderr, "ocerz: bridge: _%s has no host symbol\n", sym);
            exit(OCERZ_BRIDGE_UNIMPL_EXIT);
        }
        *cache = fn;
    }
    return fn;
}
/* Stops the program when the URL names an Intel-only program in the file system; any other URL comes back. */
static void br_ls_check(const char *sym, uint64_t url)
{
    static void *_Atomic rep;
    uint8_t path[PATH_MAX];
    if (!url)
        return;
    unsigned char (*get)(const void *, unsigned char, uint8_t *, long) =
        (unsigned char (*)(const void *, unsigned char, uint8_t *, long))br_cf_symbol(&rep, "CFURLGetFileSystemRepresentation");
    if (!get(ocerz_g2h(url), 1, path, (long)sizeof path) || !br_intel_only((const char *)path))
        return;
    fprintf(stderr, "ocerz: bridge: " BR_CORESERVICES " _%s would start %s, an Intel program, outside ocerz;"
                    " not implemented\n", sym, (const char *)path);
    exit(OCERZ_BRIDGE_UNIMPL_EXIT);
}
static int br_ls_open(struct OcerzVM *vm, OcerzCPU *cpu, void *_Atomic *cache, const char *sym)
{
    void *fn = *cache;
    if (!fn) {
        fn = ocerz_bridge_host_symbol(BR_CORESERVICES, sym);
        if (!fn) {
            fprintf(stderr, "ocerz: bridge: _%s has no host symbol\n", sym);
            exit(OCERZ_BRIDGE_UNIMPL_EXIT);
        }
        *cache = fn;
    }
    uint64_t what = cpu->gpr[OCERZ_RDI], out = cpu->gpr[OCERZ_RSI];
    struct OcerzBridgeFrame outer;
    ocerz_bridge_raise(&outer, BR_CORESERVICES, sym, "i(pp)", (const void *)fn);
    int32_t st = ((int32_t (*)(const void *, void *))fn)(what ? ocerz_g2h(what) : NULL, out ? ocerz_g2h(out) : NULL);
    ocerz_bridge_lower(&outer);
    return br_answer(vm, cpu, (uint64_t)(int64_t)st);
}
static int br_ls_open_cfurl(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL;
    br_ls_check("LSOpenCFURLRef", cpu->gpr[OCERZ_RDI]);
    return br_ls_open(vm, cpu, &cached, "LSOpenCFURLRef");
}
/* LSLaunchURLSpec: the application to open with, or none, then the array of items; the same on both sides. */
static int br_ls_open_from_url_spec(struct OcerzVM *vm, OcerzCPU *cpu)
{
    static void *_Atomic cached = NULL, *_Atomic count_fn = NULL, *_Atomic at_fn = NULL;
    uint64_t spec = cpu->gpr[OCERZ_RDI];
    uint64_t app = spec ? ocerz_ld(spec, 8) : 0, items = spec ? ocerz_ld(spec + 8, 8) : 0;
    if (app) {
        br_ls_check("LSOpenFromURLSpec", app);
    } else if (items) {
        long (*count)(const void *) = (long (*)(const void *))br_cf_symbol(&count_fn, "CFArrayGetCount");
        const void *(*at)(const void *, long) = (const void *(*)(const void *, long))br_cf_symbol(&at_fn, "CFArrayGetValueAtIndex");
        const void *array = ocerz_g2h(items);
        for (long k = 0, n = count(array); k < n; k++)
            br_ls_check("LSOpenFromURLSpec", ocerz_h2g(at(array, k)));
    }
    return br_ls_open(vm, cpu, &cached, "LSOpenFromURLSpec");
}

static int br_availability_version_check(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint32_t want = (uint32_t)cpu->gpr[OCERZ_RDI];
    char buf[32];
    size_t len = sizeof buf;
    uint32_t have = 0;
    if (sysctlbyname("kern.osproductversion", buf, &len, NULL, 0) == 0 && len > 0 && len < sizeof buf) {
        unsigned maj = 0, min = 0, pat = 0;
        sscanf(buf, "%u.%u.%u", &maj, &min, &pat);
        if (maj > 0xffffu)
            maj = 0xffffu;
        if (min > 0xffu)
            min = 0xffu;
        if (pat > 0xffu)
            pat = 0xffu;
        have = (uint32_t)(maj << 16) | (uint32_t)(min << 8) | (uint32_t)pat;
    }
    return br_answer(vm, cpu, have >= want ? 1 : 0);
}

static int br_dlclose(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_answer(vm, cpu, (uint64_t)(uint32_t)ocerz_dyld_native_dlclose(cpu->gpr[OCERZ_RDI]));
}

static int br_dlerror(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_answer(vm, cpu, ocerz_dyld_native_dlerror());
}

static int br_dyld_image_count(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_answer(vm, cpu, ocerz_dyld_image_count());
}

static int br_dyld_image_header(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t mh = 0;
    ocerz_dyld_image_at((uint32_t)cpu->gpr[OCERZ_RDI], &mh, NULL, NULL);
    return br_answer(vm, cpu, mh);
}

static int br_dyld_image_name(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t name = 0;
    ocerz_dyld_image_at((uint32_t)cpu->gpr[OCERZ_RDI], NULL, NULL, &name);
    return br_answer(vm, cpu, name);
}

static int br_dyld_image_vmaddr_slide(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t slide = 0;
    ocerz_dyld_image_at((uint32_t)cpu->gpr[OCERZ_RDI], NULL, &slide, NULL);
    return br_answer(vm, cpu, slide);
}

static int br_dyld_image_slide(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t slide = 0;
    ocerz_dyld_image_slide(cpu->gpr[OCERZ_RDI], &slide);
    return br_answer(vm, cpu, slide);
}

/* _dyld_get_image_uuid answers the LC_UUID of the image whose header it is
   given, read from that header as dyld reads it; host dyld has never heard of
   the images ocerz loads (D3DMetal asks for its own). */
static int br_dyld_image_uuid(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t mh = cpu->gpr[OCERZ_RDI], out = cpu->gpr[OCERZ_RSI];
    if (!mh || !out || !ocerz_addr_readable(mh) || !ocerz_addr_readable(mh + 31))
        return br_answer(vm, cpu, 0);
    uint32_t magic = (uint32_t)ocerz_ld(mh, 4);
    uint64_t lc = mh + (magic == MH_MAGIC_64 ? 32 : magic == MH_MAGIC ? 28 : 0);
    if (lc == mh)
        return br_answer(vm, cpu, 0);
    uint32_t ncmds = (uint32_t)ocerz_ld(mh + 16, 4), room = (uint32_t)ocerz_ld(mh + 20, 4);
    for (uint32_t k = 0; k < ncmds && room >= 8 && ocerz_addr_readable(lc + 7); k++) {
        uint32_t cmd = (uint32_t)ocerz_ld(lc, 4), size = (uint32_t)ocerz_ld(lc + 4, 4);
        if (size < 8 || size > room)
            break;
        if (cmd == LC_UUID && size >= 24) {
            for (int b = 0; b < 16; b++)
                ocerz_st(out + (uint64_t)b, 1, ocerz_ld(lc + 8 + (uint64_t)b, 1));
            return br_answer(vm, cpu, 1);
        }
        lc += size;
        room -= size;
    }
    return br_answer(vm, cpu, 0);
}

static int br_dyld_register_add_image(struct OcerzVM *vm, OcerzCPU *cpu)
{
    ocerz_dyld_native_add_image_func(vm, cpu->gpr[OCERZ_RDI], br_stack_below(cpu));
    return br_answer(vm, cpu, 0);
}

static int br_objc_add_load_image_func(struct OcerzVM *vm, OcerzCPU *cpu)
{
    ocerz_dyld_native_objc_load_func(vm, cpu->gpr[OCERZ_RDI], br_stack_below(cpu));
    return br_answer(vm, cpu, 0);
}

static int br_objc_add_load_image_func2(struct OcerzVM *vm, OcerzCPU *cpu)
{
    ocerz_dyld_native_objc_load_func2(vm, cpu->gpr[OCERZ_RDI], br_stack_below(cpu));
    return br_answer(vm, cpu, 0);
}

/* _get_cpu_capabilities, which libsystem_platform's x86_64 code answers from the 32-bit capability word of the
   commpage at +0x20: the commpage ocerz gives the guest (mem.c), whose bits describe the x86 processor ocerz
   translates for, not the host's.  libcorecrypto picks its AES and SHA routines by it (src/cacheguest.c). */
static int br_cpu_capabilities(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_answer(vm, cpu, ocerz_ld(OCERZ_COMMPAGE_LO + 0x20, 4));
}

/* _dyld_get_shared_cache_range(&length): native mode gives the guest no shared cache of its own, so the answer is
   none, an empty range at 0; the images of the x86_64 cache it may run as guest libraries (src/cacheguest.c) are
   ordinary images to it, whose sections its Swift runtime reads like any other's */
static int br_dyld_shared_cache_range(struct OcerzVM *vm, OcerzCPU *cpu)
{
    if (cpu->gpr[OCERZ_RDI])
        ocerz_st(cpu->gpr[OCERZ_RDI], 8, 0);
    return br_answer(vm, cpu, 0);
}

/* _dyld_lookup_section_info(header, handle, kind) answers a 16-byte structure, the section's address and size,
   in RAX and RDX; the handle is the one objc_addLoadImageFunc2's function was given, which ocerz makes the header */
static int br_dyld_lookup_section_info(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t size = 0;
    uint64_t addr = ocerz_dyld_section_by_kind(cpu->gpr[OCERZ_RDI], cpu->gpr[OCERZ_RDX], &size);
    cpu->gpr[OCERZ_RDX] = size;
    return br_answer(vm, cpu, addr);
}

/* _dyld_lazy_load(flag, mh) loads the library an image of the x86_64 cache links lazily and sets the pointers its
   record lists (src/dyld.c); for any other caller there is nothing to read the pointers' table with yet */
static int br_dyld_lazy_load(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t flag = cpu->gpr[OCERZ_RDI], mh = cpu->gpr[OCERZ_RSI];
    if (!ocerz_dyld_native_lazy_load(vm, flag, mh, br_caller(cpu), br_stack_below(cpu))) {
        fprintf(stderr, "ocerz: bridge: _dyld_lazy_load(%#llx, %#llx): a library linked lazily by an image outside the"
                        " x86_64 cache is not loaded yet\n", (unsigned long long)flag, (unsigned long long)mh);
        exit(OCERZ_BRIDGE_UNIMPL_EXIT);
    }
    return br_answer(vm, cpu, 0);
}

static int br_dyld_register_remove_image(struct OcerzVM *vm, OcerzCPU *cpu)
{
    ocerz_dyld_native_remove_image_func(cpu->gpr[OCERZ_RDI]);
    return br_answer(vm, cpu, 0);
}

static int br_dyld_image_header_containing(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t mh = 0;
    ocerz_dyld_image_containing(cpu->gpr[OCERZ_RDI], &mh, NULL);
    return br_answer(vm, cpu, mh);
}

static int br_dyld_image_path_containing(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t name = 0;
    ocerz_dyld_image_containing(cpu->gpr[OCERZ_RDI], NULL, &name);
    return br_answer(vm, cpu, name);
}

static int br_dyld_image_containing(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_answer(vm, cpu, (uint64_t)ocerz_dyld_image_containing(cpu->gpr[OCERZ_RDI], NULL, NULL));
}

static int br_dyld_prog_image_header(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_answer(vm, cpu, ocerz_main_mh);
}

/*
 * getsegbyname and getsectbyname answer from the main executable's own load commands (Feral's launcher reads
 * its __TEXT and __DATA segments); the result is a guest pointer into them, as dyld returns.
 */
static uint64_t br_main_segment_or_section(const char *seg, const char *sect)
{
    if (!ocerz_main_mh)
        return 0;
    const uint8_t *h = (const uint8_t *)ocerz_g2h(ocerz_main_mh);
    uint32_t ncmds;
    memcpy(&ncmds, h + 16, 4);
    const uint8_t *lc = h + 32;   /* sizeof(struct mach_header_64) */
    for (uint32_t i = 0; i < ncmds; i++) {
        uint32_t cmd, size;
        memcpy(&cmd, lc, 4);
        memcpy(&size, lc + 4, 4);
        if (cmd == 0x19 && !strncmp((const char *)lc + 8, seg, 16)) {   /* LC_SEGMENT_64 */
            if (!sect)
                return ocerz_main_mh + (uint64_t)(lc - h);
            uint32_t nsects;
            memcpy(&nsects, lc + 64, 4);
            const uint8_t *sc = lc + 72;
            for (uint32_t j = 0; j < nsects; j++, sc += 80)
                if (!strncmp((const char *)sc, sect, 16))
                    return ocerz_main_mh + (uint64_t)(sc - h);
        }
        if (size < 8)
            break;
        lc += size;
    }
    return 0;
}

static int br_getsegbyname(struct OcerzVM *vm, OcerzCPU *cpu)
{
    const char *seg = (const char *)ocerz_g2h(cpu->gpr[OCERZ_RDI]);
    return br_answer(vm, cpu, seg ? br_main_segment_or_section(seg, NULL) : 0);
}

/* The service's IOCFPlugInInterface is a table of arm64 functions, so it is
   refused as for a service with no plug-in: kIOReturnUnsupported, and NULL in
   *theInterface. */
static int br_io_create_plugin_interface(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t out = cpu->gpr[OCERZ_RCX];
    if (out)
        ocerz_st(out, 8, 0);
    return br_answer(vm, cpu, 0xe00002c7u);
}

static int br_getsectbyname(struct OcerzVM *vm, OcerzCPU *cpu)
{
    const char *seg = (const char *)ocerz_g2h(cpu->gpr[OCERZ_RDI]);
    const char *sect = (const char *)ocerz_g2h(cpu->gpr[OCERZ_RSI]);
    return br_answer(vm, cpu, seg && sect ? br_main_segment_or_section(seg, sect) : 0);
}

static int br_dyld_build_field(struct OcerzVM *vm, OcerzCPU *cpu, uint64_t mh, int field)
{
    uint32_t v[3] = { 0, 0, 0 };
    ocerz_dyld_build_version(mh, &v[0], &v[1], &v[2]);
    return br_answer(vm, cpu, v[field]);
}

static int br_dyld_program_sdk_version(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_dyld_build_field(vm, cpu, ocerz_main_mh, 2);
}

static int br_dyld_program_min_os_version(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_dyld_build_field(vm, cpu, ocerz_main_mh, 1);
}

static int br_dyld_sdk_version(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_dyld_build_field(vm, cpu, cpu->gpr[OCERZ_RDI], 2);
}

static int br_dyld_min_os_version(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_dyld_build_field(vm, cpu, cpu->gpr[OCERZ_RDI], 1);
}

static int br_dyld_active_platform(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint32_t platform = 0, minos, sdk;
    ocerz_dyld_build_version(ocerz_main_mh, &platform, &minos, &sdk);
    return br_answer(vm, cpu, platform ? platform : PLATFORM_MACOS);
}

static int br_dyld_program_sdk_at_least(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_answer(vm, cpu, (uint64_t)ocerz_dyld_version_at_least(ocerz_main_mh, cpu->gpr[OCERZ_RDI], 1));
}

static int br_dyld_program_minos_at_least(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_answer(vm, cpu, (uint64_t)ocerz_dyld_version_at_least(ocerz_main_mh, cpu->gpr[OCERZ_RDI], 0));
}

static int br_dyld_sdk_at_least(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_answer(vm, cpu, (uint64_t)ocerz_dyld_version_at_least(cpu->gpr[OCERZ_RDI], cpu->gpr[OCERZ_RSI], 1));
}

static int br_dyld_minos_at_least(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_answer(vm, cpu, (uint64_t)ocerz_dyld_version_at_least(cpu->gpr[OCERZ_RDI], cpu->gpr[OCERZ_RSI], 0));
}

static int br_dyld_is_memory_immutable(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_answer(vm, cpu, (uint64_t)ocerz_dyld_is_memory_immutable(cpu->gpr[OCERZ_RDI], cpu->gpr[OCERZ_RSI]));
}

static int br_dyld_cache_some_image_overridden(struct OcerzVM *vm, OcerzCPU *cpu)
{
    return br_answer(vm, cpu, 0);
}

static int br_dyld_cache_contains_path(struct OcerzVM *vm, OcerzCPU *cpu)
{
    char path[4096];
    const char *p = br_guest_path(cpu->gpr[OCERZ_RDI], path, sizeof path);
    return br_answer(vm, cpu, (uint64_t)ocerz_dyld_native_names_library(p));
}

typedef struct BrHandler {
    const char *name;
    int (*fn)(struct OcerzVM *vm, OcerzCPU *cpu);
} BrHandler;

static const BrHandler g_br_handlers[] = {
    { "nothing",         br_nothing },
    { "rosetta_current_translated", br_rosetta_current_translated },
    { "rosetta_process_translated", br_rosetta_process_translated },
    { "exit",            br_exit },
    { "exit_now",        br_exit_now },
    { "abort",           br_abort },
    { "error",           br_error },
    { "bzero",           br_bzero },
    { "tlv_bootstrap",   br_tlv_bootstrap },
    { "dyld_stub_binder", br_dyld_stub_binder },
    { "stack_chk_fail",  br_stack_chk_fail },
    { "chkstk",          br_chkstk },
    { "sigaction",       br_sigaction },
    { "signal",          br_signal },
    { "sigprocmask",     br_sigprocmask },
    { "pthread_sigmask", br_pthread_sigmask },
    { "i386_set_ldt", br_i386_set_ldt },
    { "i386_get_ldt", br_i386_get_ldt },
    { "sigsuspend", br_sigsuspend },
    { "pause", br_pause },
    { "sigpending", br_sigpending },
    { "sigwait", br_sigwait },
    { "sigaltstack",     br_sigaltstack },
    { "raise",           br_raise },
    { "kill",            br_kill },
    { "pthread_kill",    br_pthread_kill },
    { "pthread_kill_port", br_pthread_kill_port },
    { "ulock_wait",      br_ulock_wait },
    { "ulock_wait2",     br_ulock_wait2 },
    { "malloc_zone_statistics", br_malloc_zone_statistics },
    { "audio_unit_set_property", br_audio_unit_set_property },
    { "audio_component_register", br_audio_component_register },
    { "readv",           br_readv },
    { "writev",          br_writev },
    { "preadv",          br_preadv },
    { "pwritev",         br_pwritev },
    { "sendmsg",         br_sendmsg },
    { "recvmsg",         br_recvmsg },
    { "NSGetExecutablePath",    br_nsgetexecutablepath },
    { "NSGetMachExecuteHeader", br_nsgetmachexecuteheader },
    { "dlopen",          br_dlopen },
    { "dlopen_from",     br_dlopen_from },
    { "dlopen_preflight", br_dlopen_preflight },
    { "dlsym",           br_dlsym },
    { "dladdr",          br_dladdr },
    { "dyld_unwind_sections", br_dyld_unwind_sections },
    { "task_set_exception_ports", br_task_set_exception_ports },
    { "swap_exception_ports",     br_swap_exception_ports },
    { "abort_report",             br_abort_report },
    { "mach_vm_map",              ocerz_sys_mach_vm_map },
    { "mach_vm_region",           ocerz_sys_mach_vm_region },
    { "vm_region_64",             ocerz_sys_vm_region_64 },
    { "mach_vm_remap",            ocerz_sys_mach_vm_remap },
    { "pthread_get_stackaddr_np", ocerz_sys_pthread_get_stackaddr_np },
    { "pthread_get_stacksize_np", ocerz_sys_pthread_get_stacksize_np },
    { "getpagesize", ocerz_sys_getpagesize },
    { "sysconf", ocerz_sys_sysconf },
    { "host_page_size", ocerz_sys_host_page_size },
    { "sysctl", ocerz_sys_sysctl },
    { "sysctlbyname", ocerz_sys_sysctlbyname },
    { "sysctlnametomib", ocerz_sys_sysctlnametomib },
    { "uname", ocerz_sys_uname },
    { "sandbox_check",            ocerz_sys_sandbox_check },
    { "sandbox_init",             ocerz_sys_sandbox_init },
    { "sandbox_init_with_parameters", ocerz_sys_sandbox_init_with_parameters },
    { "sandbox_apply",            ocerz_sys_sandbox_apply },
    { "sandbox_ms",               ocerz_sys_sandbox_ms },
    { "malloc_zone_register", br_malloc_zone_register_tracked },
    { "malloc_zone_unregister", br_malloc_zone_unregister_tracked },
    { "malloc_default_zone", br_malloc_default_zone_tracked },
    { "malloc_default_purgeable_zone", br_malloc_default_purgeable_zone },
    { "malloc_zone_malloc", br_malloc_zone_malloc },
    { "malloc_zone_calloc", br_malloc_zone_calloc },
    { "malloc_zone_valloc", br_malloc_zone_valloc },
    { "malloc_zone_free", br_malloc_zone_free },
    { "malloc_zone_realloc", br_malloc_zone_realloc },
    { "malloc_zone_memalign", br_malloc_zone_memalign },
    { "malloc_zone_pressure_relief", br_malloc_zone_pressure_relief },
    { "malloc_type_zone_malloc", br_malloc_type_zone_malloc },
    { "malloc_type_zone_calloc", br_malloc_type_zone_calloc },
    { "malloc_type_zone_valloc", br_malloc_type_zone_valloc },
    { "malloc_type_zone_free", br_malloc_type_zone_free },
    { "malloc_type_zone_realloc", br_malloc_type_zone_realloc },
    { "malloc_type_zone_memalign", br_malloc_type_zone_memalign },
    { "malloc_destroy_zone", br_malloc_destroy_zone },
    { "malloc_create_zone", br_malloc_create_zone },
    { "malloc_zone_from_ptr", br_malloc_zone_from_ptr },
    { "malloc_get_zone_name", br_malloc_get_zone_name },
    { "malloc_set_zone_name", br_malloc_set_zone_name },
    { "malloc_get_all_zones", br_malloc_get_all_zones_tracked },
    { "thread_get_state", br_thread_get_state },
    { "thread_set_state", br_thread_set_state },
    { "thread_suspend", br_thread_suspend },
    { "thread_resume", br_thread_resume },
    { "cfuuid_constant", br_cfuuid_constant },
    { "cfuuid_create", br_cfuuid_create },
    { "ls_open_cfurl", br_ls_open_cfurl },
    { "ls_open_from_url_spec", br_ls_open_from_url_spec },
    { "xml_create_push_parser_ctxt", br_xml_create_push_parser_ctxt },
    { "html_create_push_parser_ctxt", br_html_create_push_parser_ctxt },
    { "ssl_get_supported_ciphers", br_ssl_get_supported_ciphers },
    { "cf_calendar_compose", br_cf_calendar_compose },
    { "cf_calendar_decompose", br_cf_calendar_decompose },
    { "cf_calendar_add", br_cf_calendar_add },
    { "cf_calendar_difference", br_cf_calendar_difference },
    { "ssl_get_enabled_ciphers", br_ssl_get_enabled_ciphers },
    { "ssl_set_enabled_ciphers", br_ssl_set_enabled_ciphers },
    { "ssl_get_negotiated_cipher", br_ssl_get_negotiated_cipher },
    { "availability_version_check", br_availability_version_check },
    { "dlclose",         br_dlclose },
    { "dlerror",         br_dlerror },
    { "dyld_image_count",            br_dyld_image_count },
    { "dyld_image_uuid",             br_dyld_image_uuid },
    { "dyld_image_header",           br_dyld_image_header },
    { "dyld_image_name",             br_dyld_image_name },
    { "dyld_image_vmaddr_slide",     br_dyld_image_vmaddr_slide },
    { "dyld_image_slide",            br_dyld_image_slide },
    { "dyld_register_add_image",     br_dyld_register_add_image },
    { "dyld_register_remove_image",  br_dyld_register_remove_image },
    { "dyld_image_header_containing", br_dyld_image_header_containing },
    { "dyld_image_path_containing",  br_dyld_image_path_containing },
    { "dyld_image_containing",       br_dyld_image_containing },
    { "getsegbyname",              br_getsegbyname },
    { "getsectbyname",             br_getsectbyname },
    { "io_create_plugin_interface", br_io_create_plugin_interface },
    { "dyld_prog_image_header",      br_dyld_prog_image_header },
    { "dyld_program_sdk_version",    br_dyld_program_sdk_version },
    { "dyld_program_min_os_version", br_dyld_program_min_os_version },
    { "dyld_sdk_version",            br_dyld_sdk_version },
    { "dyld_min_os_version",         br_dyld_min_os_version },
    { "dyld_active_platform",        br_dyld_active_platform },
    { "dyld_program_sdk_at_least",   br_dyld_program_sdk_at_least },
    { "dyld_program_minos_at_least", br_dyld_program_minos_at_least },
    { "dyld_sdk_at_least",           br_dyld_sdk_at_least },
    { "dyld_minos_at_least",         br_dyld_minos_at_least },
    { "dyld_is_memory_immutable",    br_dyld_is_memory_immutable },
    { "dyld_cache_some_image_overridden", br_dyld_cache_some_image_overridden },
    { "dyld_cache_contains_path",    br_dyld_cache_contains_path },
    { "objc_msgSend",              ocerz_objc_msgSend },
    { "objc_msgSendSuper",         ocerz_objc_msgSendSuper },
    { "objc_msgSendSuper2",        ocerz_objc_msgSendSuper2 },
    { "objc_msgSend_stret",        ocerz_objc_msgSend_stret },
    { "objc_msgSendSuper_stret",   ocerz_objc_msgSendSuper_stret },
    { "objc_msgSendSuper2_stret",  ocerz_objc_msgSendSuper2_stret },
    { "objc_msgSend_fpret",        ocerz_objc_msgSend_fpret },
    { "objc_msgSend_fp2ret",       ocerz_objc_msgSend_fp2ret },
    { "objc_msgSend_fixup", ocerz_objc_msgSend_fixup },
    { "objc_msgSend_stret_fixup", ocerz_objc_msgSend_stret_fixup },
    { "objc_msgSendSuper2_fixup", ocerz_objc_msgSendSuper2_fixup },
    { "objc_msgSendSuper2_stret_fixup", ocerz_objc_msgSendSuper2_stret_fixup },
    { "objc_setUncaughtExceptionHandler", ocerz_objc_setUncaughtExceptionHandler },
    { "objc_allocateClassPair",     ocerz_objc_allocateClassPair },
    { "class_addMethod",            ocerz_objc_class_addMethod },
    { "method_setImplementation",   ocerz_objc_methodSetImplementation },
    { "class_replaceMethod",        ocerz_objc_class_replaceMethod },
    { "objc_setExceptionPreprocessor", ocerz_objc_setExceptionPreprocessor },
    { "objc_exception_throw", ocerz_objc_exception_throw },
    { "imp_implementationWithBlock", ocerz_objc_imp_implementationWithBlock },
    { "imp_getBlock", ocerz_objc_imp_getBlock },
    { "imp_removeBlock", ocerz_objc_imp_removeBlock },
    { "NSGetUncaughtExceptionHandler", ocerz_objc_NSGetUncaughtExceptionHandler },
    { "cg_data_consumer_create", br_cg_data_consumer_create },
    { "cg_pattern_create", br_cg_pattern_create },
    { "ns_create_map_table", br_ns_create_map_table },
    { "ns_create_map_table_with_zone", br_ns_create_map_table_with_zone },
    { "ns_create_hash_table", br_ns_create_hash_table },
    { "ns_create_hash_table_with_zone", br_ns_create_hash_table_with_zone },
    { "vt_decompression_session_create", br_vt_decompression_session_create },
    { "sqlite3_config", br_sqlite3_config },
    { "sqlite3_db_config", br_sqlite3_db_config },
    { "curl_easy_setopt", br_curl_easy_setopt },
    { "curl_easy_getinfo", br_curl_easy_getinfo },
    { "curl_multi_setopt", br_curl_multi_setopt },
    { "curl_share_setopt", br_curl_share_setopt },
    { "cm_block_buffer_create_with_memory_block", br_cm_block_buffer_create_with_memory_block },
    { "cm_block_buffer_append_memory_block", br_cm_block_buffer_append_memory_block },
    { "cm_block_buffer_create_contiguous", br_cm_block_buffer_create_contiguous },
    { "dictionary_of_variable_bindings", ocerz_objc_dictionary_of_variable_bindings },
    { "objc_exception_rethrow", ocerz_objc_exception_rethrow },
    { "objc_begin_catch", ocerz_objc_begin_catch },
    { "objc_end_catch", ocerz_objc_end_catch },
    { "objc_terminate", ocerz_objc_terminate },
    { "objc_personality_v0", ocerz_objc_personality_v0 },
    { "objc_realizeClassFromSwift", ocerz_objc_realizeClassFromSwift },
    { "objc_opt_self",              ocerz_objc_opt_self },
    { "objc_opt_class",             ocerz_objc_opt_class },
    { "objc_alloc",                 ocerz_objc_alloc },
    { "objc_alloc_init",            ocerz_objc_alloc_init },
    { "objc_allocWithZone",         ocerz_objc_allocWithZone },
    { "objc_release",               ocerz_objc_release },
    { "objc_readClassPair",         ocerz_objc_readClassPair },
    { "objc_getClass",              ocerz_objc_getClass },
    { "objc_lookUpClass",           ocerz_objc_lookUpClass },
    { "objc_getRequiredClass",      ocerz_objc_getRequiredClass },
    { "objc_getMetaClass",          ocerz_objc_getMetaClass },
    { "NSClassFromString",          ocerz_objc_NSClassFromString },
    { "class_setSuperclass",        ocerz_objc_class_setSuperclass },
    { "objc_addLoadImageFunc",      br_objc_add_load_image_func },
    { "objc_addLoadImageFunc2",     br_objc_add_load_image_func2 },
    { "dyld_lookup_section_info",   br_dyld_lookup_section_info },
    { "dyld_lazy_load",             br_dyld_lazy_load },
    { "dyld_shared_cache_range",    br_dyld_shared_cache_range },
    { "cpu_capabilities",           br_cpu_capabilities },
    { "objc_setHook_getClass",      ocerz_objc_setHook_getClass },
    { "objc_setHook_getImageName",  ocerz_objc_setHook_getImageName },
    { "objc_setHook_lazyClassNamer", ocerz_objc_setHook_lazyClassNamer },
    { "method_getImplementation",   ocerz_objc_method_getImplementation },
    { "class_getMethodImplementation", ocerz_objc_class_getMethodImplementation },
    { "NSLog",                     ocerz_fmt_NSLog },
    { "printf",                    ocerz_fmt_printf },
    { "fprintf",                   ocerz_fmt_fprintf },
    { "sprintf",                   ocerz_fmt_sprintf },
    { "snprintf",                  ocerz_fmt_snprintf },
    { "snprintf_l",                ocerz_fmt_snprintf_l },
    { "asprintf",                  ocerz_fmt_asprintf },
    { "asprintf_l",                ocerz_fmt_asprintf_l },
    { "dprintf",                   ocerz_fmt_dprintf },
    { "swprintf", ocerz_fmt_swprintf },
    { "wprintf", ocerz_fmt_wprintf },
    { "fwprintf", ocerz_fmt_fwprintf },
    { "vswprintf", ocerz_fmt_vswprintf },
    { "vwprintf", ocerz_fmt_vwprintf },
    { "vfwprintf", ocerz_fmt_vfwprintf },
    { "syslog", ocerz_fmt_syslog },
    { "vsyslog", ocerz_fmt_vsyslog },
    { "asl_log", ocerz_fmt_asl_log },
    { "asl_vlog", ocerz_fmt_asl_vlog },
    { "warn", ocerz_fmt_warn },
    { "warnx", ocerz_fmt_warnx },
    { "vwarn", ocerz_fmt_vwarn },
    { "vwarnx", ocerz_fmt_vwarnx },
    { "warnc", ocerz_fmt_warnc },
    { "vwarnc", ocerz_fmt_vwarnc },
    { "err", ocerz_fmt_err },
    { "errx", ocerz_fmt_errx },
    { "errc", ocerz_fmt_errc },
    { "verr", ocerz_fmt_verr },
    { "verrx", ocerz_fmt_verrx },
    { "verrc", ocerz_fmt_verrc },
    { "NSLogv", ocerz_fmt_NSLogv },
    { "CFStringCreateWithFormatAndArguments", ocerz_fmt_CFStringCreateWithFormatAndArguments },
    { "CFStringAppendFormatAndArguments", ocerz_fmt_CFStringAppendFormatAndArguments },
    { "sprintf_chk",               ocerz_fmt_sprintf_chk },
    { "snprintf_chk",              ocerz_fmt_snprintf_chk },
    { "vprintf",                   ocerz_fmt_vprintf },
    { "vfprintf",                  ocerz_fmt_vfprintf },
    { "vsprintf",                  ocerz_fmt_vsprintf },
    { "vsnprintf",                 ocerz_fmt_vsnprintf },
    { "vsnprintf_l",               ocerz_fmt_vsnprintf_l },
    { "vasprintf",                 ocerz_fmt_vasprintf },
    { "vasprintf_l",               ocerz_fmt_vasprintf_l },
    { "vdprintf",                  ocerz_fmt_vdprintf },
    { "vsprintf_chk",              ocerz_fmt_vsprintf_chk },
    { "vsnprintf_chk",             ocerz_fmt_vsnprintf_chk },
    { "sscanf",                    ocerz_fmt_sscanf },
    { "sscanf_l",                  ocerz_fmt_sscanf_l },
    { "scanf",                     ocerz_fmt_scanf },
    { "fscanf",                    ocerz_fmt_fscanf },
    { "vsscanf",                   ocerz_fmt_vsscanf },
    { "vsscanf_l",                 ocerz_fmt_vsscanf_l },
    { "vscanf",                    ocerz_fmt_vscanf },
    { "vfscanf",                   ocerz_fmt_vfscanf },
    { "CFStringCreateWithFormat",  ocerz_fmt_CFStringCreateWithFormat },
    { "CFStringAppendFormat",      ocerz_fmt_CFStringAppendFormat },
    { "open",            ocerz_sys_open },
    { "open_nocancel",   ocerz_sys_open_nocancel },
    { "openat",          ocerz_sys_openat },
    { "openat_nocancel", ocerz_sys_openat_nocancel },
    { "open_dprotected_np",   ocerz_sys_open_dprotected_np },
    { "openat_dprotected_np", ocerz_sys_openat_dprotected_np },
    { "guarded_open_np", ocerz_sys_guarded_open_np },
    { "udivti3", ocerz_sys_udivti3 },
    { "umodti3", ocerz_sys_umodti3 },
    { "udivmodti4", ocerz_sys_udivmodti4 },
    { "divti3", ocerz_sys_divti3 },
    { "modti3", ocerz_sys_modti3 },
    { "clzti2", ocerz_sys_clzti2 },
    { "fixdfti", ocerz_sys_fixdfti },
    { "fixsfti", ocerz_sys_fixsfti },
    { "fixunsdfti", ocerz_sys_fixunsdfti },
    { "fixunssfti", ocerz_sys_fixunssfti },
    { "feclearexcept", ocerz_sys_feclearexcept },
    { "feraiseexcept", ocerz_sys_feraiseexcept },
    { "fetestexcept", ocerz_sys_fetestexcept },
    { "fegetexceptflag", ocerz_sys_fegetexceptflag },
    { "fesetexceptflag", ocerz_sys_fesetexceptflag },
    { "fegetround", ocerz_sys_fegetround },
    { "fesetround", ocerz_sys_fesetround },
    { "fegetenv", ocerz_sys_fegetenv },
    { "fesetenv", ocerz_sys_fesetenv },
    { "feholdexcept", ocerz_sys_feholdexcept },
    { "feupdateenv", ocerz_sys_feupdateenv },
    { "guarded_open_dprotected_np", ocerz_sys_guarded_open_dprotected_np },
    { "fcntl",           ocerz_sys_fcntl },
    { "fcntl_nocancel",  ocerz_sys_fcntl_nocancel },
    { "ioctl",           ocerz_sys_ioctl },
    { "sem_open",        ocerz_sys_sem_open },
    { "shm_open",        ocerz_sys_shm_open },
    { "semctl",          ocerz_sys_semctl },
    { "ulimit",          ocerz_sys_ulimit },
    { "mmap",            ocerz_sys_mmap },
    { "munmap",          ocerz_sys_munmap },
    { "mprotect",        ocerz_sys_mprotect },
    { "madvise",         ocerz_sys_madvise },
    { "vm_allocate",     ocerz_sys_vm_allocate },
    { "vm_deallocate",   ocerz_sys_vm_deallocate },
    { "vm_protect",      ocerz_sys_vm_protect },
    { "setjmp",          ocerz_sys_setjmp },
    { "_setjmp",         ocerz_sys__setjmp },
    { "sigsetjmp",       ocerz_sys_sigsetjmp },
    { "longjmp",         ocerz_sys_longjmp },
    { "_longjmp",        ocerz_sys__longjmp },
    { "siglongjmp",      ocerz_sys_siglongjmp },
    { "syscall",         ocerz_sys_syscall },
    { "fork",            ocerz_sys_fork },
    { "execve",          ocerz_sys_execve },
    { "execv",           ocerz_sys_execv },
    { "execvp",          ocerz_sys_execvp },
    { "execvP",          ocerz_sys_execvP },
    { "execl",           ocerz_sys_execl },
    { "execle",          ocerz_sys_execle },
    { "execlp",          ocerz_sys_execlp },
    { "posix_spawn",     ocerz_sys_posix_spawn },
    { "posix_spawnp",    ocerz_sys_posix_spawnp },
    { "system",          ocerz_sys_system },
    { "popen",           ocerz_sys_popen },
    { "pclose",          ocerz_sys_pclose },
    { "pthread_key_create",  ocerz_sys_pthread_key_create },
    { "pthread_key_delete",  ocerz_sys_pthread_key_delete },
    { "pthread_key_init_np", ocerz_sys_pthread_key_init_np },
    { "dispatch_main",       ocerz_sys_dispatch_main },
    { "glob",                ocerz_sys_glob },
    { "globfree",            ocerz_sys_globfree },
    { "pthread_setspecific", ocerz_sys_pthread_setspecific },
    { "pthread_getspecific", ocerz_sys_pthread_getspecific },
    { "pthread_create",      ocerz_sys_pthread_create },
    { "pthread_exit",        ocerz_sys_pthread_exit },
    { "pthread_testcancel",  ocerz_sys_pthread_testcancel },
    { "pthread_cancel",      ocerz_sys_pthread_cancel },
    { "pthread_setcancelstate", ocerz_sys_pthread_setcancelstate },
    { "pthread_setcanceltype", ocerz_sys_pthread_setcanceltype },
    { "Block_copy",                ocerz_block_special_copy },
    { "Block_object_assign",       ocerz_block_special_object_assign },
};

static int (*br_handler(const char *name))(struct OcerzVM *, OcerzCPU *)
{
    for (size_t i = 0; i < sizeof g_br_handlers / sizeof g_br_handlers[0]; i++)
        if (strcmp(g_br_handlers[i].name, name) == 0)
            return g_br_handlers[i].fn;
    return NULL;
}

static BrLib *br_lib(const OcerzApiLibrary *api)
{
    for (BrLib *l = g_br_libs; l; l = l->next)
        if (l->api == api)
            return l;
    pthread_mutex_lock(&g_br_libs_lock);
    BrLib *lib = NULL;
    for (BrLib *l = g_br_libs; l && !lib; l = l->next)
        if (l->api == api)
            lib = l;
    if (!lib) {
        size_t n = api->nentries > 0 ? (size_t)api->nentries : 1;
        BrLib *nl = calloc(1, sizeof *nl);
        struct OcerzBridgeFn *_Atomic *fns = calloc(n, sizeof *fns);
        if (nl && fns) {
            nl->api = api;
            nl->fns = fns;
            nl->next = g_br_libs;
            g_br_libs = nl;
            lib = nl;
        } else {
            free(nl);
            free((void *)fns);
        }
    }
    pthread_mutex_unlock(&g_br_libs_lock);
    return lib;
}

static void br_note_stolen_signals(const struct sigaction *before, const char *install_name)
{
    for (int sig = 1; sig < NSIG; sig++) {
        struct sigaction now;
        if (sigaction(sig, NULL, &now) != 0)
            continue;
        if (now.sa_sigaction != before[sig].sa_sigaction || now.sa_flags != before[sig].sa_flags)
            fprintf(stderr, "ocerz: bridge: opening %s changed the host disposition of signal %d\n",
                    install_name, sig);
    }
}

void *ocerz_bridge_host_library(const char *install_name)
{
    const OcerzApiLibrary *api = ocerz_apidb_library(install_name);
    if (!api)
        return NULL;
    BrLib *lib = br_lib(api);
    if (!lib)
        return NULL;
    void *h = lib->handle;
    if (h)
        return h;

    pthread_mutex_lock(&g_br_host_lock);
    h = lib->handle;
    if (!h) {
        if (strcmp(install_name, OCERZ_BRIDGE_LIBSYSTEM) == 0) {
            h = RTLD_DEFAULT;
        } else {
            static struct sigaction before[NSIG];
            for (int sig = 1; sig < NSIG; sig++)
                sigaction(sig, NULL, &before[sig]);
            if (strstr(install_name, ".framework/"))
                br_identify_corefoundation();
            h = g_br_host_open ? g_br_host_open(install_name) : NULL;
            if (!h)
                h = dlopen(install_name, RTLD_LAZY | RTLD_LOCAL | RTLD_NOLOAD);
            if (!h)
                h = dlopen(install_name, RTLD_LAZY | RTLD_LOCAL);
            if (h)
                br_note_stolen_signals(before, install_name);
            if (h && strstr(install_name, "/AppKit.framework/"))
                br_appkit_compat();
            if (!h)
                OCERZ_LOG("bridge: host library %s will not open: %s\n", install_name, dlerror());
        }
        if (h)
            lib->handle = h;
    }
    pthread_mutex_unlock(&g_br_host_lock);
    return h;
}

/*
 * A program that embeds ocerz may answer a symbol itself, ahead of the
 * library.  Rebinding the embedder's own imports changes nothing here, since a
 * bridged call reaches the host only through this lookup.
 */
static void *(*g_br_host_sym)(const char *host_sym);

void ocerz_bridge_set_host_symbol(void *(*sym)(const char *host_sym))
{
    g_br_host_sym = sym;
}

void *ocerz_bridge_host_symbol(const char *install_name, const char *host_sym)
{
    if (!host_sym)
        return NULL;
    void *own = g_br_host_sym ? g_br_host_sym(host_sym) : NULL;
    if (own)
        return own;
    void *h = ocerz_bridge_host_library(install_name);
    return h ? dlsym(h, host_sym) : NULL;
}

/* The guest stack slot System V passes argument argpos in, counted from the
   first above the return address, or -1 when it has a register or a structure
   passed by value comes before it. */
static int br_stack_slot(const OcerzAbiSig *sig, int argpos)
{
    if (argpos < 0 || argpos >= sig->nargs || sig->arg[argpos] != 'p' || sig->ret == '{')
        return -1;
    int ints = 0, fps = 0, slot = 0;
    for (int i = 0; i <= argpos; i++) {
        if (sig->arg[i] == '{' || sig->arg[i] == 'D')
            return -1;
        int fp = sig->arg[i] == 'f' || sig->arg[i] == 'd';
        int spilled = fp ? ++fps > 8 : ++ints > 6;
        if (i == argpos)
            return spilled ? slot : -1;
        slot += spilled;
    }
    return -1;
}

static int br_int_register(const OcerzAbiSig *sig, int argpos)
{
    static const int regs[6] = { OCERZ_RDI, OCERZ_RSI, OCERZ_RDX, OCERZ_RCX, OCERZ_R8, OCERZ_R9 };
    if (argpos < 0 || argpos >= sig->nargs || sig->arg[argpos] != 'p' || sig->ret == '{')
        return -1;
    int n = 0;
    for (int i = 0; i < argpos; i++) {
        if (sig->arg[i] == '{')
            return -1;
        if (sig->arg[i] != 'f' && sig->arg[i] != 'd')
            n++;
    }
    return n < 6 ? regs[n] : -1;
}

static int br_bind_structs(const OcerzApiLibrary *api, const OcerzApiEntry *e,
                           struct OcerzBridgeFn *fn)
{
    for (int k = 0; k < e->nstructs && k < OCERZ_APIDB_STRUCT_ARGS; k++) {
        const OcerzApiStructArg *a = &e->structs[k];
        BrStructBinding *b = &fn->structs[k];
        b->argpos = a->argpos;
        b->shape = a->shape;
        b->reg = br_int_register(&fn->parsed, a->argpos);
        b->slot = b->reg < 0 ? br_stack_slot(&fn->parsed, a->argpos) : -1;
        if (b->reg < 0 && b->slot < 0) {
            OCERZ_LOG("bridge: %s converts a %s in argument %d, which its signature %s does not place"
                      " in a register or a stack slot\n", fn->sym, a->shape, a->argpos, fn->sig);
            return 0;
        }
        int n = 0;
        for (int s = 0; s < api->nshapes; s++)
            n += strcmp(api->shapes[s].name, a->shape) == 0;
        if (n == 0) {
            OCERZ_LOG("bridge: %s converts a %s, which %s describes in no version\n", fn->sym,
                      a->shape, api->path);
            return 0;
        }
        const OcerzApiShape **versions = calloc((size_t)n, sizeof *versions);
        if (!versions)
            return 0;
        n = 0;
        for (int s = 0; s < api->nshapes; s++)
            if (strcmp(api->shapes[s].name, a->shape) == 0)
                versions[n++] = &api->shapes[s];
        b->versions = versions;
        b->nversions = n;
        fn->nstructs = k + 1;
    }
    return 1;
}

static int br_bind_inplace(const OcerzApiEntry *e, struct OcerzBridgeFn *fn)
{
    for (int k = 0; k < e->ninplace && k < OCERZ_APIDB_INPLACE; k++) {
        BrInplaceBinding *b = &fn->inplace[k];
        b->reg = br_int_register(&fn->parsed, e->inplace[k].argpos);
        b->offset = e->inplace[k].offset;
        b->sig = e->inplace[k].sig;
        if (b->reg < 0) {
            OCERZ_LOG("bridge: %s converts a function in argument %d in place, which its signature %s"
                      " does not place in a register\n", fn->sym, e->inplace[k].argpos, fn->sig);
            return 0;
        }
        fn->ninplace = k + 1;
    }
    return 1;
}

/* The host calls that can wait in the kernel until a signal interrupts them, by name before any $ variant.  XNU
 * restarts the first kind when the handler asked for SA_RESTART; the others return EINTR (poll, select, kevent, the
 * sleeps) or a spurious wakeup (pthread_cond_wait) whatever it asked. */
enum { BR_WAITS_NOT, BR_WAITS, BR_WAITS_RESTART };
static int br_waits(const char *host)
{
    static const char *const restart[] = { "read", "write", "readv", "writev", "pread", "pwrite", "recv", "recvfrom",
                                           "recvmsg", "send", "sendto", "sendmsg", "accept", "wait", "waitpid",
                                           "wait3", "wait4", NULL };
    static const char *const waits[] = { "poll", "select", "pselect", "kevent", "kevent64", "nanosleep", "usleep",
                                         "sleep", "pause", "sigsuspend", "sem_wait", "connect", "flock", "fcntl",
                                         "msgrcv", "msgsnd", "pthread_cond_wait", "pthread_cond_timedwait", NULL };
    size_t n = host ? strcspn(host, "$") : 0;
    for (int k = 0; n && restart[k]; k++)
        if (strlen(restart[k]) == n && !strncmp(host, restart[k], n))
            return BR_WAITS_RESTART;
    for (int k = 0; n && waits[k]; k++)
        if (strlen(waits[k]) == n && !strncmp(host, waits[k], n))
            return BR_WAITS;
    return BR_WAITS_NOT;
}

static struct OcerzBridgeFn *br_make(const OcerzApiLibrary *api, const OcerzApiEntry *e)
{
    struct OcerzBridgeFn *fn = calloc(1, sizeof *fn);
    if (!fn)
        return NULL;
    fn->lib = api->install_name;
    fn->sym = e->export_name;

    if (e->kind == OCERZ_API_SPECIAL) {
        fn->special = br_handler(e->handler);
        if (!fn->special) {
            OCERZ_LOG("bridge: %s asks for the handler %s, which ocerz does not have\n", fn->sym,
                      e->handler);
            free(fn);
            return NULL;
        }
    } else {
        fn->host = e->host;
        fn->sig = e->sig;
        fn->addr = ocerz_bridge_host_symbol(api->install_name, e->host);
        if (!fn->addr) {
            OCERZ_LOG("bridge: %s wants host %s, which does not resolve\n", fn->sym, fn->host);
            free(fn);
            return NULL;
        }
        if (ocerz_abi_parse(fn->sig, &fn->parsed) != OCERZ_OK) {
            OCERZ_LOG("bridge: %s is declared %s, which the abi engine will not take\n",
                      fn->sym, fn->sig ? fn->sig : "(nothing)");
            free(fn);
            return NULL;
        }
        if (!br_bind_structs(api, e, fn) || !br_bind_inplace(e, fn)) {
            for (int k = 0; k < OCERZ_APIDB_STRUCT_ARGS; k++)
                free((void *)fn->structs[k].versions);
            free(fn);
            return NULL;
        }
        fn->register_only = ocerz_abi_register_only(&fn->parsed);
        fn->waits = br_waits(fn->host);
        fn->cancels = fn->waits && !strstr(fn->sym, "$NOCANCEL") && !(fn->host && strstr(fn->host, "$NOCANCEL"));
    }
    fn->next = g_br_made;
    g_br_made = fn;
    return fn;
}

const struct OcerzBridgeFn *ocerz_bridge_lookup(const char *lib, const char *sym)
{
    if (!lib || !sym)
        return NULL;
    const OcerzApiLibrary *api = ocerz_apidb_library(lib);
    const OcerzApiEntry *e = ocerz_apidb_find(api, sym);
    if (!e || (e->kind != OCERZ_API_FN && e->kind != OCERZ_API_SPECIAL))
        return NULL;
    BrLib *bl = br_lib(api);
    if (!bl)
        return NULL;

    struct OcerzBridgeFn *_Atomic *slot = &bl->fns[e - api->entries];
    struct OcerzBridgeFn *fn = *slot;
    if (!fn) {
        pthread_mutex_lock(&g_br_fn_lock);
        fn = *slot;
        if (!fn) {
            fn = br_make(api, e);
            if (!fn)
                fn = BR_NONE;
            *slot = fn;
        }
        pthread_mutex_unlock(&g_br_fn_lock);
    }
    return fn == BR_NONE ? NULL : fn;
}

static __thread struct OcerzBridgeFrame g_br_frame;

const struct OcerzBridgeFrame *ocerz_bridge_in_flight(void)
{
    return g_br_frame.depth > 0 ? &g_br_frame : NULL;
}

static _Atomic uint64_t g_br_levels;

static uint64_t br_new_level(void)
{
    return atomic_fetch_add(&g_br_levels, 1) + 1;
}

void ocerz_bridge_guest_enter(struct OcerzBridgeFrame *saved)
{
    struct OcerzBridgeFrame *frame = &g_br_frame;
    *saved = *frame;
    memset(frame, 0, sizeof *frame);
    frame->around = saved;
    frame->level = br_new_level();
}

uint64_t ocerz_bridge_level(void)
{
    struct OcerzBridgeFrame *frame = &g_br_frame;
    if (frame->level == 0)
        frame->level = br_new_level();
    return frame->level;
}

const struct OcerzBridgeFrame *ocerz_bridge_callback_frame(void)
{
    return g_br_frame.around;
}

void ocerz_bridge_postfork_child(void)
{
    pthread_mutex_t fresh = PTHREAD_MUTEX_INITIALIZER;
    g_br_libs_lock = fresh;
    g_br_fn_lock = fresh;
    g_br_host_lock = fresh;
}

void ocerz_bridge_guest_leave(const struct OcerzBridgeFrame *saved)
{
    g_br_frame = *saved;
}

void ocerz_bridge_raise(struct OcerzBridgeFrame *outer, const char *lib, const char *sym,
                        const char *sig, const void *host_fn)
{
    *outer = g_br_frame;
    g_br_frame.lib = lib;
    g_br_frame.sym = sym;
    g_br_frame.sig = sig;
    g_br_frame.host_fn = host_fn;
    g_br_frame.depth = outer->depth + 1;
}

void ocerz_bridge_lower(const struct OcerzBridgeFrame *outer)
{
    g_br_frame = *outer;
}

const int *ocerz_bridge_depth_ptr(void)
{
    return &g_br_frame.depth;
}

static int br_logging(void)
{
    static int en = -1;
    if (en < 0) {
        const char *e = getenv("OCERZ_BRIDGELOG");
        en = e ? (atoi(e) >= 2 ? 2 : 1) : 0;
    }
    return en;
}

static void br_convert_structs(const struct OcerzBridgeFn *fn, OcerzCPU *cpu,
                               uint64_t copies[OCERZ_APIDB_STRUCT_ARGS][OCERZ_APIDB_SHAPE_WORDS])
{
    for (int k = 0; k < fn->nstructs; k++) {
        const BrStructBinding *b = &fn->structs[k];
        uint64_t at = b->reg < 0 ? cpu->gpr[OCERZ_RSP] + 8 + 8 * (uint64_t)b->slot : 0;
        uint64_t gptr = b->reg < 0 ? ocerz_ld(at, 8) : cpu->gpr[b->reg];
        if (!gptr || !ocerz_abi_is_guest_code(gptr))
            continue;
        uint64_t version = ocerz_ld(gptr, 8);
        const OcerzApiShape *shape = NULL;
        for (int i = 0; i < b->nversions && !shape; i++)
            if (b->versions[i]->version == version)
                shape = b->versions[i];
        for (int i = 0; i < b->nversions && !shape; i++)
            if (b->versions[i]->version == (uint32_t)version)
                shape = b->versions[i];
        if (!shape) {
            fprintf(stderr, "ocerz: bridge: %s was handed a %s of version %llu, which ocerz cannot convert\n",
                    fn->sym, b->shape, (unsigned long long)version);
            exit(OCERZ_BRIDGE_UNIMPL_EXIT);
        }
        for (int w = 0; w < shape->words; w++) {
            uint64_t v = ocerz_ld(gptr + 8 * (uint64_t)w, 8);
            if (shape->word[w] && ocerz_abi_callback_convert(v, shape->word[w], &v) != OCERZ_OK) {
                fprintf(stderr, "ocerz: bridge: %s could not bind guest function %#llx in word %d of its %s\n",
                        fn->sym, (unsigned long long)ocerz_ld(gptr + 8 * (uint64_t)w, 8), w, shape->name);
                exit(OCERZ_BRIDGE_UNIMPL_EXIT);
            }
            copies[k][w] = v;
        }
        if (b->reg < 0)
            ocerz_st(at, 8, ocerz_h2g(copies[k]));
        else
            cpu->gpr[b->reg] = ocerz_h2g(copies[k]);
    }
}

typedef struct BrInplaceSwap {
    uint64_t at;
    uint64_t guest;
    uint64_t native;
} BrInplaceSwap;

static int br_convert_inplace(const struct OcerzBridgeFn *fn, OcerzCPU *cpu,
                              BrInplaceSwap swaps[OCERZ_APIDB_INPLACE])
{
    int n = 0;
    for (int k = 0; k < fn->ninplace; k++) {
        const BrInplaceBinding *b = &fn->inplace[k];
        uint64_t base = cpu->gpr[b->reg];
        if (!base)
            continue;
        uint64_t at = base + b->offset;
        uint64_t guest = ocerz_ld(at, 8);
        uint64_t native = guest;
        if (!guest || !ocerz_abi_is_guest_code(guest))
            continue;
        if (ocerz_abi_callback_convert(guest, b->sig, &native) != OCERZ_OK) {
            fprintf(stderr, "ocerz: bridge: %s could not bind guest function %#llx, %u bytes into its"
                    " argument\n", fn->sym, (unsigned long long)guest, b->offset);
            exit(OCERZ_BRIDGE_UNIMPL_EXIT);
        }
        ocerz_st(at, 8, native);
        swaps[n].at = at;
        swaps[n].guest = guest;
        swaps[n].native = native;
        n++;
    }
    return n;
}

__attribute__((noinline))
static int br_cross_structs(const struct OcerzBridgeFn *fn, OcerzCPU *cpu)
{
    struct OcerzBridgeFrame outer;
    uint64_t copies[OCERZ_APIDB_STRUCT_ARGS][OCERZ_APIDB_SHAPE_WORDS];
    BrInplaceSwap swaps[OCERZ_APIDB_INPLACE];

    ocerz_bridge_raise(&outer, fn->lib, fn->sym, fn->sig, fn->addr);
    br_convert_structs(fn, cpu, copies);
    int nswaps = br_convert_inplace(fn, cpu, swaps);
    int rc = ocerz_abi_perform(&fn->parsed, fn->addr, cpu);
    for (int k = 0; k < nswaps; k++)
        if (ocerz_ld(swaps[k].at, 8) == swaps[k].native)
            ocerz_st(swaps[k].at, 8, swaps[k].guest);
    ocerz_bridge_lower(&outer);
    return rc;
}

/* An argument as text when it points at a printable C string (a path, a
   name), else "", read with vm_read_overwrite so a non-pointer cannot fault. */
static const char *br_trace_str(uint64_t a, char out[320])
{
    char raw[300];
    vm_size_t got = 0;
    out[0] = 0;
    if (a < 0x10000 || vm_read_overwrite(mach_task_self(), (vm_address_t)(uintptr_t)ocerz_g2h(a), sizeof raw,
                                         (vm_address_t)(uintptr_t)raw, &got) != KERN_SUCCESS)
        return out;
    size_t n = 0;
    while (n < got && raw[n] >= 0x20 && raw[n] < 0x7f) n++;
    if (n >= 2 && n < got && raw[n] == 0)
        snprintf(out, 320, " \"%.*s\"", (int)n, raw);
    return out;
}

/* OCERZ_BRIDGELOG_MATCH="CFBundle|stat" traces only the calls whose name
   contains one of the words, with the first three arguments (the first two
   also as text when they point at a C string), the result and the caller: a
   trace of a few APIs without slowing a game to a crawl.  OCERZ_TRACE_CHAIN
   adds the guest frame-pointer chain.  The words are split once. */
#define BR_TRACE_WORDS 16
static int br_trace_wanted(const char *sym)
{
    static int ready;
    static int nwords;
    static char buf[256];
    static const char *words[BR_TRACE_WORDS];
    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) {
        static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&lock);
        if (!ready) {
            const char *m = getenv("OCERZ_BRIDGELOG_MATCH");
            if (m) {
                strlcpy(buf, m, sizeof buf);
                char *save = NULL;
                for (char *w = strtok_r(buf, "|", &save); w && nwords < BR_TRACE_WORDS; w = strtok_r(NULL, "|", &save))
                    words[nwords++] = w;
            }
            __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&lock);
    }
    for (int k = 0; sym && k < nwords; k++)
        if (strstr(sym, words[k]))
            return 1;
    return 0;
}
#define ENV_TRACE_CHAIN() ({ static int on_ = -1; if (on_ < 0) on_ = getenv("OCERZ_TRACE_CHAIN") != NULL; on_; })

static int br_cross(const struct OcerzBridgeFn *fn, OcerzCPU *cpu)
{
    if (fn->nstructs || fn->ninplace)
        return br_cross_structs(fn, cpu);

    struct OcerzBridgeFrame *frame = &g_br_frame;
    struct OcerzBridgeFrame outer = *frame;
    frame->lib = fn->lib;
    frame->sym = fn->sym;
    frame->sig = fn->sig;
    frame->host_fn = fn->addr;
    frame->depth = outer.depth + 1;
    int rc = fn->register_only ? ocerz_abi_perform_registers(&fn->parsed, fn->addr, cpu)
                               : ocerz_abi_perform(&fn->parsed, fn->addr, cpu);
    *frame = outer;
    return rc;
}

/* A call that can wait in the kernel, as native mode's ulock wait is (br_ulock): a guest signal that lands after the
 * guest's last crossing and before the wait reaches the kernel is only marked pending, and its handler would wait
 * for the call to end, as would one whose host handler restarted the wait.  The wait is marked kickable once a guest
 * signal is pending, the unstick monitor (vm.c) interrupts it, and br_settle runs the handler.  A read or the like
 * that comes back EINTR, when every pending handler asked for SA_RESTART, is made again instead: the guest goes
 * back onto the bridge trap with its arguments and return address, where the handler's sigreturn lands, as the
 * cache-mode syscall goes back onto its syscall instruction. */
static int br_cross_waiting(const struct OcerzBridgeFn *fn, OcerzCPU *cpu)
{
    uint64_t gpr[16], rip = cpu->rip;
    memcpy(gpr, cpu->gpr, sizeof gpr);
    ocerz_unstick_start();
    cpu->block_sigonly = 1;
    __atomic_store_n(&cpu->block_since_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), __ATOMIC_SEQ_CST);
    int rc, restart = 0;
    if (fn->waits == BR_WAITS_RESTART && (__atomic_load_n(&cpu->sig_pending, __ATOMIC_SEQ_CST) & ~cpu->sig_mask) &&
        ocerz_signals_restart(cpu)) {
        rc = OCERZ_STEP_OK;   /* the handler first, then the call */
        restart = 1;
    } else {
        /* The one place a guest thread can be cancelled: the host's state is enabled for this call alone. */
        struct OcerzCancelScope scope;
        int cancel = fn->cancels && ocerz_sys_cancel_enabled();
        if (cancel)
            ocerz_sys_cancel_open(cpu->vm, cpu, &scope);
        rc = br_cross(fn, cpu);
        if (cancel) {
            int e = errno;
            ocerz_sys_cancel_close(&scope);
            errno = e;
        }
        restart = rc == OCERZ_STEP_OK && fn->waits == BR_WAITS_RESTART && (int32_t)cpu->gpr[OCERZ_RAX] == -1 &&
                  errno == EINTR && ocerz_signals_restart(cpu);
    }
    __atomic_store_n(&cpu->block_since_ns, 0, __ATOMIC_SEQ_CST);
    cpu->block_sigonly = 0;
    if (restart) {
        memcpy(cpu->gpr, gpr, sizeof gpr);
        cpu->rip = rip;
    }
    return rc;
}

int ocerz_bridge_invoke(struct OcerzVM *vm, OcerzCPU *cpu, const struct OcerzBridgeFn *fn)
{
    if (!fn)
        return OCERZ_STEP_FATAL;

    ((struct OcerzBridgeFn *)fn)->calls++;

    if (br_logging())
        fprintf(stderr, "ocerz: BRIDGELOG[%d] %s %s %s from %#llx rdi=%#llx\n", (int)getpid(),
                fn->lib, fn->sym, fn->sig ? fn->sig : "(nothing)",
                (unsigned long long)ocerz_ld(cpu->gpr[OCERZ_RSP], 8), (unsigned long long)cpu->gpr[OCERZ_RDI]);

    int traced = br_trace_wanted(fn->sym);
    uint64_t a0 = cpu->gpr[OCERZ_RDI], a1 = cpu->gpr[OCERZ_RSI], a2 = cpu->gpr[OCERZ_RDX];
    uint64_t caller = traced ? ocerz_ld(cpu->gpr[OCERZ_RSP], 8) : 0, fp = cpu->gpr[OCERZ_RBP];
    char ts0[320], ts1[320];
    if (traced) {
        br_trace_str(a0, ts0);
        br_trace_str(a1, ts1);
    }

    int rc = fn->special ? fn->special(vm, cpu) : fn->waits ? br_cross_waiting(fn, cpu) : br_cross(fn, cpu);
    if (rc == OCERZ_STEP_OK && !fn->special)
        rc = br_settle(vm, cpu);
    if (br_logging() == 2)
        fprintf(stderr, "ocerz: BRIDGERET[%d] %s rax=%#llx rdx=%#llx rc=%d\n", (int)getpid(), fn->sym,
                (unsigned long long)cpu->gpr[OCERZ_RAX], (unsigned long long)cpu->gpr[OCERZ_RDX], rc);
    if (traced) {
        fprintf(stderr, "ocerz: TRACE %s(%#llx%s, %#llx%s, %#llx) -> %#llx from %#llx\n", fn->sym,
                (unsigned long long)a0, ts0, (unsigned long long)a1, ts1, (unsigned long long)a2,
                (unsigned long long)cpu->gpr[OCERZ_RAX], (unsigned long long)caller);
        if (ENV_TRACE_CHAIN()) {
            fprintf(stderr, "ocerz:   chain:");
            for (int d = 0; d < 12 && fp >= ocerz_arena_lo && fp < ocerz_arena_hi; d++) {
                fprintf(stderr, " %#llx", (unsigned long long)ocerz_ld(fp + 8, 8));
                fp = ocerz_ld(fp, 8);
            }
            fprintf(stderr, "\n");
        }
    }
    return rc;
}

static int br_row_cmp(const void *a, const void *b)
{
    uint64_t x = (*(const struct OcerzBridgeFn *const *)a)->calls;
    uint64_t y = (*(const struct OcerzBridgeFn *const *)b)->calls;
    return x < y ? 1 : x > y ? -1 : 0;
}

void ocerz_bridge_report(void)
{
    int made = 0;
    for (const struct OcerzBridgeFn *f = g_br_made; f; f = f->next)
        made++;
    int declared = 0;
    for (const BrLib *l = g_br_libs; l; l = l->next)
        for (int i = 0; i < l->api->nentries; i++)
            declared += l->api->entries[i].kind == OCERZ_API_FN ||
                        l->api->entries[i].kind == OCERZ_API_SPECIAL;

    const struct OcerzBridgeFn **rows = calloc(made ? (size_t)made : 1, sizeof *rows);
    uint64_t total = 0;
    int used = 0;
    int n = 0;
    for (const struct OcerzBridgeFn *f = g_br_made; f && rows && n < made; f = f->next) {
        rows[n++] = f;
        total += f->calls;
        if (f->calls)
            used++;
    }
    if (rows && n > 1)
        qsort(rows, (size_t)n, sizeof rows[0], br_row_cmp);

    fprintf(stderr, "ocerz: BRIDGESTAT[%d] crossings=%llu over %d of %d bridged export(s)\n",
            (int)getpid(), (unsigned long long)total, used, declared);
    uint64_t in_block = 0, trapped = 0;
    ocerz_vdylib_ways(&in_block, &trapped);
    fprintf(stderr, "ocerz: BRIDGESTAT[%d] stubs entered from inside a translated block: %llu, by the trap: %llu\n",
            (int)getpid(), (unsigned long long)in_block, (unsigned long long)trapped);
    for (int i = 0; rows && i < used; i++)
        fprintf(stderr, "ocerz: BRIDGESTAT[%d]   #%2d %-26s %14llu  %6.2f%%\n",
                (int)getpid(), i + 1, rows[i]->sym, (unsigned long long)rows[i]->calls,
                total ? 100.0 * (double)rows[i]->calls / (double)total : 0.0);
    free(rows);
}
