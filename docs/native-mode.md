# Native mode in depth

[Modes](modes.md) explains what native mode is and when to choose it. This page is the long version: how each part works, what it costs, and exactly what it cannot run yet.

Apple ends general-purpose Rosetta after macOS 27, and with it the `dyld_shared_cache_x86_64` that every guest binds against by default. Native mode is the answer to that. The guest keeps its x86_64 Darwin personality, but its system libraries are synthesized x86 images whose exports lead into the host's own arm64 code, so a call into libSystem runs the real native implementation instead of translated Intel code. It is selected with `-native` or `OCERZ_MODE=native`, and cache mode stays the default.

Today native mode runs command-line programs whose calls stay inside what is bridged, which is most of libSystem: 2766 of its functions cross to the host, among them the C string, memory, stdio, file, time, locale and user-database functions and their fortified `_chk` forms, the heap, POSIX threads with their mutexes and condition variables, libdispatch with its block and function-pointer entry points, queues, groups and semaphores, and `atexit`; thread-local variables and signal handlers with their masks and alternate stacks are answered by ocerz itself; 781 CoreFoundation functions cross, among them CoreFoundation's strings, arrays, dictionaries, numbers, data and run loop, including guest callbacks and run-loop timers, observers and sources. Objective-C programs that use Foundation's strings, numbers, collections, values and formatted output, and hand Foundation blocks, run against the native Objective-C runtime, and so do their own classes, categories and protocols, including `NSView` subclasses that AppKit draws. A program compiled normally, with optimization and clang's default stack protector, binds and runs, and so does one linked for a macOS older than 12 with classic lazy binding. AppKit and CoreGraphics are synthesized from the SDK like the rest, and an application bundle starts through `NSApplicationMain` with its own Info.plist, resources and name. Swift programs run too, on the swift.org runtime installed as guest code, as long as they stay within the Swift standard library. Every kernel of `xbench_dyn` produces byte-identical output in native mode and cache mode, under both the JIT and the interpreter.

## System libraries without files

A guest that links `/usr/lib/libSystem.B.dylib` finds nothing behind it, because on a current macOS that library exists only inside the cache. So ocerz builds one, and one for each other library native mode covers. `src/vdylib.c` assembles a real x86_64 Mach-O in memory, with load commands, `__TEXT`, `__DATA` and an export trie, and the loader takes it as an ordinary image. Nothing in the loader reopens a file, so import resolution and the loader's own symbol lookups work on it unchanged. No cache is mapped, the dyld API shim is not installed, and the host workqueue bridge stays off, because the host's own libdispatch needs the process's single workqueue slot.

## The API database

What each synthesized library exports, and how each export crosses, is data rather than code: one text file per library under `runtime/apis/macos/<sdk version>/`, generated from the builder's own SDK by `make apis` rather than committed, such as `libSystem.B.dylib.api` and `CoreFoundation.api`, with a record per export. A `fn` record names the host function and its signature, `data` a native variable the export resolves to, `var` a variable ocerz fills in itself because the host's answer is not the one the guest may see, `special` a function ocerz answers itself, `stub` an export that binds but stops with a named message when called, with the reason, `shape` and `struct` records describe the structures of function pointers the bridge converts, and `inplace` converts a function pointer that lives inside a structure the guest owns, for the length of one call, which is how zlib and bzip2 hand over their allocators. ocerz reads the files for the guest's minimum macOS version, beside its own executable or from `OCERZ_APIDB`, and refuses a malformed file whole, naming its line, rather than binding some imports to the wrong thing. Supporting another library is a data change, not a rebuild.

The files are generated. `tools/sdkgen.sh <library>` reads the library's `.tbd` for the exact list of x86_64 exports and parses its headers with the Command Line Tools' libclang once for x86_64 and once for arm64. `tools/sdkgen/libraries` lists the supported libraries, including CFNetwork, SystemConfiguration, Security and CoreServices. An export whose declaration maps onto the engine's classes on both architectures crosses, blocks included, each written with its own declared signature; one that cannot cross correctly, because it is variadic, takes a `va_list`, a `long double` inside a structure or a callback, or a union or bitfield structure by value, returns a block without declaring that the reference is the caller's, or points at a structure whose layout differs between the architectures, binds as a stub that names itself when called unless a dedicated veneer handles it. `tools/sdkgen/overrides` holds what no header can say: the functions ocerz answers itself, the shapes of callback structures, and the calls a generic crossing would get wrong inside an emulator, such as `fork`, `exec`, `setjmp`, `dlopen` and `mmap`. Each run writes its coverage to `tools/sdkgen/baseline` and fails if a crossing was lost, and `tools/sdkgen/layout_check.sh` checks the generator's structure layouts against clang's own, using each architecture's type names where the SDK declares different records.

One library has no `.tbd` and no header in the SDK and is described by hand: `/usr/lib/libRosetta.dylib`, in `tools/sdkgen/own/libRosetta.tbd` and `tools/sdkgen/headers/libRosetta.h`. Programs open it by name. Apple's `libd3dshared.dylib`, which a Wine built with the Game Porting Toolkit loads for every 32-bit Windows program, calls `rosetta_get_runtime_version` through the pointer `dlsym` returned without checking it, so a process with no libRosetta ends in a call to address 0; Steam's Windows client stopped there with "Could not connect to Steam network". The version crosses to the native library, so it is the version of the Rosetta this Mac has, as in cache mode. `rosetta_is_current_process_translated`, and `rosetta_is_process_translated` for the guest's own pid, are answered by ocerz with yes: the native library would answer for the arm64 process ocerz is. The native suite (`tests/run_native_tests.sh`, case `native_rosetta`) checks the three answers.

## Guest application libraries

In native mode, `OCERZ_GUEST_ROOT` selects a directory mirroring absolute guest library paths. A supplied x86_64 image takes priority over its native API database, for startup imports and `dlopen`, while its system dependencies still use bridges. Without that variable, the loader checks `runtime/guest` beside ocerz; an empty value disables this lookup. An invalid supplied image is refused instead of silently replaced with native code. `tests/run_guest_library_tests.sh` checks guest execution, native fallback, runtime loading and architecture refusals under both the JIT and interpreter. Cache mode ignores this lookup.

## Safari on macOS 27

The x86_64 executable is only a launcher; the browser's application logic resides in the private Safari framework. Forwarding `SafariMain` to ARM code does not exercise that x86 logic, so that shortcut has been removed. Running Safari's application logic in native mode still requires a loadable x86 Safari framework and bridges for its dependencies. The installed x86 framework is in the shared cache, not a standalone file; an analysis-only extraction is not sufficient. Safari's existing cache-mode path remains available.

## Guest C++ runtime

`make guest-cxx` builds LLVM 21.1.8's libc++, libc++abi and libunwind for x86_64 into `runtime/guest`, using pinned source revision `2078da43e25a4623cab2d0d60decddf709aaea28`. It needs Git, CMake and the Command Line Tools; the first build downloads LLVM source. These are guest libraries, not Apple's cache and not ARM replacements: ocerz executes their x86 instructions through the JIT, while libc and pthread calls cross native bridges. Their vtables, RTTI and exception unwinder stay on the guest side. `_dyld_find_unwind_sections` supplies guest Mach-O unwind metadata, libSystem unwind imports resolve to the loaded guest unwinder, and C++ process and thread-local destructor callbacks cross back into guest code. Locale-aware `snprintf_l` has a format veneer for libc++'s numeric formatting. The generated libraries and build checkout are ignored by Git; run the build on a new checkout rather than expecting the binaries to be committed.

Programs built with GCC, or with Apple's compilers before libc++, import GNU libstdc++ from `/usr/lib/libstdc++.6.dylib`. Rosetta's x86_64 shared cache still has it; on Apple silicon only an arm64 build exists, whose objects, vtables and unwinder x86 code cannot share. `bash tools/fetch_guest_gnu_cxx.sh` fetches the x86_64 libstdc++ and libgcc_s of GCC 15.3 and GNU libiconv 1.19 from MacPorts, pinned by SHA-256, into `runtime/guest-gnu`, which the loader searches after `runtime/guest` (`OCERZ_GUEST_GNU_ROOT` names another directory, and an empty value disables it). GCC 15's libstdc++ still exports the old `std::string` and iostream ABI those programs were built against. The directory is ignored by Git and no release carries it, as with the 32-bit runtimes. VLC 2.2's matroska, DASH, live555, UPnP and taglib plug-ins load through it. Without it, a program importing libstdc++ stops with exit 71 and a line naming the script.

`make native-cxx` compares x86 JIT and interpreter execution with independently compiled ARM fixtures, including containers, strings, streams, regex, path manipulation, RTTI, nested exceptions, guest dylib unwinding, callbacks, static initialization, threads, condition variables, TLS destructors and futures. The gate requires positive JIT translation counts and native bridge crossings and checks that no x86 cache was mapped. `OCERZ_TEST_CACHE=1 make native-cxx` additionally checks the existing cache-mode exception fixture. The default cache mode is unchanged. Resolving the C++ imports is not full application compatibility: applications can still stop on unbridged APIs.

## Additional system frameworks

The macOS 27 databases add 97 callable CFNetwork exports, 166 SystemConfiguration exports, 632 Security exports and 1177 CoreServices exports. These are SDK-checked bridge signatures, not a claim that every API or application has been tested. Callback contexts for CFHost, CFNetService, proxy auto-configuration, dynamic-store sessions, network connections, reachability and preferences convert their retain, release and description functions into guest callbacks. Unknown context versions are refused. LaunchServices `LSOpen*` calls remain stubs because forwarding process launch unchanged could run application code outside ocerz.

`make native-frameworks` tests proxy dictionaries and local PAC scripts, asynchronous proxy callbacks, callback-context lifetimes, read-only system configuration, validation of a temporary self-signed certificate using only an in-memory trust anchor with network fetching disabled, and CoreServices file references. It compares JIT, interpreter and non-fastcall bridge output against a separately compiled ARM executable, checks positive translated-instruction and bridge counts, and requires native mode without the x86 cache. `OCERZ_TEST_CACHE=1 make native-frameworks` also compares cache mode. On 2026-09-20 the Steam bootstrapper's previous 18 unresolved framework imports all bind; with the guest C++ runtime it executed translated code and stopped at `_sscanf`, not at framework loading, which was not a successful Steam launch. One day later it was one; see [Compatibility](compatibility.md#steam-the-macos-client).

## Guest `va_list` formatting

The `vprintf`, `vfprintf`, `vsprintf`, `vsnprintf`, `vasprintf`, `vasprintf_l`, `vdprintf`, `vsnprintf_l`, `__vsprintf_chk` and `__vsnprintf_chk` bridges, and the `verr`, `vwarn` and `vsscanf_l` families, `NSLogv` and CoreFoundation's `...AndArguments` calls, read x86 register-save and overflow areas and build ARM argument slots using the existing format parser. They do not pass an x86 `va_list` directly to native code. `make native-formats` checks mixed integer and floating-point arguments past both register limits, copied and partially consumed lists, truncation, allocation, locale formatting, file descriptors, errno and fortified entry points in both engines and the non-fastcall bridge. A `long double` argument is read from the guest's overflow area and handed over as the host's long double, a double, so any value a double holds prints as it does on an Intel Mac (`%La` spells a double's hex digits rather than the x87 significand's, and values beyond a double's range print as infinity or zero); `%n` writes through the guest's pointer. The scanf family stores a long double conversion as a double widened to the guest's 80 bits, and takes positional arguments. A format that mixes positional and sequential arguments is refused. `OCERZ_TEST_CACHE=1 make native-formats` adds a cache-mode comparison.

## Calls out

Every export is twelve bytes of real x86: a move of the export's id into `r11`, then a jump through a slot that holds one address for the whole process, inside the trap window the decoder and both engines already watch. `src/bridge.c` catches the trap, or, from translated code, is called directly from inside the block that jumps to it. `src/abi.c` reads the arguments out of the guest's register state according to the function's signature, and `src/abicall.s` loads them into the arm64 argument registers and calls the real function. The signature matters because the two ABIs count integer and floating-point arguments in separate sequences, so one `double` in the middle of a signature moves nothing on one side and everything on the other. It also keeps widths honest: arm64 makes the caller extend a narrow argument, and a 32-bit result can come back with the upper half of the register dirty.

## Calls back

A native function that takes a function pointer calls it, and when the guest supplied that pointer it names x86 code native code cannot jump to. So a callback argument carries its own signature, `qsort` being `v(pLLc{i(pp)})`, and the guest function is bound to one slot in a fixed, assembled bank of 65536 arm64 trampolines. Native code receives the slot's address, and the same function always gets the same address. When native code calls the slot, the guest function runs on that thread with its arguments where System V expects them. A comparator can make bridged calls of its own, and nesting goes as deep as the guest's stack allows.

## Threads the guest never created

A framework calls back on threads of its own: libdispatch runs work on its workers, and a run loop or an audio device has a thread of its own too. Such a thread has no x86 registers and no guest stack. The first time one calls a guest function it is given a guest personality of its own: a cpu, a guest stack and a guest thread block behind `gs`, registered like any other guest thread and reused on every later call. Because a second thread running guest code is a second observer of guest memory, that also retires plain memory mode, as starting a guest thread already does. The personality is torn down when the host thread exits. `dispatch_async_f`, `dispatch_apply_f` spreading work across several workers at once, and guest work that makes bridged calls and nested callbacks of its own all run this way.

## Guest threads

`pthread_create`'s start routine is exactly such a callback, so guest threads need nothing further: the native `pthread_create` starts a host thread, that thread is given a guest personality on its way into the start routine, and the result comes back through `pthread_join`. Mutexes and condition variables are forwarded unchanged. That is sound because `pthread_mutex_t`, `pthread_cond_t` and the other pthread types have the same size, alignment and initializer values on x86_64 and arm64, so a mutex a guest initialized statically is already a valid native one.

## Stopping a thread

`thread_suspend`, `thread_resume` and `thread_get_state` are bridged, because garbage collectors use them: JavaScriptCore's allocator and Chromium's samplers stop every other thread and read its registers. The kernel call is the real one, since a cooperative stop leaves the suspend count where the caller can see it, and what makes it safe is refusing to leave a thread stopped in a place that would deadlock the caller. A thread holding the JIT lock or the map lock is one, which a per-thread critical depth records; a thread anywhere inside the host's own allocator is another, read off its stack, since the suspender's next `malloc` would wait for a lock it holds. Such a target is resumed and tried again. `thread_get_state` answers the guest's x86 registers, reconstructed from the arm64 registers the stopped thread was holding them in.

## Thread-local variables

A `__thread` variable is reached through a descriptor whose first word is a thunk the compiler calls with the descriptor in RDI, expecting the variable's address back in RAX. In cache mode that thunk is dyld's own x86 code from the shared cache. In native mode the synthesized libSystem exports `__tlv_bootstrap` and ocerz answers it: each image's descriptors are rewritten at load time with an ocerz key per image, and each thread keeps a table of its per-image blocks in its guest thread block, filled from the image's template on first touch and freed when the thread goes away. The thunk's convention preserves every register except RAX, and compilers rely on that, so its stub, unlike every other, saves `r11` across the trap.

## CoreFoundation

`/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation` is the second synthesized image, and its exports lead into the host's own CoreFoundation. A `CFTypeRef` crosses unchanged in both directions: a position-independent guest runs in the identity address map, so a native object is an address the guest can hold, compare and hand back, and the same object fetched twice is the same pointer. Its data symbols, `kCFAllocatorDefault`, `kCFTypeArrayCallBacks`, the `CFSTR` class reference and the rest, are exported as absolute addresses of the native variables themselves rather than as copies, so a `CFSTR` literal compiled into the guest is a valid native constant string and `&kCFTypeArrayCallBacks` is the address CoreFoundation knows. `Boolean` and `UniChar` travel as 8- and 16-bit classes, extended the way arm64 expects and x86 does not guarantee. A structure of function pointers passed by address, an array's or dictionary's callbacks or a timer's, observer's or source's context, is copied and each guest function in it is given a trampoline, while a pointer that already names native code, as every field of a copy of `kCFTypeArrayCallBacks` does, passes through unchanged. Opening the native framework runs its initializers, and `__CFInitialize` calls `setenv`, so the guest's environment is a copy taken before loading starts.

## Objective-C

libobjc and Foundation are synthesized too, and an Intel program that sends messages to Foundation objects runs against the native runtime with no x86 runtime of its own. Every class it names, `NSString` or the `NSConstantIntegerNumber` behind an `@42` literal, is exported as the native class itself. Before any guest code runs, each image's selector references are rewritten to the native runtime's selectors, so a guest compares selectors the way native code does. `objc_msgSend` and its super and `_stret` forms are answered by ocerz: it asks the native runtime for the receiver's class and the method's type encoding, turns the encoding into a signature, caches it per class and selector, and sends the message through the native `objc_msgSend` under that signature, with a structure result such as an `NSRange` or a `CGRect` placed wherever each ABI wants it. A method the class does not implement is signed through `methodSignatureForSelector:` and forwarded natively. A nil receiver answers zero. Foundation's methods declared with an ellipsis, `stringWithFormat:`, `arrayWithObjects:` and the rest, are listed by name, since an encoding does not say a method is variadic, and their extra arguments are gathered from where System V left them and packed into eight-byte stack words as Apple's arm64 expects. The printf family, `NSLog` and `CFStringCreateWithFormat` work the same way: the format string says what each argument is, and the arguments go to the native `v` form as a `va_list`. An uncaught Objective-C exception is reported with the bridged call it escaped from before the process ends as it would natively.

## Classes of the guest's own

A program that defines Objective-C classes, subclassing `NSObject` or `NSView`, has them realized by the native runtime in place: the class structures the Intel compiler emitted are laid out the same on both architectures, so ocerz rewrites each method list to hold native trampolines into the guest's x86 methods, points the class at it and hands the class to `objc_readClassPair`, superclasses first. The guest's own references to its classes stay valid, native code calls a guest `-drawRect:`, `-hash` or `-compare:` like any other method, and the runtime slides a subclass's instance variables past the native superclass's arm64 size and writes the offsets the guest's code reads. Categories are added to guest or native classes, protocols are matched to native ones by name or registered, and `+load` methods run before main, followed by every guest image's C and C++ initializers, a library's before the program's. A method whose types cannot cross is installed as a stub that names itself if native code calls it, and the guest's own sends of it go straight to its x86 code: VLC initializes its menu items with a union by value. A subclass that reads a native superclass's instance variable through its `_OBJC_IVAR_$` symbol, as VLC does `NSWindow`'s `_styleMask`, gets the native runtime's offset for it, since the object is the native class's. `NSBundle`'s `bundleForClass:` finds the bundle of the image ocerz mapped a guest class from, which Sequel Pro loads its nibs through. The trampoline bank holds 65,536 methods, sharing one parsed signature per distinct type string.

## Blocks

A block is an object whose third word is the function that runs it, called with the block itself as its first argument, and whose descriptor holds its size, the helpers that copy and dispose of what it captured, and its signature. The layout, the flags and the signature strings are the same on x86_64 and arm64, and in native mode the guest's `__NSConcreteStackBlock` and its siblings are the native classes, so a block the guest made is a well-formed native block in every word but its functions, which are x86 code. So a block crosses as a pointer that is converted, class `k` in the notation with the block's declared signature in braces: `dispatch_async` is `v(pk{v()})`, and an `@?` in a method's type encoding is `k{}`, because the block carries its own signature and that is the one used. A guest block handed to native code becomes a native wrapper: a block whose invoke is a trampoline of the callback bank bound to the guest block's own function under the guest block's own signature, whose first argument the trampoline turns back into the guest block, and whose dispose helper releases the guest block. A global guest block gets one global wrapper for the life of the process, a heap block the same wrapper for as long as that wrapper lives, and a stack block is first copied to the heap guest-side, its copy helper running as guest code. A native block handed to guest code, as the completion handler a native API passes to a guest method, or as the block a function returns, becomes a guest view whose invoke is a twelve-byte x86 trampoline in a guest page, so guest code calls it the way it calls any block, and the trampoline calls the native block under its own signature. Either wrapper handed back to the side that made the block turns into the block again. Both are heap or global blocks with native helpers, so `Block_copy`, `Block_release`, `objc_retainBlock` and the rest are right on them from either side. The block runtime a guest imports is libclosure's own except where libclosure would run a guest helper as arm64 code: `_Block_copy`, `objc_retainBlock` and `_Block_object_assign` copy a guest stack block, and a `__block` variable still on the stack, guest-side, and give the heap copy helpers that are callback trampolines, so the native `_Block_release` that finally frees it runs the guest's dispose helper as guest code. An `id` argument that holds a guest block where the class's own encoding says `@` crosses as a block when the receiver's method signature says `@?`, which is what an `NSXPCConnection` proxy's methods look like, and a protocol of the guest's own carries its extended method types into the native runtime, which `NSXPCInterface` needs to describe a reply block. Stickies, which stopped at its first `dispatch_once`, now runs: it opens a note window and stays up.

## Applications

Native Foundation decides which bundle is the main one, what the process is called and what its arguments were by asking the process, and the process is ocerz. So ocerz answers for the guest before anything asks. Before a framework is loaded, the host's own `argv`, `argc` and program name become the guest's, and the first framework opened opens CoreFoundation with `CFProcessPath` naming the guest's executable, which CoreFoundation honours in an unrestricted process and keeps once its initializer has read it. The variable is gone again as soon as that initializer returns, so neither the guest's environment nor a child it starts inherits it. `[NSBundle mainBundle]` and `CFBundleGetMainBundle` are then the application's bundle, with its Info.plist and resources; `NSProcessInfo`, the prefix `NSLog` writes and `getprogname` name the application; LaunchServices registers the process under the bundle's identifier; `_NSGetArgv`, `_NSGetArgc`, `_NSGetEnviron` and `_NSGetProgname` answer the same variables as the guest's `NXArgv`, `NXArgc`, `environ` and `__progname`; and `_NSGetExecutablePath` and `_NSGetMachExecuteHeader`, which host dyld would answer for ocerz, are answered by ocerz for the guest. `NSApplicationMain` crosses as an ordinary call. It reads the Info.plist, looks the principal class up by name, loads the main nib or storyboard out of the application's bundle, instantiating the guest's own classes by name, and runs the application on the main thread with every delegate method and action a call back into guest code. When the application terminates, the host's `exit` runs the guest's `atexit` handlers and flushes its output, and the process ends with the status it was given. The x86_64 slice of Image Capture runs this way: its principal class is an `NSApplication` subclass of its own, its window, split view and toolbar come out of its storyboard as classes of its own, and it opens that window and quits with status 0 when asked to.

## Loading code at run time

Host dyld has never heard of an image ocerz loaded, and the host's `dlopen` would load arm64 code, so `dlopen`, `dlsym`, `dladdr`, `dlclose`, `dlerror`, `dlopen_preflight` and the dyld calls a program walks its images with are answered by ocerz's own loader. A guest x86_64 dylib or bundle is mapped and its whole closure bound first; only then is it listed, its thread-local variables registered, every `_dyld_register_func_for_add_image` callback called for it, its selectors rewritten and its classes, categories and protocols defined in the native runtime, and then, image by image with dependencies first, its `+load` methods and its initializers run on the calling thread, the order dyld uses. A load that cannot bind, because a symbol is missing or a dependency will not load, fails with dyld's own wording, `Symbol not found` or `Library not loaded`, and leaves nothing mapped behind it. A path resolves as dyld resolves it, `@executable_path`, `@loader_path` and `@rpath` against the calling image, a bare name through the library search paths, and a library a database describes, reached by its install name, a symlink such as a framework's top-level binary, or an alias the host's shared cache knows such as `/usr/lib/libc.dylib`, answers with its synthesized image. An arm64 library with no database, on disk or in the host's cache, is refused with `native library without an API database`. A system library no Mac with Apple silicon has at all, under `/System/Library` or `/usr/lib` and neither on disk, in the host's cache, in a guest root nor in a database, is one Apple shipped for Intel Macs and Rosetta's cache still holds: QTKit, VideoDecodeAcceleration, the 0.9.x libcrypto. Its imports, for the program or for a plug-in it opens, bind to stubs answering 0 or nil, each named on standard error as it binds, rather than refusing the whole program over it; Transmission and Sequel Pro link the old libcrypto through Sparkle, and VLC's interface links QTKit for its capture panel alone. `OCERZ_NO_STUB_REMOVED=1` refuses them again, and `OCERZ_STUB_MISSING=1` stubs any import that does not bind. A handle is the image's mach header, with the low bit set for `RTLD_FIRST`, and `dlopen(NULL)` answers `RTLD_DEFAULT`, as dyld does; `dlsym` searches with dyld's order for a handle and its dependencies, `RTLD_DEFAULT`, `RTLD_NEXT`, `RTLD_SELF` and `RTLD_MAIN_ONLY`, `RTLD_LOCAL` hides an image from the global searches, and a plug-in bundle linked with `-bundle_loader` binds to the classes and functions of the program that loads it. `dladdr` names a guest function from its image's symbol table and a synthesized library's export from its export trie, and an address in native memory, such as a data export's target, is answered by the host's own `dladdr`. The image list is the program and then every image the loader holds, the synthesized libraries among them, since those are the libraries x86 code expects to find there; the program's SDK, minimum OS and platform come from its own `LC_BUILD_VERSION`. `dlerror` is kept per thread in guest memory, and nothing is ever unloaded, so `dlclose` answers 0.

## Signals

A signal handler is x86 code, so a native `sigaction` cannot be handed one. `sigaction`, `signal`, `sigprocmask`, `pthread_sigmask`, `sigaltstack`, `raise`, `kill` and `pthread_kill` are answered by ocerz itself, against the same handler table, masks and alternate stacks the syscalls change in cache mode, and a handler is entered through a small x86 trampoline ocerz writes into guest memory in place of the `_sigtramp` an x86 libc would supply. A handler runs on the state after the call that raised it, so `raise` returns with its handler already run, and a signal unblocked by `sigprocmask` is delivered before that call returns. A `kill` of the process's own pid whose signal the guest ignores or leaves to its default action is sent to the process, as the guest asked, rather than to the calling thread as `raise` sends one, because a dispatch signal source, which watches through a kqueue, sees only a signal sent to the process. A signal from outside, or from another thread, is delivered when the receiving thread's next bridged call returns, the way cache mode delivers one at the next syscall; a thread spinning in its own code without calls does not see it in either mode.

## Files, memory, jumps and processes

Four more groups of libSystem calls cannot cross by signature, and ocerz answers them itself, in `src/sysbridge.c`. `open`, `openat`, `fcntl`, `ioctl`, `sem_open`, `shm_open`, `semctl` and `ulimit` are declared with an ellipsis that stands for one argument, or two, whose presence and type the named arguments decide: the handler reads it where x86-64 left it, only when the call uses it, and calls the host function through its real variadic prototype, so a mode reaches `open` only with `O_CREAT` and `fcntl` translates its argument only for the commands that take a pointer. Every structure those calls point at, `struct flock`, `fstore_t`, `struct winsize`, `struct termios`, `struct semid_ds` and the rest, has the same layout on both architectures, which was checked rather than assumed. `mmap`, `munmap`, `mprotect`, `madvise` and the Mach `vm_allocate`, `vm_deallocate` and `vm_protect` calls run the code the syscalls and Mach traps run in cache mode, so guest memory comes out of the guest arena, is accounted for in 4 KB pages, and code a guest writes into a mapping and then makes executable is translated afresh; a range ocerz never mapped, a page from the host's `malloc` or a list a native Mach call returned, goes to the host kernel. `setjmp`, `sigsetjmp`, `longjmp` and their relatives save and restore the guest's own registers, signal mask, alternate-stack state, MXCSR and x87 control word in Apple's x86_64 `jmp_buf` layout, so a jump out of a signal handler works as it does natively. A jump from inside a callback a native function made, a `qsort` comparator say, to a `setjmp` taken before that call would leave the native function's frames behind, and is refused by name rather than performed. `fork`, `vfork`, the seven `exec` functions, `posix_spawn`, `posix_spawnp`, `system` and `popen` go through the fork, exec and spawn that cache mode's syscalls use, so every program a guest starts runs under ocerz, in native mode, with the `argv` the guest built, `argv[0]` included, and a script starts under its `#!` interpreter. What runs is decided as in cache mode: a universal binary runs its x86_64 slice under ocerz, and a program with an arm64 slice and no x86_64 slice runs natively, as it would under Rosetta. `system` and `popen` run their command under `/bin/sh`, as Apple's x86 libc does, and on macOS that is `bash`, which links libncurses, so native mode synthesizes that library as well. A fork child is a working native-mode process, whose bridged calls, callbacks and new threads behave as the parent's; only a `fork` inside a native callback that translated code called is refused, because the child cannot return into translations it does not inherit.

## Data exports

Not every import is a function. A stack-protected program reads `___stack_chk_guard` in every function prologue, so the synthesized libSystem exports it as a slot of its own holding a random canary drawn when the image is built. Every other variable is exported as the native variable itself, an absolute address in the export trie: `___stdoutp` and `___stderrp` are the host's `FILE`s, so the x86 `getc` and `putc` macros read the native buffers, whose layout is the same on both architectures; `__DefaultRuneLocale` is the host's table the `ctype` macros read; `_environ` is the host's environment, which is the guest's. A variable that holds a function pointer the guest could overwrite, such as `_vprintf_stderr_func`, is left out, because native code would call whatever x86 address the guest stored there.

## Faults

A bridged call is the one place a thread the guest drives runs native code. A fault during one is reported as such, naming the call and saying whether the faulting address was in guest space, meaning the guest passed a bad pointer, or outside it, meaning ocerz marshalled the call wrong. The process stops there, because a native frame can be neither resumed nor unwound:

```text
ocerz: BRIDGE-FAULT[35366] SIGBUS inside a bridged call, not in guest code
ocerz:   call=/usr/lib/libSystem.B.dylib:_strlen sig='L(p)' host_fn=0x18980eac0 depth=1
ocerz:   cause: the fault address is in guest space, so the guest passed a bad pointer to _strlen
```

One fault inside native code is expected and not reported: the native Swift runtime calling a guest Swift class's destroy function, which ocerz runs as guest code instead, as [Swift](#swift) describes. A guest fault inside a callback is the guest's own and is handled the ordinary way. A guest writing into a page it has already executed still has its translation invalidated and carries on, even when the write came from a bridged `memcpy`.

## Runtime-created classes

`objc_allocateClassPair`, `class_addIvar`, `class_addMethod` and `objc_registerClassPair` work in native mode. Added guest methods receive native callback trampolines from their Objective-C type encodings, including floating-point and structure arguments and results. This also lets a guest's `+resolveInstanceMethod:` install its implementation on demand. Adding an inherited-method override or allocating a new class invalidates cached message signatures, so an old signature is not reused after a method changes or a disposed class's address is recycled. Unsupported method encodings stop with a named error before installing an unsafe implementation. The `native_objc_runtime` fixture compares native-mode JIT and interpreter results with arm64 and cache-mode execution.

## Swift

A Swift program carries no runtime of its own. It links `/usr/lib/swift/libswiftCore.dylib`, which on a current macOS is arm64 code inside the shared cache, and Swift's calling convention, metadata and generics give no signature a crossing could convert. So native mode runs the Swift runtime as guest code. `make guest-swift` downloads the swift.org 6.4.0 toolchain package, checks its SHA-256 and its Developer ID signature, and copies the x86_64 slices of the thirteen runtime libraries, `libswiftCore`, `libswift_Concurrency`, `libswift_StringProcessing` and the rest, into `runtime/guest/usr/lib/swift`, with the Swift project's license beside them as `LICENSE.swift.txt`. The lookup described under [Guest application libraries](#guest-application-libraries) then loads them in place of the native databases. `OCERZ_SWIFT_PKG` names a package already downloaded, and `OCERZ_SWIFT_BUILD` the scratch directory, which holds only the package and is emptied after the copy. Every Swift call stays x86 code, and only the runtime's own calls into libSystem and libobjc cross, as a C program's do.

Most of those calls are ordinary crossings. Four kinds are not, and ocerz answers them itself:

- On Darwin a Swift class is an Objective-C class, and the runtime expects libobjc to know it. A guest image's Swift classes are defined in the native runtime like its Objective-C ones, with the Swift bits kept in each class's data word, which both runtimes read. A class whose metadata the Swift runtime has to complete first waits until the runtime registers it through `_objc_realizeClassFromSwift`; the classes it instantiates while running arrive through `objc_readClassPair`; and a specialization the compiler emitted ahead of time, which no class list names, is defined the first time it reaches the native runtime. The guest runtime's own root class, `Swift._SwiftObject`, is defined like any other, which is why native mode now accepts root classes.
- The runtime installs hooks into libobjc, `objc_setHook_getClass`, `objc_setHook_getImageName` and `objc_setHook_lazyClassNamer`, and asks through `objc_addLoadImageFunc` to see every image. Each hook runs behind a native wrapper that calls the guest's function and falls back to the hook it displaced, and the image function is called for every guest image, including each one a `dlopen` loads later.
- The runtime keeps its exclusivity-checking state in one of Darwin's reserved thread-specific data keys, which it uses by number without creating it. Native mode backs keys 10 to 255 with the guest thread block, as it does the keys `pthread_key_create` makes, and `pthread_key_init_np` records a destructor for one.
- Darwin's Swift runtime releases an `AnyObject` value with a plain `objc_release`, and every element of an array of class instances is stored as one; libobjc hands a Swift object on to `swift_release`. The native libobjc would hand it to the native Swift runtime, so the guest's `objc_release` of a guest Swift object goes to the guest's own `swift_release` instead. When native code drops the last reference itself, as an autorelease pool the native runtime drains does, the native `swift_release` calls the class's destroy function, which is x86 code. That call faults, and ocerz recognizes it by the object Swift passes in its context register, runs the destroy function as guest code, and returns to the native caller. Freeing a million objects through arrays takes 130 ms, against 52 ms under Rosetta.

Swift Concurrency runs on its own guest runtime, `libswift_Concurrency`, whose executor is libdispatch's thread pool, and needs two things from native mode beyond the voucher and recursive-lock calls it makes. An asynchronous `main` ends in `dispatch_main`, which in libdispatch ends the main thread; native mode runs the native main run loop there for good instead, which drains the main queue that main-actor jobs are sent to. And the runtime makes its sleep deadlines out of nanoseconds and hands them to libdispatch as a `dispatch_time_t`, because on an Intel Mac a tick is a nanosecond. On Apple silicon it is 125/3 of one, which put every `Task.sleep` deadline about forty times the machine's uptime in the future. So a `dispatch_time_t` crosses in Intel's units: `dispatch_time` answers nanoseconds, and `dispatch_after`, `dispatch_after_f`, `dispatch_source_set_timer` and the `wait` functions convert what they are handed to host ticks, while wall-clock times, which are nanoseconds on both, pass as they are. `mach_absolute_time` and `mach_timebase_info` stay the host's, so a host time a native framework hands back, a CoreAudio timestamp or a display link's, still compares with them. Actors, task groups, `async let`, detached tasks, the main actor, cancellation and `AsyncStream` give the arm64 build's output under both engines.

`make native-swift` runs `tests/run_native_swift_tests.sh`. It compiles each fixture for x86_64 and arm64 from the same source and module name, and the x86_64 build under `-native` must print exactly what the arm64 build prints, under the JIT and under the interpreter. `native_swift` covers classes, generics, protocols with associated types and existentials, enums, errors, closures, `Mirror`, key paths, Unicode strings, a `Regex` built at run time and a weak reference that must read nil once its object is gone. `native_swift_release` covers the release paths above, and requires the destroy crossing for three objects whose last release comes from a natively drained pool. `native_swift_concurrency` is the Concurrency program just described, and `native_dispatch_time` times one call of each libdispatch function that takes or returns a `dispatch_time_t`, from C, so a failure points at the boundary rather than at the Swift runtime. The suite skips without the guest Swift and C++ runtimes or without a `swiftc`.

`make guest-swift-overlays` copies the seven x86_64 Swift overlay dylibs Xcode keeps under `Toolchains/XcodeDefault.xctoolchain/usr/lib/swift-5.0/macosx` — `libswiftFoundation`, `libswiftCoreFoundation`, `libswiftCoreGraphics`, `libswiftIOKit`, `libswiftDispatch`, `libswiftDarwin` and `libswiftObjectiveC` — into `runtime/guest/usr/lib/swift`, beside the swift.org runtime libraries, and rewrites their `@rpath` install names to `/usr/lib/swift`. These are Apple's binaries copied from the Xcode on the machine running the script; `runtime/guest` is ignored by Git and no release carries them. The Foundation overlay is Xcode's Swift 5.0 back-deployment build, `libswiftFoundation` 1001.0.82 built against the macOS 10.14 SDK, so Foundation API introduced later is not in it. Apple's shared-cache copies are not usable this way: extraction drops the chained fixups these images need. With the guest C++ runtime also installed, `import Dispatch` then loads `libswiftDispatch.dylib` as guest code; its remaining Foundation, CoreFoundation, libSystem and libobjc references still cross through the native bridges.

`make native-swift-overlays` runs `tests/run_native_swift_overlay_tests.sh`. It compiles `tests/dynamic/native_dispatch_overlay.swift` and `tests/dynamic/native_foundation_overlay.swift` for x86_64 and arm64. Dispatch must print the same minimal `DispatchGroup`/`DispatchTime` round trip under `-native` with the JIT and interpreter as the arm64 build. Foundation first runs with `OCERZ_SWIFT_FOUNDATION_OVERLAY` unset, empty or `0` and must stop with exit 71 naming unresolved `_$s10Foundation` imports; with `OCERZ_SWIFT_FOUNDATION_OVERLAY=1` the `NSString`/`Data`/`Date` check must print the same under both engines. `tests/dynamic/native_foundation_classes.swift`, also run with the variable set, hands native Foundation strings, arrays, sets and dictionaries the guest's Swift runtime made, and checks that each is the `NSString`, `NSArray`, `NSSet` or `NSDictionary` it should be, that the guest finds its own string class by name, and that `replacingOccurrences`, `trimmingCharacters`, `range(of:)`, `uppercased`, `String(format:)` with `%@`, `componentsJoined(by:)`, `as! [String]`, `as! Set<String>` and `Data(base64Encoded:)` print what the arm64 build prints. It checks that `libswiftCore`, `libswiftDispatch` and, for the opt-in run, `libswiftFoundation` came from the guest root. It needs `make guest-cxx guest-swift guest-swift-overlays` and skips without them.

Foundation's Swift interface is exported by Foundation.framework itself, so its API database has stubs rather than bridges for the `_$s` names a Swift program imports. The Foundation redirect is therefore opt-in: `OCERZ_SWIFT_FOUNDATION_OVERLAY=1` makes native mode load `libswiftFoundation.dylib` from the guest root for those imports and answer there, while Foundation's Objective-C classes, C functions and constants still cross through the virtual framework and CoreFoundation bridges. The variable gates only this redirect and is off unless it has a non-empty value other than `0`; Dispatch's overlay is unaffected. It is off by default because the native runtime can answer with an arm64 tagged pointer that x86_64 Swift does not expect, which can crash unpredictably; without an enabling value the program keeps the exit-71 refusal. One source of such pointers was the guest runtime itself: it bridges a string literal longer than fifteen bytes by asking `NSIndirectTaggedPointerString` for `+newIndirectTaggedNSStringWithConstantNullTerminatedASCIIBytes_:length_:`, and the native class makes it in arm64's format even with `OBJC_DISABLE_TAGGED_POINTERS` set, so native mode answers the guest's lookups of that class by name with nil and the runtime makes a string object of its own instead; `native_foundation_literal` runs twenty times under the JIT to pin it. `OBJC_DISABLE_TAGGED_POINTERS=YES` itself breaks native Foundation's own key-value observing and literal bridging, in arm64 builds as well. The runtime's `#available` checks, Foundation's `Calendar` among them, ask `os_system_version_get_current_version`, which crosses, and its fatal errors, which it writes to stderr and then to `asl_log`, now stop the program with its own message rather than at a stub. SwiftUI, Combine and every other framework with a Swift interface remain open.

A Swift program whose process loads native Foundation, as `import Dispatch` already does, has two Swift runtimes in it: native Foundation loads the native `libswiftCore`, and the guest brings its own. Both define the same Objective-C classes, `Swift._SwiftObject`, the string, array, dictionary and set storage, `__SwiftValue` and the `__SwiftNativeNS*Base` roots among them, and each pair must stay two classes, since the Swift metadata around each is its own runtime's. The native runtime prints one `Class … is implemented in both` line on stderr for each, 43 for such a program (42 from `libswiftCore`, one from `libswiftDispatch`) and 14 more with the Foundation overlay, none for a program that never loads Foundation, and keeps answering the native class for the name. Native code is right to get that answer and the guest is not: the guest's runtime finds its `__SwiftNativeNSStringBase` and its siblings by name to move them from `NSObject` to under `NSString`, `NSArray`, `NSDictionary`, `NSSet`, `NSMutableArray` and `NSEnumerator`, and it was moving the native ones, so a guest string reached native Foundation as an object with no `stringByReplacingOccurrencesOfString:withString:` and a guest array failed `NSArray`'s own type check. So each class of an image loaded from the guest root whose name the native runtime answers with a native class is recorded with that twin, and the guest's `objc_getClass`, `objc_lookUpClass`, `objc_getRequiredClass`, `objc_getMetaClass` and `NSClassFromString` answer the guest's class instead, in the same function that hides `NSIndirectTaggedPointerString`. An application's own class that happens to share a system class's name is left as it is: natively the system's class answers its name, and it still does. The guest runtime moves its bases lazily, from bridging code that the Foundation overlay, a Swift 5.0 build, partly inlined before that call existed, so native mode calls the guest's `swift_stdlib_connectNSBaseClasses` once itself, as soon as the guest `libswiftCore` is loaded and before any initializer runs. The duplicate lines still print, because renaming either copy would change what `class_getName` answers; what they warn of is left only where native code looks such a class up by name and is handed a guest object of it. `OBJC_DEBUG_DUPLICATE_CLASSES=NO` in the environment ocerz starts with silences them, along with every other duplicate the native runtime would report.

## What is not bridged

An export with no bridge behind it names itself and stops with exit status 72. An import that never bound at all stops the process with 71 before the guest runs, so the two failures stay distinguishable. An import is looked for only in the library it names: a CoreFoundation import CoreFoundation does not export is reported as missing rather than bound to a libSystem export of the same name. A static image is refused outright.

```text
$ ./ocerz -native ./read_number
ocerz: bridge: /usr/lib/libSystem.B.dylib _scanf not implemented
```

A variadic function crosses only through a veneer that knows where its named arguments stop and what the rest are. Apple's arm64 passes every variadic argument on the stack in eight-byte slots and uses no floating-point register, the opposite of its packing for an ordinary call, so a fixed signature would be wrong. The printf family, `NSLog`, CoreFoundation's format functions and Foundation's variadic methods have veneers, and `open`, `fcntl`, `ioctl` and the other calls whose optional argument is fixed have handlers of their own; `scanf` and the rest do not yet. A structure passed or returned by value is written with its members in braces, `{LL}` for `NSRange` and <code>&#123;{dd}{dd}}</code> for `CGRect`, and crosses as bytes gathered from wherever one ABI put it and scattered to wherever the other wants it: System V classifies a small structure eightbyte by eightbyte and returns anything over sixteen bytes through a pointer in RDI, while Apple's arm64 passes up to four floats or doubles in vector registers, any other structure over sixteen bytes as a pointer to a copy, and returns the largest through x8.

## What a crossing costs

A `getpid` crossing costs about 17 ns on an Apple M5, measured as a guest loop making ten million calls and timing itself, against 0.3 ns per iteration for the same loop with no call. An Objective-C send, `-[NSString length]`, costs about 28 ns. The eleven string and memory routines named under [Performance](performance.md#what-makes-it-fast) do not cross at all: a short `strlen` costs 2 ns where its crossing cost 17, and a 48-byte `memcpy` 3 ns where it cost 21.

| guest loop, ns per iteration | trap path (`OCERZ_NO_BRIDGE_FASTCALL=1`) | default | arm64 build |
| --- | --- | --- | --- |
| `getpid` | 40.5 | 17.0 | 0.7 |
| `strlen` of a 12-byte string | 42.0 | 2.0 | 0.9 |
| `memcpy` of 48 bytes | 45.6 | 3.0 | 2.7 |
| `-[NSString length]` | 51.3 | 28.3 | 3.6 |
| `qsort` comparator, per call back into guest code | 426 | 430 | 3.1 |

The first three rows were measured on 2026-09-21; the last two are older measurements on the same machine. With `OCERZ_NO_LEAF_INPLACE=1` the `strlen` row reads 17.3 and the `memcpy` row 20.8.

A fault inside one of those routines is the guest's own. The routine runs with the guest's registers still in host registers and never writes the link register, so the handler attributes the fault to the branch that reached it, recovers every guest register from the faulting thread, and delivers the signal at the stub's instruction: a guest that hands `strlen` a bad pointer and has a `SIGSEGV` handler gets its handler, with `rbx` and `r12` to `r15` holding what the caller left there (`sys_strings_fault` in `tests/run_native_tests.sh`). A fault inside any other bridged call is still several native frames deep in code ocerz can neither resume nor unwind, and ends the process with a report naming the call.

Translated code does not take the trap. When the JIT translates a stub it calls the bridge from inside the block and then returns to the caller with a real `ret`, so the host return predictor stays in step with the guest's calls, where the trap path left the block, reached the bridge through the run loop and came back through the dispatcher. Only the xmm registers an export's signature reads or writes are spilled around the call, because System V leaves every xmm register volatile across a call; `__tlv_bootstrap` and `___chkstk_darwin`, whose callers rely on every register surviving, spill all sixteen. A signature whose arguments all fit in registers crosses without building a stack block, and FPCR is written only when the guest's rounding mode is not already the default. A crossing that delivers a signal, retires translated code or has to stop the thread goes back through the dispatcher.

A Wine process, whose low 4 GB live elsewhere, makes its crossings from inside the block as well. Up to and including 1.0.6 it did not: every call into a Mac library left its block for the trap, 47 ns for `getpid` and 70 ns for an Objective-C send against 19 and 41 now, measured in a program linked the way Wine's loader is. A session of Wine's `cmd /c ver` in native mode made 454,000 of its crossings through the trap before and makes 11,000 that way now. `OCERZ_NO_LOW_BRIDGE_FASTCALL=1` goes back, and `native_low_fastcall` in the native suite counts both ways with `OCERZ_BRIDGESTAT`.

The string and memory routines are answered in place there too, with their pointers translated the way cache mode's are: `strlen` on short strings took 8.3 times Rosetta's time in that layout while every call crossed, and takes 0.84 to 1.07 times now; copies of up to 4 KB went from 1.2 times to 0.73. A fault inside one reaches the program's handler, where a fault inside a crossing ends the process: `memcpy` onto a read-only page did. `OCERZ_NO_LEAF_LOW=1` goes back, and `native_leaf_low` pins it.

A call back into guest code is the expensive direction: about 430 ns, most of it three system calls that save and clear the signal mask and the alternate-stack state for the callback's fault recovery point, and a copy of the 6 KB cpu.

Against cache mode, the cost shows only in code that crosses in a tight loop. Each ratio is the paired delta over the kernel at its default size and at half of it, on an Apple M5:

| kernel | native vs cache | trap path vs cache | why |
| --- | --- | --- | --- |
| `str` | 1.03x | 15.0x | `strlen` on short strings; answered in place by default, one crossing per call on the trap path |
| `memcpy` | 0.99x | 2.33x | copies of up to 4 KB; answered in place up to 16 KB, by the host's `memmove` above that |
| `hash` | 0.99x | 0.99x | no bridged calls |
| `depchain` | 1.01x | 1.00x | no bridged calls |

Guest code that never crosses pays nothing, which is why the last two rows are at parity. The table is from 2026-09-21; before the in-place routines the first two rows read 5.05x and 0.97x by default.

The mode is process-wide and fixed before the VM starts, because the JIT materializes its trap-window bounds once, and a spawned child inherits it through `OCERZ_MODE`, even one started with no environment at all. `tests/run_native_tests.sh` pins all of this end to end. `tests/unit/test_apidb.c`, `test_vdylib.c`, `test_bridge.c`, `test_abi.c`, `test_callback.c`, `test_objcbridge.c` and `test_blocks.c` pin the database format and its refusals, the synthesized image, the crossings built from the database and the calls ocerz answers itself, argument placement across the signature space, the trampoline bank, the Objective-C encodings, formats, sends and class realization, and the block wrappers, their lifetimes and the guest's block runtime; `test_syscall.c` pins the argument vector and environment a spawned or exec'd child is started with.

## Will a program run?

`ocerz -check` answers that without running the program. It loads the program,
an application bundle or its executable, and every library it loads at launch
as native mode would, binds every import, and stops before any of the
program's code runs. Then it says how each import will be answered:

- it crosses to the Mac's own framework (a `fn` or `data` record);
- ocerz answers it (a `special` or `var` record, an Objective-C ivar offset,
  the lazy binder);
- it binds in the program's own code or a guest library, such as the guest
  C++ runtime;
- it binds to a stub, and the program stops with a named message if it ever
  calls it, which many programs never do with most of what they import;
- it binds to a placeholder (`OCERZ_STUB_MISSING=1`, or a library macOS
  removed);
- it is missing, and native mode will not start the program; `no-library`
  when native mode has nothing for the library at all;
- it is a lazy flat-namespace import that nothing loaded at launch defines,
  and binds when it is first called, as under dyld, to whatever the program
  has loaded by then.

```sh
./ocerz -check /Applications/Some.app             # a summary, then every stub and missing import
OCERZ_CHECK_ALL=1 ./ocerz -check Some.app         # every import: kind, library, name, reason, importer
```

It exits 0 when everything binds to something that runs, 1 when some imports
are stubs or placeholders, and 71 when native mode would refuse the program. It
cannot see the libraries a program `dlopen`s later, or the Objective-C messages
it sends, which cross by selector while it runs.

`tools/native-coverage.py` runs the check over many programs (`--scan
/Applications` finds every app bundle with an x86_64 executable) and ranks
what native mode lacks by how many programs import it: libraries it has no
database for, the Swift names in libraries it has, and every C or Objective-C
stub with the reason it is one. That is the order in which bridging would let
the most programs run. `--anonymous` numbers the programs instead of naming
them, for a report that is shared.

On 29 October 2026 one Mac's programs went through it: the three Intel-only
apps installed there and the x86_64 slices of 27 third-party universal apps.
Six bind completely, and ten bind with a few stubs they may never call.
Fourteen are refused. Eleven of those are refused only for Swift: the Swift
runtime, SwiftUI, Combine and the Swift overlays of Foundation and the other
frameworks. One is refused for AdSupport, one for libffi, and one for names it
expects another of its libraries to supply in the flat namespace. Among C and
Objective-C names, the gaps most programs import are GSS's Kerberos functions
(ten programs; stubs, because their structures are packed differently on
Intel), `pthread_cancel` (nine), `syscall`, `objc_loadClassref` and
`sqlite3_vfs_find` (seven each), and `JSClassCreate`, malloc's fork hooks and
libxml2's parser contexts (six each).

The program refused for flat-namespace names now binds completely, with a few
stubs. Three loader bugs stood in its way. A flat import was looked up as each
library loaded, so it missed a name defined by a library loaded later in the
same launch; dyld loads them all first. A chained-fixups import table whose
imports carry addends, with 8- or 16-byte entries, was read as 4-byte entries
and bound the wrong names. Both of those affected cache mode too. And in
native mode a lazy flat import that nothing defines at launch now waits for
its first call. The last import it lacked, TWAIN's `DSM_Entry`, now has a
database.

On 17 November 2026 the survey ran again, over 39 programs, and the gaps it
ranked highest that could be closed without a new mechanism were closed.
`syscall` and `__syscall` are answered by ocerz's own system call layer, the
one behind the `syscall` instruction in cache mode, instead of stopping the
program: the native functions would have handed the host kernel the guest's
structures. Functions the system exports and its headers do not declare, or
declare only on request, have signatures in `tools/sdkgen/overrides`: `isnan`
under its own name, `lgamma_r`, the `realpath` of old binaries,
`objc_loadClassref`, CoreFoundation's hash functions, CoreVideo's Metal
texture cache, and malloc's fork hooks, which do nothing because the fork a
guest makes is ocerz's and takes malloc's locks itself. AddressBook's C
interface is read from its own headers, 95 functions. And libxml2's parser
context, XPath context and I/O buffers, which hold function pointers but are
only ever built by libxml2, are opaque records as `FILE` is, so 214 more of
its functions cross; the push parser crosses when it is given no SAX handler
and is refused by name when it is given one. Seven programs now bind
completely and eleven with stubs, where five and thirteen did; among C and
Objective-C names, imports stubbed for want of a declaration fell from 325 to
237 and for a structure of callbacks from 222 to 92. The 21 refused programs
are refused for Swift, all but two.

`pthread_cancel`, which twelve of those programs import, was the name most of
them could not call. A guest thread is a host thread, so the host's
cancellation is what cancels it, but the host acts at its next cancellation
point, and ocerz makes those itself, inside the translator with a lock held;
and it then calls the thread's cleanup handlers, which the guest's
`pthread_cleanup_push` links onto the host's list as x86 routines. So the
host's cancel state stays disabled on every thread that runs guest code, the
guest's own state and type are kept per thread by the handlers of
`pthread_setcancelstate` and `pthread_setcanceltype`, and the host's state is
enabled only for the length of a bridged call that waits in the kernel
(`read`, `sleep`, `pthread_cond_wait` and the rest), behind a cleanup record
of ocerz's that runs the guest's handlers and key destructors as guest code.
That is where POSIX says a deferred cancel is acted on.

LaunchServices' open calls were all stubs, because a guest must not start an
Intel program outside ocerz, where nothing translates it. The two that take
URLs, `LSOpenCFURLRef` and `LSOpenFromURLSpec`, are what a program opens a web
page, a document or a folder with, and that starts none of its own code: they
cross now, and are refused by name only when what they would start is a
program, or an application whose program is, with x86 code and no arm64 code.
What most programs still import and cannot call is GSS (ten), `JSClassCreate`
(eight) and `sqlite3_vfs_find` (seven).

A program's own libraries are initialized at launch in dyld's order: from the
bottom of the dependency graph up, and the libraries one image links in the
order it links them. Up to 1.0.4 native mode ran them in the reverse of the
order it had found them in, which turned the libraries of one image round and
could run a library before one it links. Chrome is built on the right order:
its program links a small library first whose initializer prepares the memory
allocator for the framework after it, and in native mode the framework came
first and Chrome aborted before it had drawn anything ("The PartitionAlloc
default zone has unexpectedly already been registered"). Libraries opened
later with `dlopen` were already initialized in the right order.

The file calls have two spellings on x86_64. 10.5 named the ones that take
structures with 64-bit inode numbers `stat64`, `lstat64`, `fstat64`,
`fstatat64`, `statfs64`, `fstatfs64`, `getfsstat64` and `getmntinfo64`; 10.6
made those structures the plain ones and spelled the calls `stat$INODE64`, and
x86_64 libSystem has exported both names for one function ever since. arm64
never had the first spelling, so native mode had a stub for each, and a Go
program, whose runtime imports the old names, stopped at its first `stat64`:
Ollama did. They cross to the plain calls now, which take the same structures,
and so does `__getdirentries64`, the system call under `readdir` that older Go
programs make themselves.

## Comparing with Rosetta

`tools/native-diff.py` runs the same x86_64 probes under Rosetta, cache mode
and native mode and lists every line where they disagree. Rosetta runs
Apple's x86_64 libraries, so it gives the answer an Intel Mac gives. A line
where only native mode differs is the bridge's doing; one where only cache
mode differs is the translator's.

The probes are in `tests/native-diff`: the printf and scanf families, text to
number conversion, time formatting in fixed zones, CoreFoundation, Foundation,
what a program learns about the machine, and one the tool generates from
libSystem's API database, which calls every side-effect-free function whose
arguments and result are all numbers (libm, character classes) on a fixed set
of inputs. Floating-point results are compared by their bits. Differences of a
few units in the last place, of NaN signs, and of long double precision are
counted apart, and `tests/native-diff/accepted` lists the differences already
understood, each with its reason. A run takes under two minutes and exits 1
when it finds anything else.

```sh
tools/native-diff.py                  # every probe
tools/native-diff.py printf foundation
tools/native-diff.py --show-accepted  # the accepted differences too
```

Its first run found native mode refusing every `%L` and `%n` conversion and
scanf's long doubles and positional arguments, every fork child that used an
Objective-C class after the program had waited on anything (libobjc's fork
check, now off in ocerz), and both modes reporting the host's 128-byte cache
line where an Intel Mac reports 64. Those are fixed. What remains is accepted:
native mode's long double is a double, cache mode keeps the x87 stack as
doubles and keeps no SSE exception flags, and the two libms disagree on
high-order Bessel functions and on which zero `fmax` and `fmin` return.

## What native mode cannot run yet

Each of these stops a program with a named message, exit 71 when an import cannot bind or 72 when a bound export has no crossing, rather than running it wrongly:

- **Frameworks without a database.** A hundred and ninety libraries have one, a file each under `runtime/apis/macos/27.0/`: libSystem, libobjc, CoreFoundation, Foundation, AppKit, CoreGraphics, ApplicationServices, CoreServices, Carbon, Cocoa, Security, IOKit, Metal, OpenGL, QuartzCore, ImageIO, WebKit, CoreData, Contacts, CloudKit, Network, UniformTypeIdentifiers, AddressBook, AudioUnit, PDFKit, MetalKit, Kerberos, JavaScriptCore, ScreenCaptureKit, SceneKit, SpriteKit, GameKit, MapKit, NetworkExtension, ColorSync, Quartz, the audio and video frameworks, sqlite3, libxml2, libxslt, libcurl, libedit, libexpat, libsasl2, libpam, libpcap and libcompression, and the smaller dylibs a program picks up on the way, libz, libbz2, libiconv, libsandbox, libcups and libresolv among them. libxo, libmd and libarchive have databases whose exports are all stubs, since no SDK header declares them. Other system libraries still need one, and unsupported exports within these databases remain stubs. Missing imports are named; `dlopen` of a native library without a database answers NULL with `native library without an API database`. The system frameworks' Swift APIs, WebKit and GameKit remain among the gaps for larger applications.
- **C++ boundaries.** The optional LLVM guest runtime covers tested strings, containers, streams, regular expressions, RTTI, threads, futures and guest C++ exception unwinding. It does not make C++ objects interchangeable with native ARM C++ objects, and exceptions cannot unwind through native bridge frames. Broader application compatibility still depends on the remaining system API bridges.
- **Exceptions.** With the guest runtime installed (`make guest-cxx`), C++ exceptions unwind between guest frames and guest dylibs, and so do Objective-C ones: `@throw`, `@try`, `@catch` by class, subclass or `id`, `@finally`, `@synchronized` and rethrow work, the guest's exceptions being built on its own libc++abi as Apple's libobjc builds them on the C++ runtime. An exception a native method raises, `[NSException raise:...]` or Foundation's range and argument checks, is caught where the send returns to the guest and thrown on into the guest's frames. One that is never caught calls the uncaught-exception handler and aborts, as it does natively. A guest exception still cannot unwind out of a callback native code made into the guest, nor a native C++ exception into the guest; both end as uncaught. Without the guest runtime the Objective-C exception calls stop the program with a named message.
- **Programs a guest starts.** A system tool a guest starts, one under `/usr`, `/bin`, `/sbin`, `/System` or `/Library/Apple` that has an arm64 slice and is not a shell or another launcher (`sh`, `env`, `xargs`, `perl`, `python3` and the like, which go on to start programs of their own), runs as itself: nothing about it needs translating, and its x86_64 slice would often need a library native mode only has stubs for, as `wc` does with libxo. `OCERZ_NO_NATIVE_CHILDREN=1` runs those under ocerz too. Everything else a guest starts runs under ocerz in native mode and stops the way any program does when it needs what native mode lacks. A program with neither slice ocerz can use is refused, as it is in cache mode. `forkpty`, `daemon` and `wordexp` are stubs, and a `fork` inside a callback that translated code made is refused.
- **Variadic calls without a veneer.** The `scanf` family except `scanf`, `fscanf`, `sscanf`, `sscanf_l` and their `v` forms, and the few other variadic functions such as `strfmon` and `_os_log_internal`, are stubs; the printf family including the `_l` and wide forms, `syslog`, `asl_log` and `asl_vlog`, `warn`, `warnx`, `warnc`, `err`, `errx`, `errc`, `NSLog`, CoreFoundation's format functions, the four `CFCalendar` calls that take one argument per component letter, and Foundation's variadic methods work, and so do `open`, `fcntl`, `ioctl` and the other calls whose optional argument is fixed.
- **Replacing methods at run time.** Class allocation, ivars, `class_addMethod`, `class_replaceMethod`, `method_setImplementation`, `imp_implementationWithBlock` and lazy method resolution work, and an `IMP` the native runtime hands the guest is a thunk it can call. The bulk method APIs remain stubs, and `imp_implementationWithBlock` refuses a block native code made.
- **Swift's framework APIs.** Swift programs, Concurrency included, run on a guest copy of the Swift runtime ([Swift](#swift)), but the Swift APIs of the system frameworks, Foundation's and Dispatch's overlays, SwiftUI, Combine and the rest, have no crossing. Many of the newer system applications are written in Swift against those frameworks.

## Further limits

Beyond the list above:

- functions taking a `va_list` the bridge has no veneer for, or a union or bitfield structure by value, are stubs; a `long double` argument or result crosses as a double, so it loses the x87 format's extra precision, as is a function taking a guest function pointer inside a structure the bridge has no shape for;
- a guest class whose superclass the host lacks is left out, as the native runtime leaves such a class unrealized;
- a call from native code back into guest code costs about 430 ns, against about 17 ns for a call from guest code into native code, and 2 ns for the eleven string and memory routines that do not cross at all;
- GSS and Kerberos lay their structures out under `pack(2)` on x86, which moves a `gss_OID_desc`'s pointer; their exported descriptors and descriptor pointers are variables holding x86 copies, and calls that only pass buffers, contexts and names cross, but a call that passes or returns a descriptor is still a stub;
- the `fenv.h` functions work on the guest's own x87 and MXCSR state, the way x86 libm does, but an exception the guest unmasks does not trap, and `stmxcsr` does not show the flags arithmetic raised, though `fetestexcept` does;
- a `longjmp` from inside a callback a native function made, to a `setjmp` taken before that call, is refused, since it would leave the native function's frames behind;
- `msync`, `mlock` and `minherit` reach the host kernel with the guest's address unchanged, as they do in cache mode;
- a guest that reads function pointers out of a structure a native call filled in, as the `XDR_*` macros do, would call arm64 code;
- a guest function stored where native code reads a function pointer, as HandBrake stores its own into `stderr`'s `_write`, runs when native code calls it, named once on standard error, with the first six integer arguments; one taking floating point or a structure by value gets garbage there (`OCERZ_NO_NATIVE_BOUNCE=1` stops the process instead);
- a block crosses as one only where a type says it is one, a block parameter or result, an `@?` in a type encoding, or an `id` argument the receiver's method signature calls `@?`; one that crosses as a plain object, an `id` argument or result or an element of a collection, is passed as the pointer it is, so either side can retain, copy and release it but only the side that made it can call it, and a guest stack block handed over that way under manual reference counting would be copied by native code with its x86 helpers;
- an XPC service bundled inside the application, under `Contents/XPCServices`, is not reached, most likely because launchd looks such a service up for the executable that asks, which is ocerz: Stickies logs that it could not communicate with its migration helper and carries on without it;
- a guest block compiled without a signature crosses only where the declaration gives one, and a wrapper of one that has neither stops with exit 72 naming it when it is called;
- native libdispatch marks a finished `dispatch_once` predicate with a generation count before the `~0` an x86 header's inline `dispatch_once` tests for, so the calls just after the first still cross to the native `dispatch_once`, which returns at once;
- a guest that is not position-independent runs with its low addresses shadowed, so a structure it hands native code holding pointers into its own image would carry addresses native code cannot read;
- after a bridged call from translated code, the xmm registers the call's signature does not use hold what native code left in them, which System V allows; under `-no-jit` they keep their values.
