<p align="center">
  <img width="640" height="320" alt="AArchX" src="https://github.com/user-attachments/assets/d66afdde-d171-48d5-be54-496508999a38" />
</p>

<h1 align="center"><em>AArchX</em></h1>

<p align="center">
  <b>Run Intel macOS programs on Apple silicon, with a translator written from scratch.</b><br>
  <sub>An open source Rosetta 2 alternative. No Rosetta translation at runtime.</sub><br>
  <sub>Previously called Ocerz. The binary, the source tree and the environment variables still carry that name.</sub>
</p>

<p align="center">
  <img alt="license" src="https://img.shields.io/badge/license-LGPL--2.1--or--later-blue.svg">
  <img alt="platform" src="https://img.shields.io/badge/platform-macOS%20Apple%20Silicon-lightgrey.svg">
  <img alt="language" src="https://img.shields.io/badge/C-C11-orange.svg">
  <img alt="version" src="https://img.shields.io/badge/version-1.0.6-green.svg">
</p>

> [!WARNING]
> AArchX is experimental. Do not use it for production workloads.

AArchX takes an x86-64 macOS program, translates its machine code to arm64 and
runs it, the job Rosetta 2 does. Everything in between is its own: the Mach-O
loader, the x86 decoder, an interpreter, an arm64 JIT, a dynamic linker and the
system-call layer. It never calls Rosetta's translator, and on its benchmark
suite it is faster than Rosetta on most kernels.

Apple is ending general-purpose Rosetta after macOS 27. AArchX is an open,
inspectable alternative, and its native mode runs Intel programs against the
Mac's own arm64 frameworks, so they need no x86 system libraries at all.

## Highlights

- **Real software runs.** Cocoa applications such as Safari and Discord, the
  macOS Steam client and games launched from it, 32-bit Mac games and apps that
  current macOS cannot run at all, Ollama, and Wine, including 32-bit Windows
  programs through WoW64, Windows Steam and games started from it such as
  Counter-Strike 2.
- **Fast where it counts.** Guest registers live in arm64 registers, flags are
  computed only where they are read, blocks are chained into superblocks, and
  hot string and memory routines run as hand-written arm64. Translations are
  kept on disk and shared between processes.
- **Two ways to supply the system libraries.** Cache mode translates Apple's
  x86-64 shared cache like any other code. Native mode bridges every call into
  the Mac's own arm64 frameworks instead.
- **A second translator.** `-fex` runs the program's code on FEXCore, FEX-Emu's
  translator, instead of AArchX's own (experimental), to compare the two or to
  get past a program AArchX's translator gets wrong. Wine runs under it too,
  64-bit and 32-bit Windows programs alike.
- **Correct before fast.** The interpreter is the reference: every guest test
  runs both interpreted and translated and the two must match byte for byte,
  and 40,044 i386 sequences are compared register by register.

## Install

On an Apple silicon Mac with macOS 26 or 27, without Xcode:

```sh
CURL_SSL_BACKEND=secure-transport curl -fsSL https://mont127.github.io/AArchX/install.sh | sh
```

(`CURL_SSL_BACKEND=secure-transport` has macOS's curl check certificates with
Apple's TLS, which already distrusts the eMudhra certificates compromised in
October 2026; the TLS curl uses by default does not yet.)

This installs the latest release's prebuilt `ocerz` and its runtime files in
`~/.aarchx`, adds `~/.aarchx/bin` to `PATH` in your shell profile, and puts
AArchX.app in `~/Applications`. It also fetches the C++ and X11 libraries many
32-bit games need from MacPorts, about 15 MB, which no release carries
(`AARCHX_NO_32BIT_RUNTIMES=1` skips them). To run a program without Terminal, drop an
Intel app on AArchX.app's window, or right-click the app in Finder and choose
Open With → AArchX. With Wine installed, a Windows `.exe` works the same way.
The app is only a wrapper around the terminal version, which works the same with
or without it. In Terminal, open a new window, then:

```sh
ocerz version                         # AArchX 1.0.6
ocerz /Applications/Some.app          # a bundle runs the executable its Info.plist names
```

With Homebrew, `brew install --cask mont127/aarchx/aarchx` installs the same
prebuilt. Without Terminal at all, download `AArchX.dmg` from the
[latest release](https://github.com/mont127/AArchX/releases/latest), open it
and drag AArchX to Applications (`AArchX.zip` is the same app as a zip). It is
not notarized, so the first time macOS refuses to open it; click **Open
Anyway** in System Settings → Privacy & Security. Running the same curl
command with `sh -s -- --uninstall` instead of `sh` removes it.
Cache mode also needs Rosetta installed (see below). 32-bit Steam games need a
build from source; see [32-bit Mac games from Steam](docs/32-bit-steam-games.md).

## Build from source

You need:

- an Apple silicon Mac;
- macOS 26 or 27;
- the Xcode Command Line Tools (`xcode-select --install`);
- Rosetta installed, for cache mode only. It is the package that ships Apple's
  x86-64 shared cache; AArchX maps that file and never runs Rosetta itself.

```sh
make -j
./ocerz version                       # AArchX 1.0.6
./ocerz tests/guest/bin/hello         # a test program from this repository
./ocerz /Applications/Some.app       # a bundle runs the executable its Info.plist names
```

Arguments after the program go to the program.

Native mode reads API databases generated from your own macOS SDK:

```sh
make apis
./ocerz -native ./some_x86_64_tool
```

`make check` builds and runs every test gate, which takes about half an hour.
[Getting started](docs/getting-started.md) has the details.

## What runs

| Program | Result |
| --- | --- |
| Command-line tools | the 16 checked against native output match byte for byte, and a sweep of 74 system tools agrees with Rosetta |
| Safari, Discord | Safari browses, and Discord reaches its signed-in view (September 2026) |
| Steam, macOS client | full UI with software rendering in cache mode; hardware-accelerated in native mode on macOS 27 |
| Brawlhalla | reaches its menus, launched from Steam |
| Hearts of Iron IV, Intel only | reaches its main menu in 23 s in cache mode and 22 s in native mode (Rosetta 16 s), and under `-fex` in both (October 2026) |
| Ollama | command line and server work, and the menu-bar app runs |
| Bundled apps: Chess, Calculator, TextEdit and others | open their windows (measured on macOS 26; arm64 only on macOS 27) |
| Wine | 32-bit Notepad and WineMine through WoW64; Windows Steam reaches its main window, in native mode too since 1.0.6; WineHQ's 32-bit Wine for macOS runs `cmd` through m32; Wine also runs under `-fex` (October 2026) |
| A Unity game from Windows Steam, under Wine with DXMT | plays; 205 fps at its main menu in native mode and 182 in cache mode, where Rosetta draws 219 to 238 (30 November 2026) |
| Batman: Arkham Asylum, a 32-bit Mac game | plays through m32 at about 61 fps, launched from Steam and signed in to it (October 2026) |
| Other 32-bit Mac games | Left 4 Dead 2 and Call of Duty: Modern Warfare 3 from Steam; AssaultCube, SuperTuxKart, Neverball, Battle for Wesnoth, Teeworlds, Nexuiz, ScummVM, DOSBox, Warzone 2100, Armagetron Advanced, Chocolate Doom, Enigma, Pingus, LinCity-NG and Sauerbraten (October 2026) |
| 32-bit Mac apps | Adium, VLC 1.1.12 and Kega Fusion open their windows (October 2026) |
| Older Intel apps, native mode | Transmission, Sequel Pro, HandBrake and VLC 2.2 open their windows (October 2026) |
| Counter-Strike 2, the Windows game under Wine | runs (November 2026) |
| Photoshop | stops during startup; in native mode every import now binds (`ocerz -check`, October 2026) |

Every result is dated and explained in [Compatibility](docs/compatibility.md),
together with what Steam, the GPU and Wine took to get there.

## Performance

AArchX time divided by Rosetta time, so **lower is better** and anything under
1.0 is faster than Rosetta. Seventeen kernels, linked against libSystem, in
cache mode, on an Apple M5 with macOS 27 (2026-10-28). AArchX is faster on
fourteen and within half a percent of Rosetta on the last three:

```mermaid
xychart-beta
    title "AArchX time / Rosetta time (lower is better, 1.0 = tie)"
    x-axis [x87, x87pc24, leafcall, vm, memcpy, str, fpvec, mixed, fpsse, depchain, qsort, brmiss, jtab, idiv, icall, hash, chase]
    y-axis "x Rosetta" 0 --> 1.2
    bar [0.06, 0.08, 0.49, 0.70, 0.72, 0.77, 0.82, 0.85, 0.86, 0.90, 0.98, 0.98, 0.98, 0.99, 1.00, 1.00, 1.00]
```

Wine, measured the same day with the Wine 11 that MacNdCheese ships, and
`-fex` beside the other two:

| | Rosetta | AArchX | `-fex` |
| --- | ---: | ---: | ---: |
| Make a new Wine prefix | 8.0 s | 12.3 s | 29.0 s |
| Start 64-bit `cmd`, wineserver running | 0.15 s | 0.19 s | 0.61 s |
| Start 32-bit `cmd` (WoW64) | 0.09 s | 0.13 s | 0.33 s |
| A 200,000-step loop in `cmd` | 0.56 s | 0.70 s | 1.57 s |
| Kernels above, against Rosetta | | 14 faster, 3 within 0.5% | 4 faster, 3 within 1%, 10 slower |

`-fex` is a second opinion, not the fast path: it keeps x86's memory ordering on
every access, even in a program with one thread, so a copy loop takes 5.8 times
Rosetta's time, and it computes x87 in software.

A game is a different shape of program from those kernels, and there Rosetta is
still ahead. A Unity game from Windows Steam, under Wine with DXMT, at its main
menu on 30 November 2026:

| | Rosetta | AArchX, native mode | AArchX, cache mode |
| --- | ---: | ---: | ---: |
| Frames per second | 219 to 238 | 205 | 182 |
| Busiest thread, share of a core | 48% | 95% | 93% |

Rosetta is at the graphics card's limit there with half a core to spare, while
AArchX is held by the game's main thread, which takes about twice the processor
time per frame. That day's work took native mode from 183 to 205 fps: calls from
a Wine process into the Mac's libraries went from 47 ns to 19, string and memory
routines in Wine's memory layout from 8.3 times Rosetta's time to about the
same, and indirect jumps and returns lost 12 to 18% of the main thread's cycles.

AVX2 and FMA loops mostly beat Rosetta too, and a call from native mode into the
Mac's frameworks costs about 17 ns. Startup is the weak spot: everything a large
application runs is translated the first time it runs, so Windows Steam under
Wine needs about 19 s to its main window in native mode and 23 s in cache mode
where Rosetta needs 14 (30 November 2026), and short-lived programs like the
ones above still start slower than under Rosetta.
[Performance](docs/performance.md) has every mode, the method and the
remaining costs.

## How it works

<p align="center">
  <a href="https://youtu.be/14LH0H5fKIM"><img width="640" alt="Video: Open source Rosetta 2 alternative and how does it work? (AArchX)" src="https://i.ytimg.com/vi/14LH0H5fKIM/maxresdefault.jpg"></a>
</p>

The video [Open source Rosetta 2 alternative and how does it work?](https://youtu.be/14LH0H5fKIM)
walks through the whole path, from launch to exit. In short:

1. **Load.** AArchX maps the program into a reserved region of its own process,
   the guest arena, and builds the initial stack the kernel would.
2. **Link.** Its own dynamic linker binds the program's imports, either against
   Apple's x86-64 shared cache (cache mode) or against synthesized x86 stubs that
   lead into the Mac's own arm64 frameworks (native mode).
3. **Translate.** x86 instructions are decoded into an internal form and turned
   into arm64 a block at a time. Blocks are cached, chained to each other and
   grown along the paths the program really takes; anything the JIT declines
   runs in the interpreter.
4. **Answer the system.** Guest system calls, Mach messages, threads and signals
   are serviced by AArchX, because most of them need pointers, structures or
   thread identities rewritten on the way through.

A program with one thread runs with plain memory accesses. The first thread,
fork or shared mapping switches it to x86's stronger memory ordering for good.

| | Cache mode | Native mode |
| --- | --- | --- |
| Flag | `-cache`, the default | `-native` |
| System libraries | Apple's x86-64 shared cache, translated | the Mac's own arm64 frameworks, run as they are |
| Needs Rosetta installed | yes, for the cache file | no |
| Runs | the most software | a narrower set, growing |

[Architecture](docs/architecture.md) explains each stage, [Modes](docs/modes.md)
how to choose, and the [Atlas](docs/atlas/index.html) (also at
https://mont127.github.io/AArchX/atlas/) is a guided tour of the source for
contributors.

## Testing

| Gate | Result |
| --- | --- |
| x86-64 guest suite, interpreted and translated | 150 / 150 |
| x86-64 differential, interpreter against JIT | 111 / 111 |
| i386 differential, in each of two memory layouts | 40,044 / 40,044 |
| dynamic-linking suite | 498 / 498 |
| native-mode suite | 110 / 110 |
| 32-bit (m32) programs | 81 / 81, one more skipped without a Steam database |

Counted on macOS 27 on 30 November 2026. [Testing](docs/testing.md) says what
each gate proves and lists the component suites.

## Limitations

- Application compatibility is incomplete, and some system calls and framework
  behaviour are still missing.
- Native mode runs Swift programs on a guest copy of the Swift runtime
  (`make guest-swift`), and Dispatch's Swift overlay as guest code
  (`make guest-swift-overlays`), but not yet the Swift APIs that system
  frameworks export from the framework binaries themselves; it has no bridge
  for WebKit or GameKit, and stops with a named message on any call it cannot
  make.
- x87 arithmetic computes in 64-bit doubles rather than 80-bit precision
  (loads and stores stay exact), MMX always
  runs in the interpreter, and a few AVX2 forms do as well.
- Large applications start slower than under Rosetta, Windows Steam by about a
  third in native mode.
- A program whose time is spread over thousands of small functions, a game
  engine above all, takes more processor time than under Rosetta: about twice
  on the main thread of the game measured above.

The full list is in [Compatibility](docs/compatibility.md#known-limitations) and
[Native mode in depth](docs/native-mode.md#what-native-mode-cannot-run-yet).

## Documentation

| Page | What it covers |
| --- | --- |
| [How AArchX works (PDF)](docs/AArchX-Deep-Dive.pdf) | a 363-page deep dive into every part of the translator, for contributors |
| [Getting started](docs/getting-started.md) | requirements, building, running a first program |
| [Modes](docs/modes.md) | cache mode and native mode, and which to pick |
| [Native mode in depth](docs/native-mode.md) | how native mode crosses into the Mac's frameworks, and its limits |
| [32-bit Mac programs](docs/m32.md) | m32: i386 Mach-O programs, such as Feral's Batman: Arkham Asylum |
| [32-bit Mac games from Steam](docs/32-bit-steam-games.md) | playing a 32-bit Mac game from your Steam library, step by step (experimental) |
| [Reference](docs/reference.md) | every command-line option, environment variable and exit code |
| [Architecture](docs/architecture.md) | how a program is loaded, translated and run |
| [Performance](docs/performance.md) | results against Rosetta and how to reproduce them |
| [Compatibility](docs/compatibility.md) | what runs, what does not, and known limitations |
| [Troubleshooting](docs/troubleshooting.md) | reading a failure and narrowing it down |
| [Testing](docs/testing.md) | the gates and what each proves |

Every source file also opens with a prose block explaining what it does and why
it is shaped that way; those blocks are the deepest documentation in the
project.

## Contributing

Contributions are welcome. [CONTRIBUTING.md](CONTRIBUTING.md) describes how the
tree is worked on: the gates, the test that pins every change, and the commit
style. Please also read the [code of conduct](CODE_OF_CONDUCT.md), and report
security issues as described in [SECURITY.md](SECURITY.md).

## Credits

AArchX builds on other people's work:

- **FEX-Emu**: `-fex` runs on [FEXCore](https://github.com/FEX-Emu/FEX), FEX-Emu's translator library (MIT), which
  links fmt, xxHash, SoftFloat 3e and cephes; release packages carry their licenses in `licenses/`.
- **Jfishin**, through [MacShack](https://github.com/Jfishin/MacShack): native-mode fixes and the 32-bit Steam games work, the
  Steam bridge, Left 4 Dead 2 and Call of Duty: Modern Warfare 3.
- **LLVM**: the guest C++ runtime in `runtime/guest` is LLVM's libc++, libc++abi and libunwind, built by
  `tools/build_guest_cxx.sh` and shipped with each release under their own licenses.
- **The Swift project**: the guest Swift runtime `make guest-swift` installs.
- **MacPorts**: the runtimes the fetch scripts download, which no release carries:
  - GCC's libstdc++ and libgcc for 32-bit and 64-bit programs built with GCC (GPL 3 with the GCC Runtime Library
    Exception), and GNU libiconv, which the 64-bit one needs (LGPL);
  - LLVM's libc++ and libc++abi 5.0.1 for 32-bit programs built with Apple's clang (MIT and UIUC);
  - fontconfig, FreeType, zlib, bzip2, libpng, brotli, libiconv, expat and gettext's libintl for the X11 libraries
    32-bit games link (their own licenses: MIT, FreeType License, zlib, BSD-style and LGPL).
- **Wine**: AArchX runs Wine and WineHQ's builds; it does not include them.
- **Apple**: cache mode runs the x86-64 system libraries a Mac with Rosetta installed already has; AArchX does not
  include them.

## License

AArchX is free software: you may redistribute it and modify it under the terms of the [GNU Lesser General Public License, version 2.1](LICENSE), or, at your option, any later version. Copyright (c) 2026 mont127.

In one paragraph: anyone may use, build, run, study and redistribute it, and ship it beside their own software, provided the notices stay and the source of this program, including any change made to it, is offered under the same license. Running Intel software through ocerz, or launching ocerz from another program, does not make that program a derivative work; it keeps its own license. Modifying ocerz itself and distributing the result without publishing the modifications is not permitted. The name AArchX is not covered by this license: do not use it to name a modified version or to suggest endorsement. The guest C++ runtime under `runtime/guest` is LLVM's, under its own license (`LICENSE.libcxx.txt`, `LICENSE.libcxxabi.txt`, `LICENSE.libunwind.txt`), and the guest Swift runtime `make guest-swift` installs there is the Swift project's, under the Apache License 2.0 with its Runtime Library Exception (`LICENSE.swift.txt`). Earlier commits carry the license they were published with.

Contributions are accepted under the same license.
