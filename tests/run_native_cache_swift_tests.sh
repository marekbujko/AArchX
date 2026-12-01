#!/usr/bin/env bash
# Swift libraries taken from the Mac's own x86_64 shared cache in native mode
# (OCERZ_NATIVE_CACHE_SWIFT=1, src/cacheguest.c).  Each fixture is compiled for
# x86_64 and arm64 from the same source and module name, and the x86_64 build
# run under -native with the variable set, with the JIT and with the
# interpreter, must print exactly what the arm64 build prints.  The guest root
# is switched off (OCERZ_GUEST_ROOT=), so the Swift runtime that runs is Apple's
# from the cache and nothing comes from runtime/guest.
#
# native_cache_cryptokit seals and opens a message with AES.GCM and ChaChaPoly
# under a fixed key and nonce, rebuilds a sealed box from its combined bytes,
# and refuses to open one with the wrong key.  CryptoKit's API is Swift, so no
# crossing can answer it: CryptoKit, the libcorecrypto it calls, the Swift half
# of Foundation that answers Data and its protocols, and Apple's Swift runtime
# all run as x86 code out of the cache, while libSystem, libobjc,
# CoreFoundation, Foundation's Objective-C half and Security cross to the host.
# The run must say that CryptoKit and libswiftCore came from the cache, that no
# shared cache was mapped the way cache mode maps it, and that bridged calls
# were made; and without the variable the same program must still be refused
# with exit 71, so the variable is what makes it run.
#
# native_cache_foundation_bridge bridges an array, an error, strings in three
# encodings, a notification and a URL through Foundation.  Apple's Swift
# runtime links CoreFoundation and Foundation lazily, so the first bridged
# string calls _dyld_lazy_load, and it and Foundation's Swift half call
# private CoreFoundation functions no header declares (__CFStringIsCF,
# _NSIsNSString, _CFStringCreateTaggedPointerString and others,
# tools/sdkgen/overrides); the run must say the lazy load set its pointers.
#
# native_swift and native_swift_release, the guest runtime's own fixtures, run
# here on Apple's runtime instead: the language, and the end of an object's life
# with the last release coming from a natively drained pool.
#
# native_cache_data_overlay is built for macOS 11, where the linker still names
# /usr/lib/swift/libswiftFoundation.dylib for Data, as a program built before
# Foundation took its overlay in does.  The cache's copy of that library is only
# a re-export of Foundation, so its Swift names must be found in Foundation's
# Swift half.  It skips where swiftc cannot build for macOS 11.
#
# The suite skips without an x86_64 cache that holds CryptoKit, or without a
# swiftc that targets both slices.
set -euo pipefail
cd "$(dirname "$0")/.."
repo=$PWD
cache=
for dir in /System/Volumes/Preboot/Cryptexes/Rosetta/System/Library/dyld /System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld; do
    if [ -r "$dir/dyld_shared_cache_x86_64" ]; then
        cache=$dir
        break
    fi
done
if [ -z "$cache" ]; then
    echo 'SKIP native cache Swift tests: no x86_64 shared cache on this Mac'
    exit 0
fi
if ! grep -aq 'CryptoKit.framework/Versions/A/CryptoKit' "$cache/dyld_shared_cache_x86_64.map" 2> /dev/null; then
    echo 'SKIP native cache Swift tests: the x86_64 cache has no CryptoKit'
    exit 0
fi
if ! command -v swiftc > /dev/null; then
    echo 'SKIP native cache Swift tests: no swiftc'
    exit 0
fi
work=$(mktemp -d /tmp/ocerz-native-cache-swift.XXXXXX)
tests="native_cache_cryptokit native_cache_foundation_bridge native_swift native_swift_release"
for test in $tests; do
    for arch in x86_64 arm64; do
        if ! swiftc -module-name "$test" -target "$arch-apple-macos13" -O "tests/dynamic/$test.swift" \
            -o "$work/$test.$arch" 2> "$work/$test.$arch.build"; then
            echo "SKIP native cache Swift tests: swiftc cannot build $test for $arch" >&2
            cat "$work/$test.$arch.build" >&2
            exit 0
        fi
    done
    "$work/$test.arm64" > "$work/$test.expected"
done
for engine in jit interpreter; do
    args=(-native -v)
    if [ "$engine" = interpreter ]; then args+=(-no-jit); fi
    for test in $tests; do
        env OCERZ_GUEST_ROOT= OCERZ_NATIVE_CACHE_SWIFT=1 OCERZ_BRIDGESTAT=1 OCERZ_OBJCLOG=1 \
            /usr/bin/perl -e 'alarm 300; exec @ARGV' "$repo/ocerz" "${args[@]}" "$work/$test.x86_64" \
            > "$work/$test.$engine.out" 2> "$work/$test.$engine.err"
        if ! cmp -s "$work/$test.expected" "$work/$test.$engine.out"; then
            echo "FAIL: native cache Swift $test $engine differs from arm64" >&2
            diff "$work/$test.expected" "$work/$test.$engine.out" >&2 || true
            grep -v 'is implemented in both' "$work/$test.$engine.err" | tail -20 >&2
            exit 1
        fi
        grep -q 'native mode, shared cache not mapped' "$work/$test.$engine.err"
        grep -q 'dynamic: /usr/lib/swift/libswiftCore.dylib comes from the x86_64 cache' "$work/$test.$engine.err"
        if grep -q 'guest override' "$work/$test.$engine.err"; then
            echo "FAIL: native cache Swift $test $engine loaded a library from a guest root" >&2
            exit 1
        fi
        if [ "$test" = native_cache_cryptokit ]; then
            grep -q 'dynamic: /System/Library/Frameworks/CryptoKit.framework/Versions/A/CryptoKit comes from the x86_64 cache' \
                "$work/$test.$engine.err"
            grep -q 'dynamic: /usr/lib/system/libcorecrypto.dylib comes from the x86_64 cache' "$work/$test.$engine.err"
        fi
        if [ "$test" = native_cache_foundation_bridge ]; then
            grep -q 'dynamic: /System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation loaded lazily for /usr/lib/swift/libswiftCore.dylib, 4 of 4 pointers set' \
                "$work/$test.$engine.err"
        fi
        grep -Eq 'BRIDGESTAT.*crossings=[1-9][0-9]*' "$work/$test.$engine.err"
        echo "PASS native cache Swift $test $engine"
    done
    n=$(grep -ac 'native code destroys guest Swift object' "$work/native_swift_release.$engine.err" || true)
    if [ "$n" -lt 3 ]; then
        echo "FAIL: native cache Swift release $engine: $n native destroys, want at least 3" >&2
        exit 1
    fi
    echo "PASS native cache Swift destroy crossing $engine ($n objects)"
done
set +e
env OCERZ_GUEST_ROOT= /usr/bin/perl -e 'alarm 120; exec @ARGV' "$repo/ocerz" -native "$work/native_cache_cryptokit.x86_64" \
    > "$work/refused.out" 2> "$work/refused.err"
rc=$?
set -e
if [ "$rc" != 71 ] || ! grep -q 'no bridge for _\$s9CryptoKit' "$work/refused.err"; then
    echo "FAIL: without OCERZ_NATIVE_CACHE_SWIFT the CryptoKit program exited $rc, want 71 naming CryptoKit" >&2
    exit 1
fi
echo "PASS native cache Swift off by default (exit 71)"
test=native_cache_data_overlay
built=1
for arch in x86_64 arm64; do
    swiftc -module-name "$test" -target "$arch-apple-macos11" -O "tests/dynamic/$test.swift" \
        -o "$work/$test.$arch" 2> "$work/$test.$arch.build" || built=0
done
if [ "$built" = 0 ]; then
    echo "SKIP native cache Swift $test: swiftc cannot build for macOS 11 (the Command Line Tools lack the x86_64 compatibility libraries)"
elif ! otool -L "$work/$test.x86_64" | grep -q '/usr/lib/swift/libswiftFoundation.dylib'; then
    echo "SKIP native cache Swift $test: the macOS 11 build does not link libswiftFoundation"
else
    "$work/$test.arm64" > "$work/$test.expected"
    for engine in jit interpreter; do
        args=(-native -v)
        if [ "$engine" = interpreter ]; then args+=(-no-jit); fi
        env OCERZ_GUEST_ROOT= OCERZ_NATIVE_CACHE_SWIFT=1 \
            /usr/bin/perl -e 'alarm 300; exec @ARGV' "$repo/ocerz" "${args[@]}" "$work/$test.x86_64" \
            > "$work/$test.$engine.out" 2> "$work/$test.$engine.err" || true
        if ! cmp -s "$work/$test.expected" "$work/$test.$engine.out"; then
            echo "FAIL: native cache Swift $test $engine differs from arm64" >&2
            diff "$work/$test.expected" "$work/$test.$engine.out" >&2 || true
            grep -v 'is implemented in both' "$work/$test.$engine.err" | tail -20 >&2
            exit 1
        fi
        echo "PASS native cache Swift $test $engine"
    done
fi
echo "native cache Swift tests passed; logs: $work"
