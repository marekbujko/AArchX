# Reference

## Command line

```text
usage: ocerz [-v] [-trace] [-strace] [-no-jit] [-native|-cache] [-fex] [-path file] [--] program [args...]
       ocerz -check program
       ocerz -report [flags] program [args...]
       ocerz version
```

| Option | Effect |
| --- | --- |
| `-v` | more logging: the mode, the arena, the shared cache, image loads, the JIT arena |
| `-trace` | trace guest instructions |
| `-strace` | trace guest system calls |
| `-no-jit` | interpret this process only, without translating |
| `-native` | bind the guest against native arm64 frameworks instead of the x86 shared cache |
| `-cache` | bind the guest against Apple's x86-64 shared cache; the default |
| `-fex` | run the guest's code on FEXCore, FEX-Emu's translator, instead of AArchX's own (experimental, see [Modes](modes.md#fexcore--fex)) |
| `-check` | load and bind the program as native mode would, run none of it, and say how each import will be answered; exits 0, 1 when some imports are stubs, 71 when native mode would refuse it (see [Native mode](native-mode.md#will-a-program-run)) |
| `-report` | run the program as the flags after it say and write a field report to the Desktop: this Mac, the AArchX build, the program, `-check` for an x86_64 one, how the run ended and everything ocerz printed, with the user's name and home folder taken out (see [Troubleshooting](troubleshooting.md#sending-a-report)); `OCERZ_REPORT_DIR` writes it elsewhere |
| `-path file` | load `file`, and keep every following argument for the guest |
| `--` | end of AArchX's own options |
| `version` | print the name and version |

The binary is named `ocerz`, which is what the project was called before it was
renamed to AArchX. The source tree, the symbols and the environment variables
still carry that name.

## Environment

These are the variables meant to be used. The source defines roughly three
hundred more, nearly all of them switches that turn one optimisation or one
diagnostic on or off while a bug is being narrowed down; they are documented
where they are read.

### Choosing what runs

| Variable | Effect |
| --- | --- |
| `OCERZ_MODE=native\|cache` | pick the mode when no flag does. This is how a program's children inherit it. An unrecognised value is refused rather than ignored. |
| `OCERZ_NOJIT=1` | interpret the whole process tree |
| `OCERZ_NOJIT_EXE=<text>` | interpret only the processes whose command line matches |
| `OCERZ_APIDB=<dir>` | in native mode, read the API databases from this directory instead of `runtime/apis` beside the binary |
| `OCERZ_NATIVE_CACHE_SWIFT=1` | in native mode, take Swift libraries (the Swift runtime and overlays, Swift-only frameworks such as CryptoKit and Combine, and the Swift half of a framework such as Foundation) from this Mac's x86_64 shared cache and run them as guest code; off by default ([native mode](native-mode.md#swift-frameworks-from-the-x86_64-cache)) |
| `OCERZ_NATIVE_CACHE_SKIP=<a:b>` | with `OCERZ_NATIVE_CACHE_SWIFT=1`, never take an image of the cache whose path contains one of these colon-separated fragments |
| `OCERZ_CACHEGUEST_LOG=1\|2` | with `OCERZ_NATIVE_CACHE_SWIFT=1`, report each binding pass over the cache's images; 2 also lists every pointer into a native library the passes left alone |

### Process trees

Wine and Steam start many processes, and a setting is usually wanted in one of them only. Each of these picks processes by a substring of their command line, and the setting is inherited through every exec.

| Variable | Effect |
| --- | --- |
| `OCERZ_EXE_ENV="a.exe:K=V,K=V;b.exe:K=V"` | set variables only in the processes whose command line matches |
| `OCERZ_STRACE_EXE=<text>` | trace system calls only in the processes whose command line matches |
| `OCERZ_NOJIT_EXE=<text>` | interpret only the processes whose command line matches |
| `OCERZ_STDERR_FILE=<file>` | append every process's standard error to one file |
| `OCERZ_ABORT_REPORT=1` | an abort names the host frames it came from and the guest instruction its thread was at |

### Keeping translations

Translated code is kept on disk and shared between processes: a block that one
process has translated is loaded, not translated again, by any process that
needs it later, in the same session or the next. Only code that sits at the
same address every run is kept, which is all of it under Wine and the system
libraries otherwise. The stores live under `~/Library/Caches/ocerz`, one
directory for each build of ocerz and set of `OCERZ_` variables; a Steam session
fills about 2 GB. A store that reaches its limit is emptied and started again by
the next process that finds no other process using it. Directories of other
builds are removed after a day, or sooner while they add up to more than 2 GB.
Each directory also keeps a 1 MB filter of the names the shared cache defines
weakly, which a process binding a C++ library would otherwise build for itself.

In native mode the store also keeps the API databases a launch parsed and the
system libraries it built from them, and the next launch reads those back
instead of building them again; the libraries are built afresh after each
restart of the Mac. Native mode keeps the translations of the program itself
only with `OCERZ_TCACHE_NATIVE=1` for now.

| Variable | Effect |
| --- | --- |
| `OCERZ_TCACHE=off` | translate everything afresh and keep nothing |
| `OCERZ_TCACHE_DIR=<dir>` | keep the stores under this directory instead |
| `OCERZ_TCACHE_MAX_MB=<n>` | the size at which a store stops growing (4096 by default) |
| `OCERZ_TCACHE_MIN_FREE_MB=<n>` | free space the cache leaves on its disk: it stops writing below this, takes at most half of what is free above it, and clears its stores when the disk is already under it (10240 by default) |
| `OCERZ_TCACHE_LOG=1\|<file>` | print, for each process, how many blocks it loaded and stored |
| `OCERZ_TCACHE_NATIVE=1` | in native mode, keep the program's translations too, as cache mode does |
| `OCERZ_TCACHE=verify` | a check, not for use: translate everything anyway and compare each block with the stored one |
| `OCERZ_TCACHE=roundtrip` | a check, not for use: store nothing, but move every translation to a new address and report anything in it that still pointed at the old one |

### Keeping the shared cache mapped

A program that uses the system libraries maps the x86 shared cache's files
first. That takes a few milliseconds when no other process has them mapped
(more on a busy Mac) and a tenth of a millisecond when one has. So the first
such launch starts `ocerz -hold-cache`, a small process that maps the files
read-only, reads none of them, and quits once no launch has come for ten
minutes or macOS has replaced the cache. It shows up in Activity Monitor while
it runs. Later launches find it through a lock file in the user's temporary
directory.

| Variable | Effect |
| --- | --- |
| `OCERZ_NO_CACHE_HOLDER=1` | start no holder |
| `OCERZ_CACHE_HOLDER_IDLE=<seconds>` | how long a holder waits for the next launch (600 by default) |

### Memory ordering

x86 has a stronger memory model than arm64. A program that never creates a
thread, forks, or maps shared memory cannot observe the difference, so AArchX
runs it with plain loads and stores; the first time it does any of those,
ordered forms are used from then on. A mapping the kernel hands the program
counts as shared memory only when another process can see it: a private one,
like the buffers the system's logging library maps into nearly every program,
leaves memory plain.

Apple's processors can keep x86's order themselves, one thread at a time
(`thread_set_x86_64_compat`). When every thread that runs x86 code gets it, the
ordered forms are plain loads and stores again and only locked instructions
stay atomic. macOS grants it only to a program holding the restricted
`com.apple.developer.cross-architecture-support` entitlement, which needs a
developer team's signature and a provisioning profile in an application bundle;
without it the request is refused and ordering stays in translated code. `-v`
prints `hardware TSO: on` or `hardware TSO: off (...)`. An unsigned or ad-hoc
signed ocerz is refused (`off (kr=5)`) and runs exactly as before.

To sign an ocerz that gets it, with a developer team whose provisioning profile
grants `com.apple.developer.cross-architecture-support` (or the `-unmanaged`
variant):

1. Make a bundle: `AArchX.app/Contents/MacOS/ocerz`, `AArchX.app/Contents/Info.plist`
   with `CFBundleExecutable` = `ocerz`, `CFBundlePackageType` = `APPL` and
   `CFBundleIdentifier` = the App ID the profile is for, and the profile copied
   to `AArchX.app/Contents/embedded.provisionprofile`.
2. Write an entitlements file with the cross-architecture key the profile grants
   (only that one: claiming an entitlement the profile does not grant gets the
   program killed at launch), `com.apple.application-identifier` =
   `TEAMID.bundle.id` and `com.apple.developer.team-identifier` = `TEAMID`.
   `security cms -D -i profile.provisionprofile` shows what the profile grants.
3. `codesign --force --sign "<identity>" --entitlements ocerz.entitlements AArchX.app`
4. ocerz looks for `runtime/` next to its own executable. Run the bundled one
   with `OCERZ_APIDB=<install>/runtime/apis`, or copy `runtime/` into
   `Contents/MacOS/` before signing.
5. Check: `AArchX.app/Contents/MacOS/ocerz -v <threaded program>` prints
   `hardware TSO: on`; `tests/dynamic/hw_tso.c` built for x86_64 and run with
   `count` prints 0; then run `make check` with that ocerz. The granted path has
   never run on a signed build, and the same entitlement may change the
   process's page size, which ocerz assumes to be 16 KB.

| Variable | Effect |
| --- | --- |
| `OCERZ_NO_HW_TSO=1` | never ask for the processor's ordering |
| `OCERZ_PRETEND_HW_TSO=1` | unsafe, for measuring only: act as if every thread had the processor's ordering; threaded programs can compute wrong results |
| `OCERZ_NO_PLAIN_MEM=1` | use ordered forms from the start |
| `OCERZ_NO_REMAP_PLAIN=1` | use ordered forms once any mapping the kernel hands the program has to be moved into guest memory, private or not, as before 2026-10-09 |
| `OCERZ_TSO_STRICT=1` | order stack-relative accesses too |
| `OCERZ_TSO_VECTOR=1` | order SSE loads and stores too, which costs a great deal |
| `OCERZ_TSO_NARROW=1` | order `movd` and `movq` loads and stores; `=2` orders every SSE access of 8 bytes or fewer |
| `OCERZ_NO_DEP_PLAIN=1` | make every scalar load an acquire, including one whose next load is addressed through what it loaded |
| `OCERZ_NO_DEP_WIDE=1` | leave such a load plain only when it is a `mov` and the next load is a `mov` addressed through the same register, unchanged, as before 2026-11-15; `gs` loads are ordered again too |
| `OCERZ_NO_TLS_PLAIN=1` | order loads through `gs`, the thread's own block |
| `OCERZ_DEP_PLAIN_LOG=1` | name each load left plain and the load that orders it, as they are translated |
| `OCERZ_DEP_PLAIN_CHECK=1` | after translating a block, report any load left plain that has no acquire load after it in the code the block was given (a debugging aid; the test suite runs it) |

### Turning off what makes it fast

Each of these makes AArchX slower and is useful only for narrowing down a
suspected miscompilation: if a program misbehaves and one of these fixes it, the
bug is in what that switch controls.

| Variable | Effect |
| --- | --- |
| `OCERZ_NO_AFP=1` | check NaN results in translated code even where the processor can produce x86's NaNs itself |
| `OCERZ_NO_JIT_MMX=1` | run MMX instructions in the interpreter |
| `OCERZ_NO_HIGH8_ARITH=1` | run arithmetic, compares, moves and setcc on ah, ch, dh and bh in the interpreter, in 64-bit code as in 32-bit |
| `OCERZ_NO_ADC_NARROW=1` | run `adc` and `sbb` on an 8- or 16-bit register in the interpreter |
| `OCERZ_NO_BITCOUNT_FLAGS=1` | run a `tzcnt` or `lzcnt` whose carry or zero flag is read afterwards in the interpreter |
| `OCERZ_NO_INLINE_STRING=1` | run a `movs`, `stos` or `lods` without a `rep` prefix in the interpreter |
| `OCERZ_NO_SHIFT_CL_DEAD=1` | treat a shift or rotate by `cl` as reading every flag even when nothing after it reads one, which keeps the flags of the instruction before it alive |
| `OCERZ_NO_NARROW_LOGIC_NZCV=1` | keep the flags of an `and`, `or` or `xor` into an 8- or 16-bit register in the flag record instead of passing them straight to the jcc, setcc or cmov after it |
| `OCERZ_NO_SHIFT_CF_NZCV=1` | keep the carry of a shift by a constant in the flag record instead of testing the bit it moves out and passing that straight to the `jc`, `jnc`, `setc`, `adc` or `sbb` after it |
| `OCERZ_NO_SHIFT_MEM_IMM=1` | run a shift of memory by an immediate (`shr dword [ebp-0x3c], 2`) in the interpreter, in 64-bit code as in 32-bit |
| `OCERZ_NZCV_GAP=<n>` | hand a compare's flags straight to the setcc, cmov, adc, sbb or jcc reading them only across at most n instructions between (0 to 8, default 8; 3 was the limit before 2026-10-11) |
| `OCERZ_NO_NZCV_GAP_LOAD=1` | end the window at a load, instead of letting a load sit in it and building the flags again from the compare's record after it |
| `OCERZ_NO_ADC_CINC=1` | set the carry in a register and add it for an adc or sbb of an immediate whose carry comes straight from a compare, instead of one csinc after at most one add or sub |
| `OCERZ_NO_LEA32_GAP=1` | keep a lea of a 32-bit address (`lea edi, [ebx-8]`) in 64-bit code from sitting between a compare and the instructions taking its flags |
| `OCERZ_NO_XLIVE_SELF=1` | follow a block's jump back to its own start as any other edge when working out which flags are live there, which gives up with every flag live, instead of the least fixed point over the loop |
| `OCERZ_NO_INCDEC_LOOP=1` | leave a block that loops on itself through inc or dec and jz/jnz by a chained edge to its own start, instead of branching straight to its loop entry |
| `OCERZ_NO_XLIVE_KILL=1` | when working out which flags a successor block reads, decode it to its end and follow its exits, instead of stopping at the instruction by which it has written every flag |
| `OCERZ_NO_LAZY_RSP=1` | move rsp's register at every push, pop, call and ret of a call spliced into its caller, instead of leaving it where it was before the call and giving each stack access a fixed offset from it |
| `OCERZ_NO_FAST_LOW_GUARD=1` | in a Wine process, map every guest address with the general three-range check instead of the short form |
| `OCERZ_NO_WINE_LIM=1` | in a Wine process, test each address against 12 GB with a shift and a compare again, instead of comparing it with x29 (which then holds 12 GB) and laying out the side it was on when translated |
| `OCERZ_LOW_HOIST_SHARE=<n>` | in a Wine process, check an index register once per trip round a block when n of its memory operands share it (default 2; 3 before 2026-10-11), instead of at each operand |
| `OCERZ_WLIM_CHECK=1` | in a Wine process, trap before every guard whose x29 is not 12 GB (a debugging aid) |
| `OCERZ_NO_LOW_STACK_PTR=1` | in a Wine process, keep rsp's own value in its register and add the stack's offset on every stack access, instead of keeping the host address rsp points at and converting only when rsp is read or written as a value |
| `OCERZ_LOWSTACK_CHECK=1` | in a Wine process, trap before any instruction where the stack offset kept for rsp no longer matches rsp (a debugging aid) |
| `OCERZ_NO_WINE_BASE=1` | in a Wine process, guard every memory operand's whole address, instead of guarding its base register once for the operands after it in the block and putting the displacement in each access |
| `OCERZ_NO_LOW_NZCV_MEM=1` | in a Wine process, keep the flags of a compare with a memory operand in the flag record instead of passing them straight to the setcc or cmov after it |
| `OCERZ_LOW_TOP_GUARD=1` | in a Wine process, test every access for the top strip instead of learning which blocks reach it from their first fault there |
| `OCERZ_ALIGN_TEST_ALL=1` | test every ordered access for a 16-byte crossing instead of patching the sites that fault |
| `OCERZ_NO_LEAF_INPLACE=1` | call `strlen`, `memcpy` and the nine other string and memory routines the ordinary way instead of through AArchX's own arm64 versions |
| `OCERZ_NO_IND_SHARE=1` | give every indirect jump, indirect call and `ret` its own copy of the code that follows a miss in the site's cache, instead of one copy the blocks near it share |
| `OCERZ_NO_IND_WIDE=1` | after such a miss go straight to the probe of the block table, without the 65,536-entry table all sites share |
| `OCERZ_SPLIT=1` | put the body of every 64-bit block in a hot window, apart from its prologue, exit stubs and miss paths; `OCERZ_SPLIT=2` also translates the rest of a function with its first block. Off by default, and it turns the second tier off unless `OCERZ_TIER` is given too; a split block is not kept in the translation cache and its branches are not profiled |
| `OCERZ_TIER=0` | do not lay hot functions out a second time. By default a thread samples where the busy threads are and the functions found hot are translated again, their blocks together as split blocks in windows of their own. `OCERZ_TIER=2` also does it to every block the second time the dispatcher enters it, for tests. `OCERZ_TIER_LOG=1` prints the counts once a second and at exit, `2` every function laid out; `OCERZ_TIER_USEC=<n>` is the sampling interval in microseconds (500), `OCERZ_TIER_DELAY=<seconds>` and `OCERZ_TIER_START_FILE=<path>` hold the sampler back, `OCERZ_TIER_CALLS=0` lays out one function at a time, `OCERZ_TIER_KEEP_COVERED=1` also lays out a block that only repeats another's fall-through |
| `OCERZ_NO_IND_RET_SEAM=1` | an indirect call in a hot function's second translation returns to a branch over the lookup's miss path, as in the first. By default the code it returns to is chained right after its `blr` |
| `OCERZ_NO_CALL_SLOT_FOLD=1` | in the Wine layout a call through a rip-relative slot guards the slot's address at run time. By default the address is a constant and takes the constant's guard: none above 12 GB, an orr folded into the address below it |
| `OCERZ_NO_EPI_FOLD=1` | an `add rsp, N` right before a run of pops is an add of its own again. By default, when nothing reads its flags, the pops load N bytes above rsp and rsp moves once |
| `OCERZ_RET_NULL_TEST=1` | a 64-bit `ret` also tests the host return address it pops for zero, as it did before the return stack's bottom pair got a non-canonical guest address |
| `OCERZ_NO_MONO_CALL=1` | a call through a register or a table (`call [rax+0x18]`, a virtual method) is laid out in the second tier with its per-site cache as in the first. By default a site that has only reached one function compares the loaded target with it and calls it directly |
| `OCERZ_NO_SLOT_CALL=1` | a call through a rip-relative slot (`call [rip+x]`, a Windows import) always takes the per-site cache and hash probe. By default the target it loads is compared with what the slot held at translation, and while they agree the call is direct. `OCERZ_NO_SLOT_CHAIN=1` turns that off for jumps through a slot as well, and stops the flags a block leaves being judged by the function such a slot leads to |
| `OCERZ_NO_SEAM=1` | in a split block, keep the branch to the body that follows it and the word after a body that ends in a branch, instead of a nop and nothing |
| `OCERZ_SPLIT_PROBE=1` | with `OCERZ_SPLIT`, profile the branches of split blocks as those of any other block |
| `OCERZ_NO_LEA_LIT=1` | build the address a rip-relative `lea` gives in a scratch register and move it, instead of loading it from the literal pool into the destination |
| `OCERZ_LOWSPEC=1` | in Wine's layout, form the host address of an access through a register by setting the low window's bit, without testing which side of 12 GB the address is on; an access that meets an address above the window without that bit faults once, runs in the interpreter, and is translated with the test from then on (off by default, and only when the window's base is a single bit and what lies one base above the window could be reserved; `-v` says which). `OCERZ_LOWSPEC_LOG=1` prints every access learned |
| `OCERZ_NO_LEAF_LOW=1` | in the Wine layout, leave those routines to their translated x86 code (cache mode) or to the ordinary crossing (native mode) instead of handing AArchX's versions translated pointers |
| `OCERZ_NO_MEMFN_PLAIN=1` | translate the system's string and memory routines with ordered accesses when the rest of the process has them |
| `OCERZ_NO_FPB_DEFER=1` | check every floating-point result immediately instead of once per batch |
| `OCERZ_NO_FLIP=1` | no profile-driven retranslation of superblocks |
| `OCERZ_NO_FLIP_KEEP_RETIRE=1` | a superblock whose branches were all kept as they were keeps its probes (nops on the fall-through path) instead of being translated again without them |
| `OCERZ_NO_VENEER_UNCHAIN=1` | when a block is retired, leave chains that reach it through a veneer (the way far targets are chained) in place, as before 2026-10-11: after a write to guest code they reach the old translation |
| `OCERZ_FORCE_VENEER=1` | chain every block through a veneer, as only far targets are (for tests) |
| `OCERZ_NO_CHAIN_SYNC_BATCH=1` | after chaining a new block, flush each patched branch from the instruction cache with its own call, instead of one barrier pair for all of them |
| `OCERZ_LIVE_SCAN=1` | search the whole list of live blocks for one being retired whose index does not point back at it |
| `OCERZ_NO_MOVFUSE=1` | do not fold a `mov` into a following shift |
| `OCERZ_NO_BRIDGE_FASTCALL=1` | in native mode, reach every bridged call through the trap and the dispatcher instead of calling it from inside the translated block |
| `OCERZ_NO_LOW_BRIDGE_FASTCALL=1` | the same, but only in a Wine process's memory layout, where the call from inside the block is newer |
| `OCERZ_NO_CHEAP_CALLBACK=1` | when native code calls guest code, clear the host signal mask on every call and save it with the recovery point, as 0.8 did (three system calls a callback), instead of only on a thread's outermost guest call |
| `OCERZ_NO_OBJC_SEND_CACHE=1` | in native mode, decide every objc_msgSend in full (implementation, signature, selector checks) instead of reusing what the thread decided for the same class, selector and implementation |
| `OCERZ_NO_COMPACT=1` | keep every block's decoded instructions after translation |
| `OCERZ_NO_JIT_FLUSH=1` | when the translation arena fills, run everything translated after that in the interpreter instead of starting the arena again |
| `OCERZ_FORK_KEEPJIT=0` | a fork child drops the parent's translations and translates or loads what it runs again, as it always did before and still does on macOS before 27, where `OCERZ_FORK_KEEPJIT=1` keeps them |
| `OCERZ_NO_TCACHE_INSTALLER=1` | load the translations a program's earlier launches kept on the program's own thread, a batch after each block it misses, instead of on a thread of AArchX's that loads them ahead while the program runs |
| `OCERZ_NO_FLAT_LOADED=1` | answer a flat-namespace import, and `dlsym` with `RTLD_DEFAULT`, from every image of the shared cache before the program's own libraries, instead of from the loaded images in load order as dyld does; this also lets `dlsym` with a NULL handle search, where dyld refuses it |

### Native mode

| Variable | Effect |
| --- | --- |
| `OCERZ_BRIDGESTAT=1` | print how many times each bridged function was called, at exit, and how many of the calls were made from inside a translated block and how many through the trap |
| `OCERZ_BRIDGELOG=1` | name every bridged call as it happens, with the guest's return address and first argument |
| `OCERZ_NO_NATIVE_CHILDREN=1` | run the system tools a guest starts under AArchX as well; by default one that has an arm64 slice and is not a shell or launcher runs as itself |
| `OCERZ_NO_TSD_DTORS=1` | do not run the destructors of the guest's thread-specific data keys at thread exit |

### Diagnostics

| Variable | Effect |
| --- | --- |
| `OCERZ_DLPATH=1` | print every `dlopen` and `dlsym` failure with its reason; inherited by child processes, which `-v` is not |
| `OCERZ_PERFSTAT=1` | every 15 seconds and at exit, print block counts, the hottest blocks, where instructions went, and return-address stack misses split by cause with the `ret` sites that miss most |
| `OCERZ_FAULTLOG=1` | print the mapping state around every guest fault |
| `OCERZ_EXCLOG=1` | print every Objective-C and C++ exception with its throw site |
| `OCERZ_WILDLOG=1` | report indirect branches whose target is outside the guest address space |
| `OCERZ_JITLOCKLOG=1` | report JIT lock waits over three seconds, with the holder's state |
| `OCERZ_JITMEASURE=1` | after every 16,384 blocks translated, print how many there were and the time translating them took, in all and for shared-cache code |
| `OCERZ_NZCV_PROD_CHECK=1` | work out again, at every use, which instruction's flags each consumer takes, and stop with the difference if it disagrees with the table made before the block's liveness pass |
| `OCERZ_SUSPLOG=1` | in native mode, log each `thread_suspend` and `thread_resume` a guest makes |
| `OCERZ_XLATPAGES=1` | log each distinct 4 KB page the process translates |
| `OCERZ_ALLMISS=1` | list every unresolved import rather than the first two dozen |
| `OCERZ_DYNLOOKUPLOG=1` | name each symbol imported with `-undefined dynamic_lookup` that nothing defines, which is allowed and otherwise not reported |
| `OCERZ_DLSYMLOG=1` | print each `dlsym` with its handle, result and caller |
| `OCERZ_MACSYSLOG=1` | print each `__mac_syscall` with its policy, number and argument words |
| `OCERZ_MODELOG=1` | print every far transfer with its selector, target mode and address: the WoW64 32/64-bit switches |
| `OCERZ_FPS=1` | in cache mode, print frames per second, counted at `CGLFlushDrawable`, once a second |
| `OCERZ_GUESTPROF=<usec>` | sample every running guest thread at about that interval, and every `OCERZ_GUESTPROF_PERIOD` seconds (10 by default) and at exit print the hottest guest code, host symbols and interpreted instruction forms |
| `OCERZ_GUESTPROF_HOT=1` | with `OCERZ_GUESTPROF`, sample in each period only the thread that used the most CPU in the period before; with either, each report also lists translated time by x86 operation (`op` lines) and by host word within the costliest ones, `+62` standing for word 62 or later, `+63` for an out-of-line arm and `(block entry)` for a block's own entry code |
| `OCERZ_ORDERLOG=1` | print what first made the process use ordered memory forms, with a backtrace |
| `OCERZ_TRIPSTAT=1` | count exits from translated code to the dispatcher, and print their commonest destinations every ten seconds |
| `OCERZ_BLACKLOG=1` | print the pages most often refused translation because they kept changing |
| `OCERZ_INVSRC=1` | attribute each of those refusals to the code that invalidated the page |
| `OCERZ_IPCLOG=1` | send the translated Steam `ipcserver`'s output to `/tmp/ocerz_ipcserver.err` |
| `OCERZ_SELPOOLLOG=1`, `OCERZ_SELVERIFY=1` | describe the selector index built when the shared cache's own table cannot be used, and check the cache's answers against it |

### Behaviour

| Variable | Effect |
| --- | --- |
| `OCERZ_STRICT_SYSCALL=1` | stop on an unimplemented system call instead of returning `ENOSYS` |
| `OCERZ_NO_HOSTWQ=1` | turn off the host workqueue bridge, which is on by default |
| `OCERZ_NO_UNSTICK=1` | never interrupt a guest thread out of a long wait |
| `OCERZ_NO_FILEMAP=1` | read every private file mapping into anonymous memory instead of mapping it from the file |
| `OCERZ_PRELOAD_OBJC=<paths>` | put matching shared-cache Objective-C images into the startup batch; `@cat` does it for every image that defines categories |
| `OCERZ_NO_UPWARD_INIT=1` | do not initialize a library reached only through an upward dependency, as before 2026-09-22 |
| `OCERZ_NO_INIT_SEQ=1` | in native mode, initialize a program's libraries at launch in the reverse of the order they were found in, as up to 1.0.4, instead of dyld's order |
| `OCERZ_NO_DELAY_INIT=1` | load and initialize at launch the libraries reached only through delayed-init dependencies, which dyld leaves until the program asks for them, as before 2026-10-09 |
| `OCERZ_NO_WEAK_MAIN_FIRST=1` | look a weak definition up in the shared cache before the main executable, as before 2026-10-09 |
| `OCERZ_NO_LOADMAP=1` | do not map a shared-cache image's Objective-C classes before its `+load` runs |
| `OCERZ_NO_LATE_CATLIST=1` | do not report category lists for shared-cache images loaded after startup |
| `OCERZ_NO_THREADACT=1` | hand `thread_suspend`, `thread_resume` and `thread_get_state` on guest threads to the kernel instead of emulating them |
| `OCERZ_NO_SIGNAL_STOP=1` | deliver a signal only at its thread's next system call or bridged call, as before 2026-10-14, instead of also between any two blocks, with the translated loop the thread is in stopped so it reaches one |
| `OCERZ_UNSTICK_ALL=1` | let the unstick monitor interrupt every blocking call, `read`, `recvmsg` and `poll` included |
| `OCERZ_NO_VMMAP_STEER=1` | let `mach_vm_map` place mappings anywhere in host space instead of at guest-visible addresses |
| `OCERZ_REFAULT_INVAL=1` | invalidate again on every repeated alignment or commpage fault, including faults from retired translations |
| `OCERZ_NO_MOCK_KEYCHAIN=1` | launch Steam's `Steam Helper` without `--use-mock-keychain`, so macOS asks for the login password |

## Exit codes

| Code | Meaning |
| --- | --- |
| the guest's own | the program ran and exited normally |
| 64 | AArchX's own arguments were wrong, or native mode was given a statically linked program |
| 65 | the program could not be read or loaded |
| 70 | the guest arena or the guest stack could not be set up |
| 71 | native mode: an import could not be bound, and the message names it |
| 72 | native mode: a bound export has no crossing, and the message names it |
| 139 | a fault inside a native frame that cannot be resumed or unwound, with a report naming the call |

Every one of these is preceded by a line on standard error beginning `ocerz:`
that says what went wrong.
