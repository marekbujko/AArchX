#!/usr/bin/env bash
# Copies the x86_64 Swift overlay dylibs a macOS program's LC_LOAD_DYLIB
# commands name into runtime/guest, beside the swift.org runtime libraries.
# Xcode carries them under the Swift 5 compatibility directory as standalone
# Mach-O files; their @rpath install names are rewritten to /usr/lib/swift so
# native_guest_path can supply them in place of the shared-cache images.
# The Foundation closure is libswiftFoundation with its CoreFoundation,
# CoreGraphics and IOKit overlays; Dispatch, Darwin and ObjectiveC complete
# both it and libswiftDispatch's own closure. libswiftCore comes from
# tools/install_guest_swift.sh.
set -euo pipefail
cd "$(dirname "$0")/.."
repo=$PWD
developer_dir=${DEVELOPER_DIR:-$(xcode-select -p)}
overlays="$developer_dir/Toolchains/XcodeDefault.xctoolchain/usr/lib/swift-5.0/macosx"
dest=${1:-"$repo/runtime/guest"}
libs="libswiftFoundation libswiftCoreFoundation libswiftCoreGraphics libswiftIOKit libswiftDispatch libswiftDarwin libswiftObjectiveC"
mkdir -p "$dest/usr/lib/swift"
dest=$(cd "$dest" && pwd -P)
for lib in $libs; do
    src="$overlays/$lib.dylib"
    if [ ! -f "$src" ]; then
        echo "missing $src: Xcode's Swift overlay libraries are required" >&2
        exit 2
    fi
    if ! file "$src" | grep -q 'x86_64'; then
        echo "$src is not an x86_64 dylib" >&2
        exit 2
    fi
    cp "$src" "$dest/usr/lib/swift/$lib.dylib"
done
cd "$dest/usr/lib/swift"
for lib in $libs; do
    install_name_tool -id "/usr/lib/swift/$lib.dylib" "$lib.dylib"
done
for lib in $libs; do
    f="$lib.dylib"
    otool -L "$f" | awk '/@rpath\/libswift/ {print $1}' | sort -u |
        while read -r dep; do
            install_name_tool -change "$dep" "/usr/lib/swift/$(basename "$dep")" "$f"
        done
done
for lib in $libs; do
    file "$dest/usr/lib/swift/$lib.dylib"
done
echo "Swift overlay dylibs installed at $dest"
