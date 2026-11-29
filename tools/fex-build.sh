#!/usr/bin/env bash
# fex-build.sh -- fetch FEX-Emu, port it to macOS and build FEXCore for
# `make FEX=<dir>`, which links it into ocerz for -fex.
#
#   tools/fex-build.sh <dir>
#
# FEX is fetched at FEX_REV with the submodules FEXCore's build needs into
# <dir>/FEX, tools/fex-macos.patch is applied to it, and the CMake build goes to
# <dir>/build.  Run again on an existing <dir> it only rebuilds.
#
# What the patch changes, in FEX's terms: Darwin passes the platform check;
# Linux-only headers and calls get macOS forms (futex -> os_sync_wait_on_address,
# getdents64, sendfile, prctl, sincos, the memory advice flags); code memory is
# MAP_JIT and every write to it holds a JITWriteScope, since a thread sees such
# memory writable or executable, never both; MADV_DONTNEED zero-fills through
# MADV_ZERO as Linux's does; the guard page behind the buffer a block is
# compiled into is a 16 KB host page, placed where the buffer's last 4 KB page
# begins, because the compiler sizes that buffer from an estimate and counts
# on the fault there to start over with a larger one (src/fex.cpp answers it),
# while the 4 KB guard after a shared code buffer, which is only ever filled
# by checked copies, is left out; and the code cache, which needs mremap,
# refuses to run.  A signal handler can ask whether an address lies in any
# code buffer that exists, not only in those the asking thread has adopted,
# since a thread runs blocks of a buffer before its own backend adopts it.
# For ocerz's own needs: every
# guest load and store, and the frontend's code fetch, go through
# FEXCore::GuestMap, which ocerz sets in a Wine process (whose low 4 GB live
# elsewhere); rdtsc reads the timer FEXCore::TSCTimer names, which ocerz sets to
# mach_absolute_time's; a 64-bit process may write FS and GS (an LDT selector
# brings its base); x18 is never allocated; and guest address 0 never matches an
# empty lookup-cache entry.
#
# MACOSX_DEPLOYMENT_TARGET and SDKROOT, when set, reach CMake, so a release
# build's FEXCore targets the same macOS as the ocerz it is linked into.
set -euo pipefail

FEX_REV=1c4f04b71a4d33091183fd7e1a2c09e6823d27fd
SUBMODULES=(External/fmt External/xxhash External/unordered_dense External/range-v3 External/vixl External/zydis
            Source/Common/cpp-optparse)

dir=${1:?usage: tools/fex-build.sh <dir>}
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$dir"
dir=$(cd "$dir" && pwd)

if [ ! -d "$dir/FEX/.git" ]; then
    git init -q "$dir/FEX"
    git -C "$dir/FEX" remote add origin https://github.com/FEX-Emu/FEX.git
    git -C "$dir/FEX" fetch -q --depth 1 origin "$FEX_REV"
    git -C "$dir/FEX" checkout -q FETCH_HEAD
    git -C "$dir/FEX" submodule update -q --init --depth 1 "${SUBMODULES[@]}"
    git -C "$dir/FEX" apply "$here/fex-macos.patch"
fi

if [ ! -f "$dir/build/CMakeCache.txt" ]; then
    cmake -S "$dir/FEX" -B "$dir/build" -DCMAKE_BUILD_TYPE=Release -DTUNE_CPU=apple-m1 -DENABLE_LTO=OFF \
        -DBUILD_FEXCONFIG=OFF -DENABLE_JEMALLOC_GLIBC_ALLOC=OFF -DENABLE_FEX_ALLOCATOR=OFF \
        -DENABLE_OFFLINE_TELEMETRY=OFF -DBUILD_TESTING=OFF -DENABLE_CCACHE=OFF -DBUILD_THUNKS=OFF \
        -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
        ${MACOSX_DEPLOYMENT_TARGET:+-DCMAKE_OSX_DEPLOYMENT_TARGET="$MACOSX_DEPLOYMENT_TARGET"} \
        ${SDKROOT:+-DCMAKE_OSX_SYSROOT="$SDKROOT"}
fi
make -C "$dir/build" -j"$(sysctl -n hw.ncpu)" FEXCore JemallocDummy
echo "FEXCore is built; now: make FEX=$dir"
