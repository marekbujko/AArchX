#!/usr/bin/env bash
# Swift overlay dylibs as guest code: import Dispatch links
# /usr/lib/swift/libswiftDispatch.dylib unconditionally, while Foundation's
# `_$s` imports are answered by /usr/lib/swift/libswiftFoundation.dylib only
# when OCERZ_SWIFT_FOUNDATION_OVERLAY has a non-empty value other than 0. The
# same sources are compiled for x86_64 and arm64, and the x86_64 builds under
# -native must match the arm64 builds' output under both engines; the
# Foundation fixture also checks that unset, empty and 0 values still refuse
# it with exit 71.  native_foundation_classes hands the guest Swift runtime's
# own string, array, set and dictionary objects to native Foundation, which
# must treat them as the NSString, NSArray, NSSet and NSDictionary they are.
# Each fixture skips separately when its own guest libraries are absent.
#
# native_foundation_literal bridges string literals to NSString, which the
# guest runtime once did through an arm64 tagged pointer that x86_64 Swift
# misread about half the time, so a single passing run proves nothing: it runs
# twenty times under the JIT and five under the interpreter, and every run must
# match.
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
for test in native_dispatch_overlay native_foundation_overlay native_foundation_classes native_foundation_literal; do
    overlay=()
    jit_runs=1
    interpreter_runs=1
    case "$test" in
        native_dispatch_overlay)
            marker='guest override /usr/lib/swift/libswiftDispatch.dylib'
            need="$common usr/lib/swift/libswiftDispatch.dylib usr/lib/swift/libswiftDarwin.dylib usr/lib/swift/libswiftObjectiveC.dylib"
            ;;
        native_foundation_overlay|native_foundation_classes|native_foundation_literal)
            [ "$test" = native_foundation_literal ] && jit_runs=20 && interpreter_runs=5
            marker='guest override /usr/lib/swift/libswiftFoundation.dylib'
            need="$common usr/lib/swift/libswiftFoundation.dylib usr/lib/swift/libswiftCoreFoundation.dylib usr/lib/swift/libswiftCoreGraphics.dylib usr/lib/swift/libswiftIOKit.dylib usr/lib/swift/libswiftDispatch.dylib usr/lib/swift/libswiftDarwin.dylib usr/lib/swift/libswiftObjectiveC.dylib"
            overlay=(OCERZ_SWIFT_FOUNDATION_OVERLAY=1)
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
    if [ "$test" = native_foundation_overlay ]; then
        for off in unset empty zero; do
            args=(-native -v)
            status=0
            case "$off" in
                unset) offenv=(env -u OCERZ_SWIFT_FOUNDATION_OVERLAY);;
                empty) offenv=(env OCERZ_SWIFT_FOUNDATION_OVERLAY=);;
                zero) offenv=(env OCERZ_SWIFT_FOUNDATION_OVERLAY=0);;
            esac
            "${offenv[@]}" OCERZ_GUEST_ROOT="$root" OCERZ_BRIDGESTAT=1 \
                /usr/bin/perl -e 'alarm 120; exec @ARGV' "$repo/ocerz" "${args[@]}" "$work/$test.x86_64" \
                > "$work/$test.off.$off.out" 2> "$work/$test.off.$off.err" || status=$?
            if [ "$status" -ne 71 ] || ! grep -Fq 'no bridge for _$s10Foundation' "$work/$test.off.$off.err"; then
                echo "FAIL: native Swift overlay $test default off ($off) exited $status, want 71 naming a Foundation Swift import" >&2
                cat "$work/$test.off.$off.err" >&2 || true
                exit 1
            fi
            echo "PASS native Swift overlay $test default off ($off)"
        done
    fi
    for engine in jit interpreter; do
        args=(-native -v)
        runs=$jit_runs
        if [ "$engine" = interpreter ]; then args+=(-no-jit); runs=$interpreter_runs; fi
        for run in $(seq 1 "$runs"); do
            status=0
            env OCERZ_GUEST_ROOT="$root" OCERZ_BRIDGESTAT=1 ${overlay[@]+"${overlay[@]}"} \
                /usr/bin/perl -e 'alarm 120; exec @ARGV' "$repo/ocerz" "${args[@]}" "$work/$test.x86_64" \
                > "$work/$test.$engine.out" 2> "$work/$test.$engine.err" || status=$?
            if [ "$status" -ne 0 ] || ! cmp -s "$work/$test.expected" "$work/$test.$engine.out"; then
                echo "FAIL: native Swift overlay $test $engine exited $status or differs from arm64 (run $run of $runs)" >&2
                diff "$work/$test.expected" "$work/$test.$engine.out" >&2 || true
                exit 1
            fi
            grep -q 'native mode, shared cache not mapped' "$work/$test.$engine.err"
            grep -q 'guest override /usr/lib/swift/libswiftCore.dylib' "$work/$test.$engine.err"
            grep -q "$marker" "$work/$test.$engine.err"
            grep -Eq 'BRIDGESTAT.*crossings=[1-9][0-9]*' "$work/$test.$engine.err"
        done
        echo "PASS native Swift overlay $test $engine ($runs runs)"
    done
    ran=1
done
if [ "$ran" -eq 0 ]; then
    echo 'SKIP native Swift overlay tests: missing guest overlay libraries (make guest-cxx guest-swift guest-swift-overlays)'
    exit 0
fi
echo "native Swift overlay tests passed; logs: $work"
