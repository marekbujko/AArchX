# Performance

AArchX is measured against Rosetta, on the same machine, running the same x86-64
binary. **Ratio is AArchX time divided by Rosetta time, so lower is better and
anything under 1.00x means AArchX is faster.**

## Method

`tests/xbench_compare.py` runs fifteen kernels. For each one it first calibrates
a size so that Rosetta takes about a third of a second, then times both engines
at that size and at half of it and takes the difference. Subtracting the
half-size run removes process startup and translation warm-up from the
measurement, so what is left is the steady-state cost of the work itself. Each
kernel is run five times and the median is reported, and both engines' output is
compared byte for byte, so a kernel that is fast because it computed the wrong
answer fails rather than scores.

```sh
python3 tests/xbench_compare.py                     # static build, plain memory
OCERZ_NO_PLAIN_MEM=1 python3 tests/xbench_compare.py   # ordered memory
XB=tests/guest/benchbin/xbench_dyn python3 tests/xbench_compare.py   # linked against libSystem
XB=tests/guest/benchbin/xbench_dyn OCERZ_MODE=native python3 tests/xbench_compare.py
```

## Results

Apple M5, macOS 27, 21 September 2026, five repetitions.

| Kernel | What it does | static | static, ordered | dynamic | dynamic, ordered | dynamic, native mode |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| `icall` | indirect calls through a table | **0.92x** | **0.98x** | **0.93x** | **0.82x** | **0.84x** |
| `jtab` | a switch compiled to a jump table | **0.89x** | **0.86x** | **0.98x** | **0.92x** | **0.97x** |
| `depchain` | a dependent chain of arithmetic | **0.90x** | **0.90x** | **0.90x** | **0.90x** | **0.90x** |
| `brmiss` | unpredictable branches | **0.97x** | **0.99x** | **0.97x** | **0.98x** | **0.96x** |
| `memcpy` | copies of random small sizes | 1.04x | 1.22x | **0.72x** | **0.73x** | **0.73x** |
| `str` | `strlen` and `strcmp` on short strings | 1.05x | 1.16x | **0.77x** | **0.96x** | **0.82x** |
| `hash` | multiply-shift hashing | 1.00x | 1.00x | **0.99x** | **0.99x** | **0.99x** |
| `idiv` | integer division | **0.99x** | **0.99x** | **0.99x** | **0.99x** | **0.99x** |
| `fpsse` | scalar SSE floating point | **0.86x** | **0.88x** | **0.86x** | **0.86x** | **0.85x** |
| `fpvec` | packed single-precision arithmetic | **0.82x** | **0.82x** | **0.80x** | **0.83x** | 1.05x |
| `chase` | pointer chasing through a shuffled list | 1.00x | 1.23x | 1.00x | 1.22x | 1.00x |
| `qsort` | sorting with a comparator | **0.98x** | 1.04x | **0.97x** | 1.04x | **0.97x** |
| `leafcall` | a tight loop of small function calls | 1.03x | 1.02x | 1.03x | 1.03x | 1.03x |
| `mixed` | struct updates, branches and small loops | **0.88x** | **0.88x** | **0.83x** | **0.80x** | **0.90x** |
| `vm` | a bytecode interpreter loop | **0.85x** | **0.83x** | **0.84x** | **0.76x** | **0.73x** |

The **static** columns are a freestanding binary that makes no library calls, so
every instruction measured is translated code. The **dynamic** columns are the
same source linked against libSystem, which is what a real program looks like:
its `memcpy` and `str` kernels spend their time in the system's own routines.
**Ordered** is `OCERZ_NO_PLAIN_MEM=1`, the stricter memory model every program
with a second thread runs under. **Native mode** binds against the Mac's own
arm64 frameworks.

The dynamically linked build wins fourteen of fifteen kernels in cache mode. The
static build wins eleven and loses four, none by more than five percent.

An older run on an Apple M2 Max, in September 2026, gave thirteen wins and two
ties on the static build; the numbers above supersede it.

## AArchX, `-fex` and Wine, 28 October 2026

The dynamic build again, on the same Apple M5 with macOS 27, five repetitions,
now with the two x87 kernels, once on AArchX's own translator and once under
`-fex` (`OCERZ_FEX=1`), both against Rosetta:

| Kernel | AArchX | `-fex` |
| --- | ---: | ---: |
| `icall` | 1.00x | **0.99x** |
| `jtab` | **0.98x** | **0.98x** |
| `depchain` | **0.90x** | **0.90x** |
| `brmiss` | **0.98x** | 1.05x |
| `memcpy` | **0.72x** | 5.85x |
| `str` | **0.77x** | 1.10x |
| `hash` | 1.00x | 1.01x |
| `idiv` | **0.99x** | 1.00x |
| `fpsse` | **0.86x** | **0.99x** |
| `fpvec` | **0.82x** | 1.12x |
| `chase` | 1.00x | 1.22x |
| `qsort` | **0.98x** | 1.08x |
| `leafcall` | **0.49x** | 1.28x |
| `mixed` | **0.85x** | 1.44x |
| `vm` | **0.70x** | **0.89x** |
| `x87` | **0.06x** | 1.61x |
| `x87pc24` | **0.08x** | 1.62x |

AArchX is faster on fourteen and within half a percent of Rosetta on `icall`,
`hash` and `chase`; `-fex` is faster on four, within one percent on three and
slower on ten. Since September `leafcall`
went from 1.03x to 0.49x and `vm` from 0.84x to 0.70x. `-fex` keeps x86's memory
ordering on every access, which is most of its `memcpy` time
(`FEX_TSOENABLED=0` drops it, at the cost of threaded programs), and computes
x87 in software at full 80-bit precision.

Wine 11.16 Staging as MacNdCheese ships it, wall time, medians: a new prefix
twice, then ten starts of each `cmd` on a ready prefix with its wineserver
already running, and three runs of a 200,000-step `for /l` loop in `cmd`. Each
engine had its own copy of the prefix, and AArchX ran with its translation
cache on, as it does by default.

| | Rosetta | AArchX | `-fex` |
| --- | ---: | ---: | ---: |
| Make a new prefix (`cmd /c echo` on an empty one) | 8.0 s | 12.3 s | 29.0 s |
| Start 64-bit `cmd` | 0.15 s | 0.19 s | 0.61 s |
| Start 32-bit `cmd` (WoW64) | 0.09 s | 0.13 s | 0.33 s |
| The loop, start included | 0.56 s | 0.70 s | 1.57 s |

## Wine's script engines, 15 November 2026

`cmd` starting says little about how Windows code runs once it is running, so
this measures Wine's own script engines: three scripts run by Wine's `cscript`,
which is JScript's and VBScript's interpreters, their heap, `ucrtbase` and
`ntdll`, all of it Windows code in the Wine layout with ordered memory. Each
script times its own loop, so a process's start is not in the number. Wine
Staging 11.18 as MacNdCheese ships it, an Apple M5 with macOS 27, the best of
three with the engines taking turns, translation cache on:

```sh
WINE=/path/to/wine/bin/wine WINEPREFIX=~/prefix python3 tests/win/scriptbench.py old=./ocerz-1.0.2 new=./ocerz
```

| Script | Rosetta | AArchX 1.0.2 | AArchX now |
| --- | ---: | ---: | ---: |
| `objects.js`: objects, method calls, property access, a sort | 715 ms | 1284 ms (1.80x) | 935 ms (1.31x) |
| `library.js`: strings, regular expressions, maths, dates | 617 ms | 1215 ms (1.97x) | 707 ms (1.15x) |
| `loop.vbs`: a VBScript loop with `Select Case` and strings | 671 ms | 898 ms (1.34x) | 808 ms (1.20x) |

Three times the work gives the same ratios (1.30x, 1.16x, 1.18x). Where the
time went, in the order it was found:

- **Instructions that ran in the interpreter.** 13.5% of `objects.js` was a
  handful of instructions Windows code runs constantly and nothing else had
  asked for: `sbb al, 0` at the end of `ucrtbase`'s `wcscmp`, `tzcnt` in
  `ntdll`'s heap with a `rol` by `cl` after it that kept its flags alive, and
  the single `movs` of `memcpy`'s tail. Translated, the script is over 98%
  translated code.
- **Flags that went through the flag record.** `or r10b, cl; je` cost thirty
  instructions, and `memcpy` copies a tail by `shr r, 1; jae` for each power of
  two, each of which called the routine that rebuilds x86's flags: 4% of
  `library.js`. Both now set arm64's flags where the branch reads them.
- **Acquire loads.** With those gone, memory ordering was the largest cost
  left: with every load plain, which is not safe, `objects.js` runs at 1.05x.
  An acquire load is not slow by itself. Measured on the M5, it has a plain
  load's three cycles and costs next to nothing beside independent work; what
  it loses is what the processor does ahead of time for a plain one. A store
  and a load of the same slot take four cycles a round plain and seven to
  eight when either is an ordered form, and a load that keeps returning the
  same value takes one cycle plain and three as an acquire. An interpreter's
  dispatch is exactly those loads. So the rule that leaves a load plain when
  the next load is addressed through what it loaded was widened to follow the
  value through register arithmetic and to accept a `cmp`, an `add` or an
  indirect call as that next load, and loads through `gs` (the TEB) are plain
  as stack loads are: 6% on `objects.js`, 2% on `library.js`, 1% on
  `loop.vbs`. Outside Wine the load of a global's address from the GOT is
  plain as well, which the rule already meant it to be and the translator did
  not do; a Perl script forced into ordered memory runs about 7% faster than
  under 1.0.2.

What is left is ordering that cannot be dropped with what is known when a block
is translated: a load followed by an unrelated load, or by a conditional
branch. Two things that did not help, so nobody tries them again: guarding an
address with one `orr` instead of a compare and a branch (fewer instructions,
the same cycles), and a plain load followed by a discarded acquire of the same
address, which orders as well as the acquire and is no faster.

## What makes it fast

- **The guest's registers stay in registers.** All sixteen general registers and
  all sixteen vector registers live in arm64 registers for a whole block, with
  one layout shared by every block, so control passes from one block's body
  straight into another's without touching memory.
- **Flags are computed where they are read**, not where x86 says they are
  written, which is nearly every arithmetic instruction. A block whose flags die
  unread computes none of them.
- **Blocks are chained and grown.** Direct branches replace dispatch, a host
  return stack keeps the processor's return predictor aligned with the guest's
  calls, and a block can continue past a conditional branch with the rare side
  out of line.
- **The processor produces x86's NaNs.** Where `FEAT_AFP` is available, one bit
  makes arm64 arithmetic follow x86's NaN rules, and the checks that otherwise
  guard every floating-point result disappear. That is the whole of `fpvec`'s
  0.82x: the check was three vector operations on top of the eight doing the
  work, and the vector pipelines were the limit.
- **Hot library routines do not go through the library.** `strlen`, `memcpy`,
  `memset` and eight others are hand-written arm64 code that runs with the
  guest's registers in place. In native mode that turns a 17 ns bridged call
  into a 2 ns branch; in cache mode it replaces Apple's translated x86 routine.
- **Translations are kept.** A translated block is stored on disk and loaded
  by every later process that runs the same code. Windows Steam under Wine
  starts a dozen processes that all run the same system and Wine code; measured
  back to back on the same machine, its window came up in 36 s with a warm store
  against 54 s without one.

## What is still slower

`hash` and `chase` are ties that no translation can move: `hash` is a chain of multiply, shift and or per step, and both sides are bound by multiply latency; `chase` is a dependent-load chain, and both sides wait on the cache.

- **`leafcall`**, about 3% behind everywhere. Both calls are already inlined
  into a single translated block; what is left is the frame bookkeeping x86's
  calling convention asks for.
- **`chase` under ordered memory**, 1.22x. A dependent load through a shifted
  index is a single instruction on x86 and two on arm64, because arm64's
  acquiring loads have no register-index form. It is an instruction-set floor,
  not a missing optimisation.
- **The static `memcpy` and `str` under ordered memory**, 1.22x and 1.16x. These
  are the program's own byte loops at arbitrary alignments; an ordered access
  that straddles a 16-byte boundary needs a barrier.
- **`fpvec` in native mode**, 1.05x, because native mode keeps the software NaN
  checks. Clearing and restoring the floating-point control bit around every
  crossing would cost about as much as the crossing itself.

## A program of many small functions

The kernels above are tight loops, which keep a few blocks hot. A program whose time is spread over thousands of small functions behaves differently, and a game engine's main thread is one. A generated benchmark calls a number of small functions through one pointer table in a scattered order, each doing a little arithmetic, one table access and up to two further calls. Paired differences against Rosetta, native mode, an M5, 30 November 2026:

| functions | AArchX / Rosetta | instructions per call, AArchX / Rosetta |
| --- | --- | --- |
| 500 | 1.03x | 119 / 103 |
| 2,000 | 1.43x | |
| 5,000 | 1.6x | 129 / 99 |
| 20,000 | 1.75x in steady state | 133 / 97 |

So the translation is about as long as Rosetta's and at 500 functions takes fewer cycles; what falls behind as the program grows is the caches. For the first half minute at 20,000 functions AArchX is also still re-translating about 10,000 blocks every three seconds, each of which bumps a tag of the per-site caches, so a short run measures that and not the steady state. Measured and ruled out as the cause: the amount of code emitted, the distance between blocks (1.6 KB of unused words added to every block cost 5%), the branch-direction counters, the placing of a call's continuation after it, and trips to the dispatcher.

Two changes came out of it. An indirect jump, an indirect call and a `ret` each carried ninety words for the case their own cache misses, and a `ret` fifty more that nothing could reach; a program of 20,000 functions was 32 MB of code for 1.5 MB of x86. The unreachable words are gone and the others are one copy the blocks near it branch to, 18 MB (`OCERZ_NO_IND_SHARE=1`). And a site with more targets than its 32 entries now reads one entry of a 65,536-entry table all sites share before it probes the block table, whose two lines no cache holds (`OCERZ_NO_IND_WIDE=1`): 10% less time at 5,000 functions. In a Unity game under Wine in native mode the main thread went from 14.7 million cycles a frame to between 12.0 and 12.8 million with both; the next section has the frame rates.

## The hot and the cold words of a block (off by default)

The processor's own counters, read with the CPU Counters template of Instruments, say where the time of such a program goes. For 8,191 small functions that call each other directly, 120 million rounds, an M5:

| | cycles | useful work | mispredicted work | waiting for instructions |
| --- | --- | --- | --- | --- |
| native arm64 | 27.4 G | 4.1 G | 8.2 G | 15.1 G |
| Rosetta | 36.8 G | 6.6 G | 8.1 G | 22.1 G |
| AArchX | 69.3 G | 7.2 G | 6.8 G | 55.2 G |

AArchX runs about as many instructions as Rosetta there (41 a call against 38) and loses all of its time in the front end. A block is a prologue only the dispatcher enters, a body, and a tail of exit stubs, miss paths and constants: about 25 words that run among 150 that do not, so every body a program runs lies on lines of its own.

`OCERZ_SPLIT=1` puts the bodies of the blocks translated one after another into a window of their own and leaves the rest where it was. The rest includes the words a call or a jump runs while nothing is chained to it and the path a `ret` takes when its prediction misses, which were a third of the body of a block that ends in a call and two thirds of one that ends in a `ret`. `OCERZ_SPLIT=2` also translates the rest of a function with its first block, so that its bodies are next to each other. Cycles per function call in that program, steady state:

| | cycles per call |
| --- | --- |
| Rosetta | 23.4 |
| AArchX | 43.7 |
| AArchX, `OCERZ_SPLIT=1` | 31.0 |
| AArchX, `OCERZ_SPLIT=2` | 28.0 |

It is off by default, for three reasons. The game of the next section did not gain a frame rate a warm fanless machine can show: its main thread spends 52% of its cycles waiting for instructions, 30% waiting on data and 14% on useful work, and 43%, 36% and 16% with `OCERZ_SPLIT=2`. A split block is not kept in the translation cache, so cache mode is split only with `OCERZ_TCACHE=off`. And the branches of a split block are not profiled, because a block that is translated again alone lands megabytes from its function, and that costs more than the split wins: 46 cycles a call against 31 in the program above.

## Hot functions laid out again: the second tier

The split alone did not move the game, because what runs together there is not what was translated together: its main thread spends its time in about 45,000 blocks out of 300,000, spread over an arena of several hundred megabytes. `OCERZ_TIER=1` adds a second translation for what is hot. A thread of the translator looks every two milliseconds at where the busy threads of the program are, and a block it finds one in has the translated blocks of its function retired together and translated again at once, as split blocks whose bodies follow each other, the functions it calls after it. Those bodies go to windows of 64 KB that hold nothing else, so the 7.5 MB of them in that game are a few hundred pages. The second translation keeps the branch directions the first one measured, and is given the registers the first one saw, since in Wine's memory layout a block's address checks are chosen by where its registers point.

A fanless machine cannot hold a game's frame rate still for two minutes (the same build went from 208 to 179 fps between the first and the third minute of a run, and to about 125 once warm, with two thirds of the main thread's cycles on the efficiency cores), so the comparison is made inside one run: the game's processes are stopped for four minutes, 30 seconds are measured after they go on, the second tier is started, and 75 seconds later the same stop and the same 30 seconds follow. Rosetta went through the same two stops with nothing changed between them. The Unity game of the next section at its main menu, native mode, an M5 MacBook Air, 30 November 2026:

| | frames per second | main thread, a frame |
| --- | --- | --- |
| Rosetta, its two windows | 251.0 and 252.7 | 11.3 million instructions, 8.2 million cycles, 57% of a core |
| AArchX, first tier (three runs) | 219.5, 220.3, 220.9 | 16.4 million instructions, 15.1 million cycles |
| AArchX, second tier (the same three runs) | 239.0, 238.6, 239.9 | 15.9 million instructions, 12.9 million cycles |

That is 8.3% to 8.9% more frames and 14.5% fewer cycles a frame on the main thread, with the instructions a cycle on the performance cores going from 1.18 to 1.37 (Rosetta's are 1.45). Rosetta is still ahead: the graphics card holds it at about 252 fps with its main thread half idle, and AArchX's main thread is busy throughout. What is left is mostly the number of instructions, not how fast they run: 15.9 million a frame against 11.3 million. A memory operand through a register that is neither the stack pointer nor a base the block could settle once costs five arm64 instructions in Wine's layout where Rosetta, which may map the low 4 GB, needs one.

A block of the second tier that ended in a call first returned to a jump of one instruction before the code after the call, where the first tier places that code right there, and `fib` was 4% slower for it. Since the bodies of a function's blocks follow each other, the branch from one to the next is now a nop when the next is the one it goes to (`OCERZ_NO_SEAM=1` keeps the branch): the 8,191 functions above went from 27.8 to 25.6 cycles a call with `OCERZ_SPLIT=2` (Rosetta 23.4), `fib` is as fast with the second tier as without, and a fourth run of the game's test gave 227.2 and 248.1 fps, with the first twenty seconds after the stop at 249 to 250, which is where the graphics card holds Rosetta.

It is on by default since 1 December 2026 (`OCERZ_TIER=0` turns it off). What decided how it samples was the benchmark kernels, not the game: reading where a busy thread is takes it off its core, about 100 microseconds of its time, and at a sample every 2 ms that was up to 5% of a kernel that runs half a second. So the sampler keeps that pace only while an eighth or more of what it finds is first-tier code it can lay out, goes eight times slower when little is and thirty-two times when none is, leaves a thread that stays in the host's own libraries nearly alone, and only asks the kernel a few times a second which threads are busy while none is. The seventeen kernels of the comparison with it and with `OCERZ_TIER=0`, medians of five runs: the sort is 8% slower, which is the split itself (the first tier with `OCERZ_SPLIT=1` loses the same) and not yet understood, the string kernel and the 24-bit x87 kernel are 6% faster, and the rest are within 3% either way (two that first looked 5% and 7% slower were equal once the runs were interleaved); their geometric mean is 0.993. A fork's child, which has one thread and so no sampler, starts its own once it has translated 32 blocks, which a child that only execs never does. A loop laid out again while a thread runs it leaves through its stop target, the branch its back edge is turned into when the block is retired; until 1.0.8 that exit did not write back the doubles the loop keeps in spare vector registers across rounds, so the second copy started from the values the loop was entered with. In 1.0.7, where the second tier is the default, a loop of doubles that ran for seconds could end with a slightly different sum in every run (the benchmark kernel `fpsse` at its full size, 0 of 3 runs right); the stop target now writes the registers back and runs the loop's pending NaN check, as the loop's own exit does, and `tests/dynamic/tier_fp_loop.c` holds it. Things measured and left out: giving the busiest thread the user-interactive class (it moved from 36% to 46% of its cycles on the performance cores of a warm machine, which then ran slower: 137.6 and 139.0 fps), and asking for a callee's first line ahead of a direct call with `prfm plil1keep` (the hint works, halving a call to code out of the cache in a test of 16,384 functions, but a tenth of that game's blocks end in a direct call: 239.9 fps with it).

## One instruction for the low window's test (off by default)

In Wine's layout a guest address below 12 GB lives in a window at a high host address and one above it is the host address itself, so an access through a register that is neither the stack pointer nor a base its block settled once is an add, a compare with 12 GB, a branch and an orr before the load or store. In a dump of that game's 141,893 translated blocks these tests were 35% of all the words.

`OCERZ_LOWSPEC=1` translates such an access as the orr alone. The window's base is a single bit (512 GB or 1 TB), so the orr gives the window for an address below 12 GB and changes nothing for one above it that has the bit already, which is true of everything Wine itself maps high (its DLLs at `0x6fff...`, its heaps at `0x7fff...`). The address it is wrong for, above 12 GB without the bit (the host's own allocations, a mapped graphics buffer), comes out one base too high, where nothing is mapped: the range from the window's end to twice its base is reserved for that, and so is the same distance above the system's small-object heap. That fault marks the instruction, retires its block, runs the instruction once in the interpreter and translates it with the full test from then on; one that faults again marks its whole block. An access gets the orr only where a fault leaves the flags right for the code after it (they can be rebuilt from registers, or nothing reads them before they are written again), and code that itself lies above 12 GB without the bit, which is Wine's Mac side, never gets it.

In the game with the second tier on, the main thread went from 15.85 to 15.51 million instructions a frame (2.1% fewer), with 17,820 accesses learned in a run and the second tier's code holding 17,093 tests instead of 33,674. In the rested test of the section above the pair was 15.69 and 15.27 million instructions, 12.67 and 12.51 million cycles, and 248.2 and 244.8 fps, which is the same frame rate: both sit where the graphics card holds the game for the first quarter of a minute. The static share was a poor guide: the code that runs most already takes its addresses from the stack pointer or from a base settled once. It is an experiment and stays off: what is one base above an address is kept unmapped only for the two ranges named above, so a guest that mapped memory both at an address without the bit beyond them and exactly one base higher would read the wrong one.

Two more measurements say where the rest of the distance to Rosetta is (11.3 million instructions and 8.2 million cycles a frame on that thread). With `OCERZ_PRETEND_HW_TSO=1`, which is unsafe and only for measuring, every access is a plain load or store as it is under Rosetta, whose threads have the processor's own x86 ordering: 15.37 million instructions and 11.40 million cycles a frame, so ordering memory in software is a tenth of the main thread's cycles. And of 31,621 samples of where that thread stood in translated code, 61% were at the first arm64 instruction of an x86 instruction: 15.5% of all samples at the first instruction of a function, 10.4% at the target of a jump, 3.3% where a call returns, and 12.9% right after an ordered load or store. The arrivals are the processor fetching code it was not already running, which Rosetta pays for the same calls with about six tenths of the code: the second tier's code is 3.3 arm64 instructions for an x86 one, a fifth of it the low window's tests, a quarter the lookups of indirect calls and jumps (22 instructions for a call through an import slot), and a call with its return 11.

Calls and jumps through a slot. A call through a rip-relative slot, as a Windows program calls every import, loaded the slot and looked the target up in a per-site cache and a hash table, 22 instructions, and returned to a branch to the code after the lookup. Such a slot is bound once, so the target it loads is now compared with the one it held when the block was translated, and while they agree the call is the direct one any `call` makes, with the return landing on the next instruction; only a slot that has moved pays for the lookup, out of the hot code. In native mode, where a slot may hold one of the host's own functions, a slot counts only when the JIT already has a block for its target, which a host function never has, and that also lets native mode judge the flags a block leaves by the function behind a Mach-O stub, which it never did: a loop ending in a `dec` before a call through a stub kept its carry through a C call that saved sixteen vector registers. 200 million calls through a slot: 0.255 s to 0.211 s in native mode, 0.233 to 0.212 in cache mode (Rosetta 0.234, native arm64 0.186). Laying a hot function's blocks out in the order they fall through to each other, instead of by address, was tried and left out: nothing gained on the call tree or a benchmark of a thousand functions, and the branch kernel 3.5% slower. What did help was laying out less: a block that only repeats the fall-through of another block of the same function, made when the first tier entered there once and run inline by that block's superblock, is no longer laid out again when nothing in the function branches to it, and two blocks of one address are laid out once. That is a tenth fewer blocks in the second tier of a benchmark of a thousand functions whose steady state is all second-tier code, and 1.5% to 2.2% more rounds a second on it (`OCERZ_TIER_KEEP_COVERED=1` lays them out again). In such a copy an indirect call that is not through a slot, a call through a vtable, now has the code it returns to chained right after its `blr`, with the lookup's miss path out of the hot code, so the return lands on that code (or on the seam's no-op) instead of on a branch over the miss path: 0.5% on a benchmark of a thousand functions with vtable calls whose steady state is all second-tier code (`OCERZ_NO_IND_RET_SEAM=1` turns it off). A vtable call whose site has only ever reached one function, as most virtual calls do, is laid out in the second tier as a comparison of the loaded target with that function and a direct call, the per-site cache taking any other target out of the hot code; the first tier's per-site cache of the site says which targets it has seen. On a small benchmark that gained nothing, since a per-site cache hit costs about what the comparison does, but it takes a call site from about 20 words to 10, and where the hot code no longer fits the instruction cache that counts: 2.8% more rounds a second on a benchmark of 8,191 functions linked as Wine's loader is (`OCERZ_NO_MONO_CALL=1` turns it off). Every function's return got two words shorter. An epilogue's `add rsp, N` before its pops was an add, the loads, and a second add, each load waiting for the first; when nothing reads the add's flags the pops now load N bytes up and rsp moves once (`OCERZ_NO_EPI_FOLD=1`). And `ret` compared the popped return address with the host return stack's and then tested the host address for zero, which only the pair at the bottom of the stack has; that pair's guest half is now an address no 64-bit return address can be, so the compare alone catches it (`OCERZ_RET_NULL_TEST=1` puts the test back). 1.2% on the benchmark of 8,191 functions, and the call benchmark from 0.994 to 0.984 of Rosetta's time. The sampler that finds hot functions looks every 500 microseconds instead of every 2 ms: once it read a thread's pc without suspending the thread a sample stopped costing the kernels anything measurable, and a program with many warm functions has them laid out sooner. The call tree of 8,191 functions takes 9% less time over 40 million rounds, the benchmark of 8,191 functions linked as Wine's loader runs 2.7% faster after 30 seconds, the game-like benchmarks 1.5% to 2% (`OCERZ_TIER_USEC=2000` goes back). In the Wine layout a call through a constant slot, `call [rip+x]` as Windows code calls its imports, kept the run-time guard every pointer gets, a compare and a branch and an orr, because a rule meant for instructions whose stack slot could take a constant address's answer covered calls too; a call's target is loaded and guarded before its return address is pushed, so it now takes the constant's guard, none above 12 GB and an orr folded into the address below it (`OCERZ_NO_CALL_SLOT_FOLD=1`).

One item of that list is gone since: the address of a rip-relative operand above 12 GB, which is a DLL's own data, took three instructions to build and a fourth to move for `lea`, and is one load from the block's literal pool now (`OCERZ_NO_LEA_LIT=1` builds lea's the old way). The same test then gave 15.50 million instructions and 12.50 million cycles a frame.

Finding out why one access was learned a million times in a run led to a fault of every build so far: a conditional jump on one bit (`test eax, 16; jnz`) is translated as `tbz` or `tbnz` and linked straight to its target like any conditional branch, but the code that cuts such links when the target's block is retired did not read that form, so the old translation went on running after its code was rewritten or learned something. The test `smc_tbz` rewrites the target of such a jump forty times; before the fix 7,800 of 8,000 calls a sense ran the old code.

## A game's frame rate, 30 November 2026

A Unity game from Steam, the Windows build, run through the Wine that MacNdCheese ships with DXMT, at its main menu with the window in front (the game holds itself to 120 fps in the background, so a window that is not in front measures nothing). Frames are counted from the Metal HUD's log over about two minutes, on an M5 MacBook Air with macOS 27; the same Steam bottle and the same Wine for every row.

| | frames per second | busiest thread |
| --- | --- | --- |
| Rosetta | 238 and 219 (median 244 and 234) | 48% of a core |
| AArchX, native mode | 205 (median 205, best 222) | 95% of a core |
| AArchX, cache mode | 182 (median 186) | 93% of a core |

Rosetta is ahead, and by more than the frame rates show. The graphics card needs about 4.1 ms for a frame of that scene, so about 245 fps is all any translator can draw there, and Rosetta draws it with half of its main thread idle. AArchX is held by its main thread, which is the game engine's own code: 15.9 million instructions and 12.8 million cycles a frame against Rosetta's 11.2 million and 6.7 million. In a scene the processor limits, Rosetta would lead by about that ratio.

What moved that day, in native mode, each measured with its switch in one build:

| change | before | after |
| --- | --- | --- |
| a call from a Wine process into a Mac library made from inside the translated block (`OCERZ_NO_LOW_BRIDGE_FASTCALL=1`) | 47 ns for `getpid`, 70 ns for an Objective-C send | 19 ns, 41 ns |
| `strlen`, `memcpy` and their kin answered in place in Wine's memory layout (`OCERZ_NO_LEAF_LOW=1`) | 8.3 times Rosetta's time on short strings | 0.84 to 1.07 times |
| indirect jumps, calls and returns sharing their slow path and a wider cache (`OCERZ_NO_IND_SHARE=1`, `OCERZ_NO_IND_WIDE=1`) | 14.7 million main-thread cycles a frame, median 189 fps | 12.0 to 12.8 million, median 203 to 205 fps |

At the start of the day the same scene ran at 183 fps in native mode and 150 in cache mode. A fanless machine loses a fifth of its frame rate over three runs in a row, so only runs made back to back, or the cycles a frame takes, are compared.

## String and memory routines in place

`strlen`, `strnlen`, `strcmp`, `strncmp`, `memcmp`, `bcmp`, `strchr`, `memchr`, `memcpy`, `memmove` and `memset` are called constantly and do very little. `src/leaf.s` holds arm64 versions of them under a private contract: arguments are read from the host registers that hold `rdi`, `rsi` and `rdx`, the result is left in the one that holds `rax`, and nothing else the translation depends on is touched, so translated code reaches one with a single direct branch and spills nothing. In cache mode a block that starts at the exported entry of one of Apple's x86 routines gets that call ahead of its first instruction, with the translation of the x86 code following for the cases the routine declines; a fault inside a routine is never reported from there, the handler makes the routine decline and the x86 code takes the same fault, so a handler sees exactly what it would have seen. `memmove` declines overlapping moves, the one case where doing part of the work and then all of it is not the same as doing it once. `OCERZ_NO_LEAF_INPLACE=1` turns the routines off. In native mode the same routines replace a bridged call; see [Native mode in depth](native-mode.md#what-a-crossing-costs).

Before the routines above existed, the dynamically linked `memcpy` kernel was 4.6x slower than under Rosetta in ordered mode. An ordered access that straddles a 16-byte boundary takes a barrier, and the system's string and memory routines are handed buffers at any alignment. libsystem_platform's string and memory routines are now translated with plain accesses, which is what they are under Rosetta too (`OCERZ_NO_MEMFN_PLAIN=1` turns that off); that alone brought the kernel to 0.98x.

## AVX2, FMA and SSE kernels

Every VEX-encoded instruction used to leave translated code for the interpreter, so AVX2 and FMA loops ran up to 100 times slower than under Rosetta. The JIT now translates the instructions these kernels spend their time in.

Timings are best of 5 on an Apple M5 with macOS 26.6.2, taken 2026-09-14 on an idle machine; the nbody and mandelbrot rows were re-measured on 2026-09-15, all three columns in one sitting. "Before" is the build at `31bff03`.

| Kernel | Before | Now | Rosetta |
| --- | ---: | ---: | ---: |
| `memclr` 32 MB, AVX2 `vmovdqu` | 24.12 ms | 0.57 ms | 0.56 ms |
| `indexbyte` 32 MB, AVX2 | 71.98 ms | **0.85 ms** | 1.48 ms |
| `memeq` 32 MB, AVX2 | 64.79 ms | **0.86 ms** | 1.72 ms |
| int32 loop 4M, clang AVX2 | 135.35 ms | **0.44 ms** | 1.30 ms |
| int32 loop 4M, clang SSE4.1 | 29.48 ms | **0.56 ms** | 0.78 ms |
| saxpy 4M, clang AVX2+FMA | 37.62 ms | **0.33 ms** | 0.48 ms |
| nbody 200k steps, scalar SSE2 | 72.90 ms | 6.13 ms | 5.92 ms |
| nbody 200k steps, scalar AVX2 | 1125.37 ms | **6.97 ms** | 10.57 ms |
| nbody 200k steps, scalar AVX2+FMA | 904.45 ms | **6.31 ms** | 9.47 ms |
| mandelbrot 400x400, scalar SSE2 | 19.97 ms | 12.07 ms | 11.26 ms |
| mandelbrot 400x400, scalar AVX2 | 828.24 ms | **10.95 ms** | 11.44 ms |

The first three kernels are hand-written loops shaped like Go's runtime routines. The rest are C loops, which clang vectorizes except for nbody and mandelbrot, which stay scalar.

Scalar floating-point loops now take 0.9 to 1.2 times Rosetta's time, whether they were built for SSE2 or for x86-64-v3. The scalar results stay in host lane registers across a loop instead of being merged back into the guest register after every operation, and 256-bit loops keep the upper halves of their `ymm` registers in host registers too.

The same fifteen-kernel suite built for x86-64-v3 (`clang -march=x86-64-v3`, so AVX2, FMA and BMI throughout) used to lose ten kernels, three of them by 4x to 13x, because its VEX and BMI instructions went to the interpreter. On 2026-09-15, on an Apple M5, it won twelve of the fifteen (`vm` 0.73x, `fpsse` 0.77x, `jtab` 0.91x, `mixed` 0.93x, `memcpy` 0.94x, `fpvec` 0.96x) and lost none by more than 7%; with `FEAT_AFP` its `fpvec` went to 0.58x on 2026-09-21.

Wine runs in a third address map, the low shadow, where every memory access needs a range check because guest addresses below 12 GB and a strip at the top of the address space live at their own host bases. The scalar and 256-bit register caches run there now that fault recovery reconstructs them, but the fast memory forms, base hoisting, move pairs and the batch undo log still need a host address that can be formed without a check, so the suite is slower than Rosetta in that map.

## Ordered memory, before and after

The benchmark kernels never create a thread, fork or map shared memory, so they run in plain memory mode throughout. A program that does any of those retires plain mode for good (`ocerz_jit_require_ordered`) and pays for x86-TSO ordering on every scalar load and store; Wine is always in that mode. Under `OCERZ_NO_PLAIN_MEM=1` an Apple M2 Max run in early September read 1.35x on `memcpy`, 0.99x on `fpvec`, 1.08x on `str`, 1.13x on `chase` and stayed at parity elsewhere; the ordered columns under [Results](#results) are the current state. Scalar accesses use acquire and release forms (flags, locks and atomics are scalar, and a release store orders every earlier vector store); SSE loads and stores are left plain, the default FEX ships too, because ordering them cost 3.3x on `memcpy` and 3.0x on `fpvec`. `OCERZ_TSO_VECTOR=1` orders them as well.

Leaving SSE accesses plain is what moved the two kernels that real applications lean on. In ordered memory mode `memcpy` went from 3.55x to 1.35x of Rosetta and `fpvec` from 3.67x to 0.99x, with `str` and `chase` unchanged and everything else at parity.

```mermaid
xychart-beta
    title "Ordered memory mode vs Rosetta: before and after (x time, lower is better)"
    x-axis [memcpy, fpvec]
    y-axis "x Rosetta" 0 --> 4
    bar [3.55, 3.67]
    bar [1.35, 0.99]
```

The tall bars are the previous ordered-mode cost, the short bars the current one; the dark line at 1.0 would be Rosetta's speed.

## Exact floating point without the cost

`mixed` was a 1.20x loss for a long time, and the whole gap was the price of bit-exact x86 NaN semantics: every packed FP result needed a check before anything could use it. The JIT now defers that check to the compares that read the value, and Rosetta-style hot paths that the compiler split with rare-case branches get retranslated with the hot side inline. Both are exact; the NaN tests in `tests/guest` compare bit patterns against the native binary.

The deferred check has since become one batch per run of floating-point work: zeroing, unpacks, `movddup`, stores, and `ucomisd` with its branch all stay inside the batch, a stored value is checked right before the store, a branch out of the loop carries its check in the exit stub, and at the batch's end only the registers the loop still reads are checked. nbody's SSE2 pair loop went from 107 to 86 host instructions per iteration that way, 42 of which had been NaN bookkeeping. The VEX.128 arithmetic and the scalar FMA forms are batch members too, registers that only ever hold doubles are reduced as doubles (a `fmaxv.4s` over a double reports a NaN for one value in 256), and `tests/run_guest_tests.sh` runs the NaN tests once more with every deferred check forced to take its replay arm. A store that might alias an earlier load of the batch used to end it, because the replay re-executes the loads; the batch now keeps the memory it is about to overwrite in a spare vector register and the replay arm writes it back first, so a loop that updates its data in place is one batch. Those pre-images live in registers rather than the CPU struct: the nbody loop turned out to be bound by its stores, and four extra stores per iteration cost more than the merged batch gained. Packed FMA is a batch member, and a block with VEX.128 code clears the upper halves through a zero register, one 16-byte store instead of two. Two adjacent 16-byte moves become one `ldp` or `stp`; a fault on such a pair is re-run from its first instruction in the interpreter, so the guest sees the signal at the right one. A `vzeroupper` in a block without 256-bit instructions tests a per-thread flag and skips its sixteen stores when the upper halves are already zero, and a stack access through `rsp` folds its displacement into the load or store instead of computing the address first.

Where the processor reports `FEAT_AFP` (`sysctl hw.optional.arm.FEAT_AFP`), AArchX sets FPCR.AH on every guest thread in cache mode and emits add, subtract, multiply, divide and square root bare, since they then follow SSE's NaN rule as long as the x86 destination is the first arm64 operand; a batch made only of those, moves, shuffles, compares and stores loses its checkpoint, checks, undo log and replay arms. Fused multiply-add keeps its check, because its negated forms negate a NaN operand that x86 returns as it came. Native mode keeps the translated checks, because the host's own code runs on guest threads there and two FPCR writes per crossing cost about 14 ns. `OCERZ_NO_AFP=1` keeps the translated checks everywhere, which is also what a processor without the bit gets, and `tests/run_guest_tests.sh` runs the NaN tests a second and third time that way so the path stays covered. `tests/dynamic/nan_contexts.c` checks the results on the main thread, a pthread, in and after a signal handler, on libdispatch's threads, after an MXCSR write and across `fork`.

## The cost of a native-mode crossing

Measured as a guest loop making ten million calls and timing itself, on the same
M5. The arm64 column is the same loop compiled for arm64 and run directly.

| guest loop, ns per iteration | through the trap | default | arm64 build |
| --- | ---: | ---: | ---: |
| `getpid` | 40.5 | 17.0 | 0.7 |
| `strlen` of a 12-byte string | 42.0 | 2.0 | 0.9 |
| `memcpy` of 48 bytes | 45.6 | 3.0 | 2.7 |
| `-[NSString length]` | 51.3 | 28.3 | 3.6 |
| a `qsort` comparator, per call back into guest code | 426 | 430 | 3.1 |

The `strlen` and `memcpy` rows are low because those routines do not cross at
all. With `OCERZ_NO_LEAF_INPLACE=1` they read 17.3 and 20.8, which is what an
ordinary crossing costs.

Calling back **into** guest code is the expensive direction, and it is dominated
by the signal state that a callback's fault-recovery point has to save and
restore.

## Reading these numbers honestly

These are microbenchmarks. They isolate one thing each, which is what makes them
useful for finding costs, and it is also what makes them a poor predictor of how
long a real application takes to start or how smoothly it runs. A kernel within
a couple of percent of 1.00x is a tie: it will land on either side of it from run
to run, and a busy machine moves every number by that much.
