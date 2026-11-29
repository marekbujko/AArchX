#!/usr/bin/env bash
# Swift overlay dylibs as guest code: import Dispatch links
# /usr/lib/swift/libswiftDispatch.dylib, and Foundation's `_$s` imports are
# answered by /usr/lib/swift/libswiftFoundation.dylib, which native mode loads
# from runtime/guest on demand.  The same sources are compiled for x86_64 and
# arm64, and the x86_64 builds under -native must match the arm64 builds'
# output under both engines.  Each fixture skips separately when its own guest
# libraries are absent.
set -euo pipefail
cd "$(dirname "$0")/.."
repo=$PWD
root=${OCERZ_GUEST_ROOT-"$repo/runtime/guest"}
common="usr/lib/swift/libswiftCore.dylib usr/lib/libc++.1.dylib usr/lib/libc++abi.dylib usr/lib/libunwind.1.dylib"
for f in $common; do
    if [ ! -f "$root/$f" ]; then
        echo "SKIP native Swift overlay tests: missing $root/$f (make guest-cxx guest-swift guest-swift-overlays)"
        exit 0
    fi
done
if ! command -v swiftc > /dev/null; then
    echo 'SKIP native Swift overlay tests: no swiftc'
    exit 0
fi
work=$(mktemp -d /tmp/ocerz-native-swift-overlay.XXXXXX)
ran=0
for test in native_dispatch_overlay native_foundation_overlay; do
    case "$test" in
        native_dispatch_overlay)
            marker='guest override /usr/lib/swift/libswiftDispatch.dylib'
            need="$common usr/lib/swift/libswiftDispatch.dylib usr/lib/swift/libswiftDarwin.dylib usr/lib/swift/libswiftObjectiveC.dylib"
            ;;
        native_foundation_overlay)
            marker='guest override /usr/lib/swift/libswiftFoundation.dylib'
            need="$common usr/lib/swift/libswiftFoundation.dylib usr/lib/swift/libswiftCoreFoundation.dylib usr/lib/swift/libswiftCoreGraphics.dylib usr/lib/swift/libswiftIOKit.dylib usr/lib/swift/libswiftDispatch.dylib usr/lib/swift/libswiftDarwin.dylib usr/lib/swift/libswiftObjectiveC.dylib"
            ;;
    esac
    missing=
    for f in $need; do
        if [ ! -f "$root/$f" ]; then
            missing=$f
            break
        fi
    done
    if [ -n "$missing" ]; then
        echo "SKIP native Swift overlay $test: missing $root/$missing (make guest-cxx guest-swift guest-swift-overlays)"
        continue
    fi
    for arch in x86_64 arm64; do
        swiftc -module-name "$test" -target "$arch-apple-macos13" -O "tests/dynamic/$test.swift" \
            -o "$work/$test.$arch" 2> "$work/$test.$arch.build"
    done
    "$work/$test.arm64" > "$work/$test.expected"
    for engine in jit interpreter; do
        args=(-native -v)
        if [ "$engine" = interpreter ]; then args+=(-no-jit); fi
        env OCERZ_GUEST_ROOT="$root" OCERZ_BRIDGESTAT=1 \
            /usr/bin/perl -e 'alarm 120; exec @ARGV' "$repo/ocerz" "${args[@]}" "$work/$test.x86_64" \
            > "$work/$test.$engine.out" 2> "$work/$test.$engine.err"
        if ! cmp -s "$work/$test.expected" "$work/$test.$engine.out"; then
            echo "FAIL: native Swift overlay $test $engine differs from arm64" >&2
            diff "$work/$test.expected" "$work/$test.$engine.out" >&2 || true
            exit 1
        fi
        grep -q 'native mode, shared cache not mapped' "$work/$test.$engine.err"
        grep -q 'guest override /usr/lib/swift/libswiftCore.dylib' "$work/$test.$engine.err"
        grep -q "$marker" "$work/$test.$engine.err"
        grep -Eq 'BRIDGESTAT.*crossings=[1-9][0-9]*' "$work/$test.$engine.err"
        echo "PASS native Swift overlay $test $engine"
    done
    ran=1
done
if [ "$ran" -eq 0 ]; then
    echo 'SKIP native Swift overlay tests: missing guest overlay libraries (make guest-cxx guest-swift guest-swift-overlays)'
    exit 0
fi
echo "native Swift overlay tests passed; logs: $work"
