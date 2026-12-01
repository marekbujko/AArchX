# Testing

```sh
make check
```

builds the unit and guest tests and runs every gate in order. It takes roughly
half an hour and prints a count for each phase. A single phase can be run on its
own:

```sh
make unit
bash tests/run_guest_tests.sh --no-jit
bash tests/run_guest_tests.sh
bash tests/run_diff_test.sh
bash tests/run_diff32.sh .
bash tests/run_dynamic_tests.sh
bash tests/run_native_tests.sh
bash tests/run_native_swift_tests.sh
bash tests/run_app_tests.sh
```

## What each phase proves

**Unit harnesses.** Twenty-nine programs that link the translator's own object
files and drive one component directly: the instruction encoder, the decoder,
the interpreter, the ABI engine, the API database parser, the Objective-C
bridge, the block runtime. Several are exhaustive rather than illustrative — the
ABI engine is checked over twenty-eight thousand argument arrangements, and the
in-place string and memory routines against the C library over six million
inputs, with every string placed against an inaccessible page so that a routine
reading one byte too far dies here instead of in somebody's program.

**The guest suite, twice.** More than a hundred freestanding x86-64 binaries are
run under the interpreter and again under the JIT, and each one's output is
compared with a stored golden. Several are run a third and fourth time under
different settings, because each configuration reaches code the others cannot: a
stricter memory model, a code arena small enough that almost every block takes
the interpreted path, and the floating-point tests with every deferred check
forced to take its slow arm.

**The x86-64 differential gate.** Every guest binary is run interpreted and
translated and the two must agree byte for byte. The interpreter is the
reference, so this is the gate that catches a JIT that is fast and wrong.

**The i386 differential gate.** Twenty thousand generated instruction sequences
plus a set of hand-written ones are run both ways, comparing all sixteen general
registers at full width, the flags, the instruction pointer, the mode, the
segment selectors, the whole floating-point and vector register file, and every
byte of memory that was touched. It fails rather than passes if the JIT stops
translating 32-bit code, so it cannot quietly degrade into a second interpreter
run.

**The dynamic suite.** Real dynamically linked Mach-O programs built against the
system libraries, covering the parts a freestanding binary never reaches:
threads, signals and signal stacks, `fork` and `exec`, file and socket I/O,
`dlopen` and the dyld APIs, atomics and memory ordering, AVX2 and FMA, C++
exceptions, and writing code into a mapping and executing it. Each runs under
both engines.

**The native suite.** The largest single gate. It builds x86-64 fixtures and
runs each under native mode with the JIT, under native mode interpreted, and
under cache mode, and requires all three to print the same thing as a separately
compiled arm64 build of the same source. That comparison is the point: a bridged
call that returns plausible nonsense would pass a test that only checked the
exit code. It also pins the refusals — the calls native mode declines to make
rather than making wrongly — by name and by exit code.

**The native Swift suites.** Swift fixtures and one C fixture, compiled for
x86-64 and arm64 from the same source, must print the same thing under native
mode, with the JIT and interpreted, as the arm64 build does running as itself.
They cover the language, the end of an object's life including the last
release coming from native code, Swift Concurrency, the libdispatch timing
calls Concurrency's sleeps go through, a minimal `import Dispatch`
program whose `libswiftDispatch.dylib` runs as guest code, and, with
`OCERZ_SWIFT_FOUNDATION_OVERLAY=1`, a minimal `import Foundation` program whose
NSString, `Data` and `Date` Swift overlay calls run through
`libswiftFoundation.dylib` as guest code, one that hands native Foundation
strings, arrays, sets and dictionaries the guest's Swift runtime made, which
native Foundation must take for the `NSString`, `NSArray`, `NSSet` and
`NSDictionary` they are, and one that bridges string literals to `NSString`,
run twenty times because the failure it pins came at random. They need the
guest Swift and C++ runtimes (`make guest-swift`, `make guest-cxx`), and the
overlay suite also needs `make guest-swift-overlays`; each skips without its
guest libraries. A third, `tests/run_native_cache_swift_tests.sh`, runs a
CryptoKit program and the language fixtures with `OCERZ_NATIVE_CACHE_SWIFT=1`
and no guest root, so that Apple's Swift runtime, Foundation's Swift half and
CryptoKit come from this Mac's x86_64 shared cache, and checks that the program
is refused as before without the variable; it skips on a Mac without that cache.

**The app's CrossOver scripts.** AArchX.app writes shell scripts for a switched
CrossOver bottle: two in front of CrossOver's `wineloader` and `wineserver`, and
one in place of each launcher. The suite builds `app/AArchX.m` without its
window and runs what it writes against a CrossOver and a home made in a
temporary directory, whose programs print their own names and arguments: the
`ocerz` a bottle runs under after AArchX was updated or moved, a launcher whose
command names a CrossOver that has moved, a launcher CrossOver wrote again, the
variable that keeps one of Wine's processes from outliving a force quit, and
switching off putting every file back byte for byte. Nothing of the real home
or of a real CrossOver is touched.

## Current state

On an Apple M5 running macOS 27, in September 2026:

| Phase | Result |
| --- | --- |
| Unit harnesses | all pass |
| Guest suite, interpreted | 131 / 131 |
| Guest suite, translated | 131 / 131 |
| x86-64 differential | 97 / 97 |
| i386 differential | 20,033 / 20,033 |
| Dynamic suite | 113 / 113 |
| Native suite | 87 / 87 |

The component suites inside the unit phase, as last counted in November 2026
(passes / failures):

| Suite | Result |
| --- | --- |
| arm64 emitter | encodings validated by execution |
| instruction corpus | 511 instructions |
| x86-64 decode | 246 / 246 cases |
| i386 decode | 102 cases, 26 rejects, 122 address cases |
| extension and SSE suites | 237 / 0, 246 / 0, SSE4.2 differential against Rosetta |
| loader, syscall | 54 / 0, 365 / 0 |
| memory, shared mappings | 2692 / 0, 105 / 0 |
| native mode: API database, image, bridge, ABI, callbacks, thread attach, Objective-C, blocks | 374 / 0, 142426 / 0, 1247 / 0, 28071 / 0, 131974 / 0, 270 / 0, 125400 / 0, 107 / 0 |
| in-place string and memory routines against the host's | 6,736,902 / 0 |
| xbench output against native | 15 / 15 kernels bit-identical |

## Conventions

The test binaries under `tests/guest/bin` and `tests/unit/bin` are committed,
not built on demand, so that a change to the translator can be compared against
exactly the binaries the previous run used. They are refreshed by their own
commits.

Benchmarks live in `tests/guest/benchbin`, deliberately apart from the test
binaries, because both gates glob the test directory and a benchmark there would
silently become an extra differential case.
