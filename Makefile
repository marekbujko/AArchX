# Build ocerz, the guest tests and the unit tests. `make check` runs the lot.
#
# `unit` runs the harnesses with OCERZ_NO_ARM_EXEC=1 because they drive
# ocerz_jit_step without a CPU run loop, so the self-modifying-code write trap
# has no fault recovery to land on when a harness's data window shares a page
# with its code; SMC is covered by the guest smc and dynamic smc_io tests
# instead.
#
# `diff32` is the 32-bit half of the differential. run_diff_test.sh cannot
# cover i386 -- there is no i386 Mach-O to load -- so this one builds the
# sequences itself and runs each under the interpreter and under the JIT.
# Unlike i386diff it IS a pass/fail gate and IS part of `check`, and it passes
# --jit-required so a JIT that stops translating 32-bit blocks fails the gate
# rather than quietly degrading into a second interpreter run that passes.
#
# Everything here runs with OCERZ_TCACHE=off unless the environment says
# otherwise, so no test loads a translation an earlier test or run stored, and
# none writes to ~/Library/Caches; the dynamic tests' tcache cases turn it on
# themselves, against a directory of their own.
#
# `apis` generates native mode's API databases under runtime/apis from this
# machine's own macOS SDK, with tools/sdkgen.sh; they are derived from the SDK
# and so are never committed.  `check` depends on it, and a stamp named for the
# SDK version keeps it from running again until the generator or its inputs
# change.
#
# `i386diff` is 32-bit decode conformance against capstone CS_MODE_32. It
# reports a coverage percentage and is deliberately NOT part of `check`,
# because i386 support is being built up in stages and the number is a progress
# measure, not a pass/fail. Pass --min-coverage N to turn it into a gate.
CC := clang
export OCERZ_TCACHE ?= off
export OCERZ_NO_CACHE_HOLDER ?= 1
ARCHFLAGS := -arch arm64
CFLAGS := $(ARCHFLAGS) -std=c11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Iinclude -MMD -MP
LDFLAGS := $(ARCHFLAGS)
LDLIBS := -lcompression -lobjc
# libSystem's sub-libraries, linked weak ahead of libSystem itself so that dyld finds each import where it lives
# (src/syslink.c); ocerz-umbrella is the same program linked through libSystem alone, its fallback
SYSLIB_DIR := $(shell xcrun --show-sdk-path)/usr/lib/system
SYSLIBS := $(foreach l,system_c system_kernel system_pthread system_malloc system_platform dyld system_m \
             system_info dispatch system_blocks compiler_rt launch,-Wl,-weak_library,$(SYSLIB_DIR)/lib$(l).tbd)

SRCS := $(wildcard src/*.c)
ASRCS := $(wildcard src/*.s)
MSRCS := $(wildcard src/*.m)
OBJS := $(SRCS:.c=.o) $(ASRCS:.s=.o) $(MSRCS:.m=.o)
DEPS := $(SRCS:.c=.d)
CORE_OBJS := $(filter-out src/main.o,$(OBJS))

UNIT_SRCS := $(wildcard tests/unit/*.c)
UNIT_BINS := $(UNIT_SRCS:tests/unit/%.c=tests/unit/bin/%)

# `make FEX=<dir>` links FEXCore in for -fex (src/fex.cpp): <dir> holds FEX-Emu's sources in FEX/ and their CMake
# build in build/, both made by tools/fex-build.sh.  Without it ocerz is built as before and has no -fex.
ifdef FEX
FEX_SRC := $(FEX)/FEX
FEX_BUILD := $(FEX)/build
FEX_CXXFLAGS := $(ARCHFLAGS) -std=c++20 -O2 -g -Wall -Wno-unused-parameter -Drestrict=__restrict -Iinclude \
                -I$(FEX_SRC)/FEXCore/include -I$(FEX_BUILD)/include -I$(FEX_SRC)/External/fmt/include \
                -I$(FEX_SRC)/External/unordered_dense/include -DARCHITECTURE_arm64=1 -DJIT_ARM64 \
                -DFEX_DISABLE_TELEMETRY=1 -DFEXCORE_HAS_PRESERVE_ALL_ATTR=1 -DFEX_HAS_PRESERVE_ALL_ATTR=1 \
                '-DFEXCORE_PRESERVE_ALL_ATTR=__attribute__((preserve_all))' '-DFEX_PRESERVE_ALL_ATTR=__attribute__((preserve_all))'
FEX_OBJS := src/fex.o
FEX_LIBS := $(FEX_BUILD)/FEXCore/Source/libFEXCore.a $(FEX_BUILD)/FEXCore/Source/libFEXCore_Base.a \
            $(FEX_BUILD)/FEXCore/Source/libJemallocDummy.a $(FEX_BUILD)/External/fmt/libfmt.a \
            $(FEX_BUILD)/External/xxhash/cmake_unofficial/libxxhash.a $(FEX_BUILD)/External/SoftFloat-3e/libsoftfloat_3e.a \
            $(FEX_BUILD)/External/cephes/libcephes_128bit.a -lc++
src/main.o: CFLAGS += -DOCERZ_HAVE_FEX=1

src/fex.o: src/fex.cpp include/ocerz/fex.h
	clang++ $(FEX_CXXFLAGS) -c -o $@ $<
endif

# A rebuilt FEXCore relinks ocerz; FEX_LIBS is empty without FEX.
ocerz: $(OBJS) $(FEX_OBJS) $(filter %.a,$(FEX_LIBS))
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(FEX_OBJS) $(SYSLIBS) $(LDLIBS) $(FEX_LIBS)
	$(CC) $(LDFLAGS) -o ocerz-umbrella $(OBJS) $(FEX_OBJS) $(LDLIBS) $(FEX_LIBS)

src/%.o: src/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

src/m32_leaf.o: CFLAGS += -mgeneral-regs-only

src/%.o: src/%.m
	$(CC) $(CFLAGS) -fobjc-exceptions -c -o $@ $<

src/%.o: src/%.s
	$(CC) $(ARCHFLAGS) -g -c -o $@ $<

# The unit binaries are committed, so they are linked with no debug map: it
# would name the absolute path of every object they were linked from, and with
# it the build machine's home directory.
tests/unit/bin/%: tests/unit/%.c $(CORE_OBJS)
	@mkdir -p tests/unit/bin
	$(CC) $(CFLAGS) -Wl,-S -o $@ $< $(CORE_OBJS) $(LDLIBS)

unit: $(UNIT_BINS)
	@for t in $(UNIT_BINS); do echo "== $$t"; OCERZ_NO_ARM_EXEC=1 $$t || exit 1; done

guest:
	$(MAKE) -C tests/guest

APIS_VER := $(shell xcrun --show-sdk-version 2>/dev/null)
APIS_STAMP := runtime/apis/.generated-$(APIS_VER)
APIS_INPUTS := tools/sdkgen.sh tools/sdkgen/libraries tools/sdkgen/overrides tools/sdkgen/sdkgen.c \
	tools/sdkgen/tbd.c tools/sdkgen/tbd.h tools/sdkgen/clang_api.h $(wildcard tools/sdkgen/headers/*.h) \
	$(wildcard tools/sdkgen/own/*.tbd)

apis: $(APIS_STAMP)

$(APIS_STAMP): $(APIS_INPUTS)
	@echo "generating native-mode API databases from the macOS $(APIS_VER) SDK"
	@for l in $$(awk '$$1 == "library" { print $$2 }' tools/sdkgen/libraries); do \
		out=$$(tools/sdkgen.sh --no-baseline $$l 2>&1) || { echo "$$out" >&2; echo "sdkgen failed for $$l" >&2; exit 1; }; \
	done
	@touch $@

APIS32_LIBS := libSystem CoreFoundation libobjc Foundation CoreGraphics AppKit libz SystemConfiguration Security CFNetwork WebKit \
	CoreServices CoreMedia CoreVideo libiconv IOKit Carbon AudioToolbox libbz2 CoreAudio ForceFeedback QuartzCore \
	OpenGL libGL Accelerate ApplicationServices CoreText OpenAL AudioUnit libcurl ImageIO GLUT
APIS32_STAMP := runtime/apis32/.generated-$(APIS_VER)

apis32: apis $(APIS32_STAMP)

$(APIS32_STAMP): $(APIS_INPUTS)
	@echo "generating i386 API databases from the macOS $(APIS_VER) SDK"
	@for l in $(APIS32_LIBS); do \
		out=$$(tools/sdkgen.sh --no-baseline --guest i386 $$l runtime/apis32 2>&1) || { echo "$$out" >&2; echo "sdkgen --guest i386 failed for $$l" >&2; exit 1; }; \
	done
	@touch $@

steam32:
	bash tools/steamgen.sh

# `app` builds AArchX.app, a window that runs whatever Intel program is dropped
# on it under the ocerz it finds: inside its own bundle, beside it, in ~/.aarchx
# or in Homebrew's bin.  It is signed ad hoc, which seals the bundle.
OCERZ_VER := $(shell sed -n 's/.*OCERZ_VERSION "\(.*\)".*/\1/p' include/ocerz/version.h)

app: AArchX.app

AArchX.app: app/AArchX.m app/Info.plist app/icon.m include/ocerz/version.h
	rm -rf $@ app/AppIcon.iconset
	mkdir -p $@/Contents/MacOS $@/Contents/Resources
	$(CC) $(ARCHFLAGS) -fobjc-arc -O2 -Wall -Wextra -Wno-unused-parameter -framework AppKit -o $@/Contents/MacOS/AArchX app/AArchX.m
	$(CC) -fobjc-arc -O2 -Wall -framework AppKit -o app/icon app/icon.m
	app/icon app/AppIcon.iconset
	iconutil -c icns -o $@/Contents/Resources/AppIcon.icns app/AppIcon.iconset
	rm -rf app/icon app/AppIcon.iconset
	sed 's/@VERSION@/$(OCERZ_VER)/g' app/Info.plist > $@/Contents/Info.plist
	codesign --force -s - $@

check-m32: ocerz apis32 tests/unit/bin/test_m32
	bash tests/m32/dbcheck.sh
	OCERZ_NO_ARM_EXEC=1 tests/unit/bin/test_m32 carbon
	bash tests/run_m32_tests.sh
	OCERZ_NO_HIGH8_ARITH=1 OCERZ_NO_SHIFT_MEM_IMM=1 bash tests/run_m32_tests.sh high8 shiftmem

check: ocerz apis unit guest
	bash tests/run_guest_tests.sh --no-jit
	bash tests/run_guest_tests.sh
	bash tests/run_diff_test.sh
	bash tests/run_diff32.sh .
	bash tests/run_dynamic_tests.sh
	bash tests/run_native_tests.sh
	bash tests/run_guest_library_tests.sh
	bash tests/run_native_cxx_tests.sh
	bash tests/run_native_framework_tests.sh
	bash tests/run_native_format_tests.sh
	bash tests/run_native_swift_tests.sh
	bash tests/run_native_swift_overlay_tests.sh
	bash tests/run_native_cache_swift_tests.sh
	bash tests/run_app_tests.sh

guest-cxx:
	bash tools/build_guest_cxx.sh

guest-swift:
	bash tools/install_guest_swift.sh

guest-swift-overlays:
	bash tools/install_guest_swift_overlays.sh

native-cxx: ocerz
	bash tests/run_native_cxx_tests.sh

native-frameworks: ocerz
	bash tests/run_native_framework_tests.sh

native-formats: ocerz
	bash tests/run_native_format_tests.sh

native-swift: ocerz
	bash tests/run_native_swift_tests.sh

native-swift-overlays: ocerz apis
	bash tests/run_native_swift_overlay_tests.sh

native-cache-swift: ocerz apis
	bash tests/run_native_cache_swift_tests.sh

# AArchX.app's CrossOver scripts, run against a CrossOver and a home made for the test.
app-tests:
	bash tests/run_app_tests.sh

diff32:
	bash tests/run_diff32.sh .

i386diff:
	bash tools/i386diff.sh .

clean:
	rm -f $(OBJS) $(DEPS) ocerz src/fex.o
	rm -rf AArchX.app
	rm -rf tests/unit/bin
	$(MAKE) -C tests/guest clean

-include $(DEPS)

.PHONY: unit guest check apis apis32 steam32 app check-m32 clean i386diff diff32 guest-cxx guest-swift guest-swift-overlays native-cxx native-frameworks native-formats native-swift native-swift-overlays native-cache-swift
