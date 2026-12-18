# bifrost-emu Makefile (2.1.0)
#
# Auto-discovers all .cpp files under Source/ and compiles them into the
# final bifrost-emu binary. Library builds (libbifrost.a) compile the
# same sources minus Source/Main.cpp.
#
# Build options (set on the make command line, e.g. `make`):
#
#   USE_SDL2=1     Enable SDL2 window backend for /dev/fb0.
#   USE_THUNK_GL=1 Enable host GL/EGL thunking (required for SDL2/GL apps).
#   Default: auto-detect (enabled when sdl2-config is available).
#
# Override examples:
#   make USE_SDL2=0    # force headless build even if SDL2 is installed
#   make USE_SDL2=1    # force SDL2 build (errors if not installed)
#
#   CXX            C++ compiler (default: g++)
#   CXXFLAGS       Host compiler flags (must include -std=c++20 if overriding the defaults)
#   LDFLAGS        Linker flags
#
# Directory layout (see Docs/Development/ARCHITECTURE.md):
#
#   Source/FrostJIT/     — JIT: IR, Compiler, CodeGen, RegisterAlloc,
#                          Backend, Runtime
#   Source/Interpreter/  — Decoder, Core (integer/branch), FloatSIMD
#   Source/System/       — Core, Memory, Loader, Syscalls, VFS, Android,
#                          Graphics, Audio, API
#   Include/             — public Bifrost/ API + Generated/ opgen tables
# Includes are spelled relative to Source/ or Include/.

# Host tools found off PATH (Scripts/Setup/find-host-tools.sh links them into build/host-bin, e.g. debugfs
# from /usr/sbin) and the SDL3 that Tools/Fetch/fetch-sdl3.py builds into Tools/sdl3 are visible to every
# recipe. PATH comes last: a tool on PATH wins, and the SDL3 build exists only when the system has none.
export PATH := $(PATH):$(CURDIR)/build/host-bin
PKG_CONFIG_PATH := $(if $(PKG_CONFIG_PATH),$(PKG_CONFIG_PATH):)$(CURDIR)/Tools/sdl3/lib/pkgconfig
export PKG_CONFIG_PATH
# pkg-config is given the path on its own command line: make 4.3 (Ubuntu 24.04, Debian 12) does not pass a
# variable exported by the makefile to $(shell), so a system SDL3 alone would decide whether Android apps get a
# host window.
PKGCONFIG := env PKG_CONFIG_PATH='$(PKG_CONFIG_PATH)' pkg-config

CXX      ?= g++
INCDIR   := Include
BUILD_PROFILE ?= release
# `make debug` builds the debug profile with ASan and UBSan. These are defaults set here, not command-line values: a command-line
# CXXFLAGS would override every `CXXFLAGS +=` below (the ffmpeg flags, and the generated-include path of CacheRecording.cpp).
ifeq ($(BUILD_PROFILE),debug)
CXXFLAGS ?= -O0 -g -std=c++20 -pthread -Wall -Wextra -fsanitize=address,undefined -I$(INCDIR) -ISource -MMD -MP
LDFLAGS  ?= -pthread -fsanitize=address,undefined
endif
CXXFLAGS ?= -O3 -std=c++20 -pthread -Wall -Wextra -I$(INCDIR) -ISource -MMD -MP
LDFLAGS  ?= -pthread

# Android's host-backed Codec2 transport. Builds without these optional host
# libraries keep explicit ENOSYS behavior instead of advertising fake decoders.
USE_MEDIA ?= 1
ifeq ($(USE_MEDIA),1)
ifneq ($(shell $(PKGCONFIG) --exists libavcodec libavutil libswscale 2>/dev/null && echo yes),)
    CXXFLAGS += $(shell $(PKGCONFIG) --cflags libavcodec libavutil libswscale) -DBIFROST_MEDIA_FFMPEG
    LDFLAGS += $(shell $(PKGCONFIG) --libs libavcodec libavutil libswscale)
endif
endif

USE_SDL2 ?= 1
USE_THUNK_GL ?= 1
# Android host window only; guest SDL2 thunk ABI remains unchanged.
USE_SDL3 ?= $(USE_SDL2)
# Optional Tracy timeline profiling (Source/System/Core/TracyProfile.*): run Tools/Fetch/fetch-tracy.sh, then make USE_TRACY=1.
# Its objects live in their own directory, and the root bifrost-emu and libbifrost.a are left as they are.
USE_TRACY ?= 0
BUILD_DIR ?= build/$(BUILD_PROFILE)-sdl$(USE_SDL2)-gl$(USE_THUNK_GL)$(if $(filter 1,$(USE_TRACY)),-tracy)
OBJDIR   := $(BUILD_DIR)
TARGET   ?= $(BUILD_DIR)/bifrost-emu
# The emulator build that install-asgard.py records as the one an installed Asgard belongs with (Scripts/Android/android_pairing.py).
export BIFROST_BUILT_EMULATOR := $(TARGET)
LIB      := $(OBJDIR)/libbifrost.a
FROST_LIB := $(OBJDIR)/libfrostjit.a
DESKTOP_LIB := $(OBJDIR)/libbifrost-desktop.so
CONFIG_STAMP := $(OBJDIR)/.build-config
SOURCE_STAMP := $(OBJDIR)/.source-list
MUSL_CC ?= Tools/aarch64-linux-musl-cross/bin/aarch64-linux-musl-gcc
GLIBC_CC ?= Tools/aarch64-linux-gnu-cross/bin/aarch64-none-linux-gnu-gcc
CROSS_CC ?= $(MUSL_CC)

# Auto-discover all .cpp under Source/ except the C API (added to
# LIB_SOURCES below so libbifrost.a exposes Bifrost.h), plus Source/Main.cpp.
SOURCES  := $(shell find Source -name '*.cpp' -not -path 'Source/System/API/*' -not -path 'Source/FrostCPU/*' -not -path Source/Main.cpp | sort) Source/Main.cpp
ifeq ($(USE_TRACY),1)
ifeq ($(wildcard Tools/tracy/public/TracyClient.cpp),)
$(error USE_TRACY=1 needs the Tracy sources: run Tools/Fetch/fetch-tracy.sh)
endif
# Tracy starts only when asked to (TRACY_MANUAL_LIFETIME + TRACY_DELAYED_INIT), keeps no events until a viewer connects
# (TRACY_ON_DEMAND), and leaves the signal handlers to Bifrost: its crash handler would replace the SIGSEGV handler that
# guest fault recovery relies on.
CXXFLAGS += -DBIFROST_TRACY -DTRACY_ENABLE -DTRACY_ON_DEMAND -DTRACY_MANUAL_LIFETIME -DTRACY_DELAYED_INIT -DTRACY_NO_CRASH_HANDLER -ITools/tracy/public
LDFLAGS  += -ldl
SOURCES  += Tools/tracy/public/TracyClient.cpp
endif
OBJECTS  := $(patsubst %.cpp,$(OBJDIR)/%.o,$(SOURCES))
DEPS     := $(OBJECTS:.o=.d)   # auto-generated header dependency files

# Library objects (everything except Source/Main.cpp, PLUS the C API wrapper)
# and the native bridge adapter (if libffi is available, see below).
LIB_SOURCES := $(filter-out Source/Main.cpp,$(SOURCES)) Source/System/API/CAPI.cpp

# Native bridge adapter (Source/System/API/NativeBridge.cpp): exports the Android ART
# NativeBridgeItf table so libbifrost can serve as a native bridge
# (-XX:NativeBridge) for AArch64 apps on x86_64 hosts. Trampolines are
# libffi closures, so libffi is a hard dependency when enabled. Auto-
# disabled (with a warning) if libffi is unavailable.
NB_FFI_OK := $(shell echo 'int main(void){return 0;}' | $(CXX) -x c++ - -lffi -o /dev/null 2>/dev/null && echo yes)
ifeq ($(NB_FFI_OK),yes)
    LIB_SOURCES += Source/System/API/NativeBridge.cpp
    LDFLAGS += -lffi
else
    $(warning "libffi not found — native bridge adapter (Source/System/API/NativeBridge.cpp) disabled; install libffi-dev")
endif
LIB_OBJECTS := $(patsubst %.cpp,$(OBJDIR)/%.o,$(LIB_SOURCES))

# Standalone FrostJIT CPU library (no Bifrost OS layer): FrostJIT + interpreter +
# guest Memory/CPU + Source/FrostCPU (frost::CPU and its C API).
FROST_LIB_SOURCES := $(filter-out Source/FrostJIT/Runtime/EmulatorBridge.cpp,$(filter Source/FrostJIT/%,$(SOURCES))) \
    $(shell find Source/Interpreter -name '*.cpp' | sort) \
    Source/System/Memory/Memory.cpp Source/System/Memory/Allocation.cpp \
    Source/System/Memory/Discard.cpp Source/System/Memory/HostUserfault.cpp \
    Source/System/Core/DecodeCache.cpp \
    $(shell find Source/FrostCPU -name '*.cpp' | sort)
# The headers the core may include: its own folders plus the shared headers it owns outside them. `core-include-check`
# compiles FROST_LIB_SOURCES against these alone.
FROST_LIB_HEADERS := $(shell find Source/FrostJIT Source/Interpreter Source/FrostCPU Source/System/Memory Include/FrostJIT \
        \( -name '*.hpp' -o -name '*.h' -o -name '*.inc' \) | sort) \
    Source/System/Core/CPU.hpp Source/System/Core/CoreDebugFlags.hpp Source/System/Core/SignalAbi.hpp \
    Source/System/Core/ExclusiveMonitor.hpp Source/System/Core/HostPagePolicy.hpp Source/System/Core/NativeLibc.hpp \
    Source/System/Core/TracyProfile.hpp Include/Bifrost/Types.hpp \
    Include/Generated/SIMDTable.hpp Include/Generated/FixedPointTable.hpp Include/Generated/NativeSimdTable.hpp
FROST_LIB_OBJECTS := $(patsubst %.cpp,$(OBJDIR)/%.o,$(FROST_LIB_SOURCES))
DEPS += $(FROST_LIB_OBJECTS:.o=.d) $(OBJDIR)/Tests/Unit/frost_cpu_api.d
# Source/System/API/*.o files generate .d files via the pattern rule below, but DEPS above
# only covered OBJECTS (Source/* + main) — the api objects' deps were never
# included, so a header layout change left stale api objects in libbifrost.a
# (false test-capi segfault; always needed a clean rebuild). fold them in.
DEPS += $(LIB_OBJECTS:.o=.d)
# host test objects get their own .d files from the explicit recipes below.
DEPS += $(OBJDIR)/test_capi_host.d $(OBJDIR)/test_nb_host.d

HEADERS  := $(shell find Include Source -name '*.hpp' -o -name '*.h')

ifeq ($(USE_SDL2),1)
    SDL2_CFLAGS ?= $(shell sdl2-config --cflags 2>/dev/null)
    SDL2_LIBS   ?= $(shell sdl2-config --libs   2>/dev/null)
    ifneq ($(SDL2_CFLAGS),)
        CXXFLAGS += $(SDL2_CFLAGS) -DBIFROST_USE_SDL2 -DBIFROST_THUNK_HAVE_SDL2
        LDFLAGS  += $(SDL2_LIBS)
    else
        $(warning "sdl2-config not found — building headless (install libsdl2-dev for SDL2)")
    endif
endif

ifeq ($(USE_SDL3),1)
    SDL3_CFLAGS := $(shell $(PKGCONFIG) --cflags sdl3 2>/dev/null)
    SDL3_AVAILABLE := $(shell $(PKGCONFIG) --exists 'sdl3 >= 3.2.0' 2>/dev/null && echo yes)
    ifeq ($(SDL3_AVAILABLE),yes)
        CXXFLAGS += $(SDL3_CFLAGS) $(shell $(PKGCONFIG) --cflags wayland-client x11) -DBIFROST_USE_SDL3
        LDFLAGS += $(shell $(PKGCONFIG) --libs wayland-client x11)
    else
        $(warning "SDL3 development headers unavailable; Android window backend returns ENOSYS")
    endif
endif

ifeq ($(USE_THUNK_GL),1)
    ifneq ($(SDL2_CFLAGS),)
        CXXFLAGS += -DBIFROST_THUNK_HAVE_GL -DBIFROST_THUNK_HAVE_EGL
        LDFLAGS  += -lGL -lEGL
    endif
endif

.PHONY: all spirvgen spirvgen-check opgen opgen-check nativegen nativegen-check nativegen-expect opgen-thunk opgen-thunk-check proxy-check wlgen wlgen-check wlviewporter wlviewporter-check vkmarshal vkmarshal-check vkcoverage vkcoverage-check vkxml-check glxml-check glcoverage-check egl-check opgen-fpfixed opgen-fpfixed-check test clean install uninstall lib debug setup setup-tests check-all test-capi test-nb generated-check ci FORCE

all: $(TARGET) $(DESKTOP_LIB)
ifeq ($(BUILD_PROFILE),release)
ifeq ($(TARGET),$(BUILD_DIR)/bifrost-emu)
ifneq ($(USE_TRACY),1)
	# Rename over the root copy: a running broker holds it open and cp fails with ETXTBSY.
	cp $(TARGET) bifrost-emu.new && mv -f bifrost-emu.new bifrost-emu
	@if [ -f "$(TARGET).build-info.json" ]; then \
		cp "$(TARGET).build-info.json" bifrost-emu.build-info.json.new && \
		mv -f bifrost-emu.build-info.json.new bifrost-emu.build-info.json; \
	else rm -f bifrost-emu.build-info.json; fi
	cp $(DESKTOP_LIB) libbifrost-desktop.so.new && mv -f libbifrost-desktop.so.new libbifrost-desktop.so
endif
endif
endif

# Regenerate the opcode-decode tables (SIMDTable.hpp) from the specs.
# Requires python3. The generated headers are committed, so a plain `make`
# does NOT invoke this; run `make opgen` explicitly when a spec changes.
OPGEN_SPECS := Tools/CodeGen/simd_dp.txt
OPGEN_GEN   := Tools/CodeGen/opgen.py
OPGEN_OUTS  := Include/Generated/SIMDTable.hpp

opgen: $(OPGEN_OUTS)

$(OPGEN_OUTS): $(OPGEN_SPECS) $(OPGEN_GEN)
	python3 Tools/CodeGen/opgen.py $(OPGEN_SPECS) $@

# CI/navigation guard: fail if the committed generated header has drifted
# from the spec (i.e. someone edited the spec but forgot `make opgen`).
opgen-check:
	python3 Tools/CodeGen/opgen.py --check $(OPGEN_SPECS) $(OPGEN_OUTS)

# Native SIMD helper encodings: one spec drives FrostJIT's classifier and a
# generated guest test checked against QEMU hashes (nativegen-expect needs
# qemu-aarch64 and the cross toolchain; commit the refreshed expectations).
NATIVEGEN_ARGS := Tools/CodeGen/native_simd.txt Tools/CodeGen/native_simd_expected.txt \
	Include/Generated/NativeSimdTable.hpp Tests/Unit/jit_native_simd_gen.c

nativegen:
	python3 Tools/CodeGen/nativegen.py $(NATIVEGEN_ARGS)

nativegen-check:
	python3 Tools/CodeGen/nativegen.py --check $(NATIVEGEN_ARGS)

nativegen-expect: nativegen
	$(MAKE) cross SRC=Tests/Unit/jit_native_simd_gen.c OUT=Tests/Unit/jit_native_simd_gen.elf
	qemu-aarch64 Tests/Unit/jit_native_simd_gen.elf gen > Tools/CodeGen/native_simd_expected.txt
	python3 Tools/CodeGen/nativegen.py $(NATIVEGEN_ARGS)
	$(MAKE) cross SRC=Tests/Unit/jit_native_simd_gen.c OUT=Tests/Unit/jit_native_simd_gen.elf

# GraphicThunk symbol-signature table (same pattern as the SIMD_DP decode
# tables above): Tools/CodeGen/thunk_dp.txt is the single source of truth
# for which GL/GLES/EGL/SDL2/GLFW symbol is thunked and how it is
# marshalled. Generated into Include/Generated/ThunkTable.hpp, consumed by both
# registration (register_known_symbols_) and dispatch (policy switch).
THUNK_SPECS := Tools/CodeGen/thunk_dp.txt
THUNK_GEN   := Tools/CodeGen/thunkgen.py
THUNK_OUTS  := Include/Generated/ThunkTable.hpp

opgen-thunk: $(THUNK_OUTS)

$(THUNK_OUTS): $(THUNK_SPECS) $(THUNK_GEN)
	python3 Tools/CodeGen/thunkgen.py $(THUNK_SPECS) $@

opgen-thunk-check:
	python3 Tools/CodeGen/thunkgen.py --check $(THUNK_SPECS) $(THUNK_OUTS)

# DisplayProxy coverage audit: PROXY-policy spec rows vs hand-written
# proxy_dispatch_ handlers. Informational only (missing handlers are a
# demand-driven backlog, not drift) — prints the backlog, always exits 0.
proxy-check:
	python3 Tools/CodeGen/proxycheck.py

# Wayland protocol signature table (same pattern as the SIMD_DP decode
# tables): ThirdParty/WaylandXML/wayland.xml + xdg-shell.xml (vendored, like
# the Khronos registries) are the source of truth for per-message arg
# signatures consumed by the DisplayProxy marshal work.
WL_XML := ThirdParty/WaylandXML/wayland.xml ThirdParty/WaylandXML/xdg-shell.xml
WL_GEN := Tools/CodeGen/wlgen.py
WL_OUT := Include/Generated/WaylandTable.hpp

wlgen: $(WL_OUT)

$(WL_OUT): $(WL_XML) $(WL_GEN)
	python3 Tools/CodeGen/wlgen.py $(WL_XML) $@

wlgen-check:
	python3 Tools/CodeGen/wlgen.py --check $(WL_XML) $(WL_OUT)

# Android window subsurfaces scale pixel buffers with wp_viewporter. The
# client glue is wayland-scanner output from the vendored stable XML
# (wayland-protocols 1.36), committed so builds need neither tool nor package.
WL_VIEWPORTER_XML := ThirdParty/WaylandXML/viewporter.xml
WL_VIEWPORTER_OUT := Include/Generated/ViewporterClient.h Include/Generated/ViewporterProtocol.inc

wlviewporter:
	wayland-scanner client-header $(WL_VIEWPORTER_XML) Include/Generated/ViewporterClient.h
	wayland-scanner private-code $(WL_VIEWPORTER_XML) Include/Generated/ViewporterProtocol.inc

# The scanner stamps its version into each file, and newer ones include
# <stdbool.h> in the private code; compare everything else.
wlviewporter-check:
	@command -v wayland-scanner >/dev/null || { echo "wlviewporter-check: skipped, wayland-scanner is not installed" >&2; exit 0; }; \
	wayland-scanner client-header $(WL_VIEWPORTER_XML) /dev/stdout | \
		diff -I 'Generated by wayland-scanner' - Include/Generated/ViewporterClient.h && \
	wayland-scanner private-code $(WL_VIEWPORTER_XML) /dev/stdout | \
		diff -I 'Generated by wayland-scanner' -I '^#include <stdbool.h>$$' - Include/Generated/ViewporterProtocol.inc

# The texture codec's compute shaders as SPIR-V (Include/Generated/TextureCodecSpirv.hpp). Regenerating needs
# glslc and spirv-val; the check compares the shader sources' SHA-256 with the header's, so it needs neither.
spirvgen:
	python3 Tools/CodeGen/spirvgen.py

spirvgen-check:
	@python3 Tools/CodeGen/spirvgen.py --check

# Vulkan deep-marshal descriptor table (same pattern as the SIMD_DP decode
# tables): ThirdParty/VulkanHeaders/registry/vk.xml is the source of truth for
# struct layouts + per-command staging plans consumed by DisplayThunk's
# VK_CMD_DEEP policy. Generated into Include/Generated/VulkanMarshal.hpp.
VKMARSHAL_XML := ThirdParty/VulkanHeaders/registry/vk.xml
VKMARSHAL_GEN := Tools/CodeGen/vkmarshalgen.py Tools/CodeGen/vkxml.py
VKMARSHAL_OUT := Include/Generated/VulkanMarshal.hpp

vkmarshal: $(VKMARSHAL_OUT)

$(VKMARSHAL_OUT): $(VKMARSHAL_XML) $(VKMARSHAL_GEN)
	python3 Tools/CodeGen/vkmarshalgen.py $(VKMARSHAL_XML) $@

vkmarshal-check:
	python3 Tools/CodeGen/vkmarshalgen.py --check $(VKMARSHAL_XML) $(VKMARSHAL_OUT)

# Audit every VK row in the spec against the vendored Khronos vk.xml:
# arity + pointer-position agreement (catches shifted-pointer-mask bugs
# mechanically). Warnings list dynamically-sized params dispatched as
# plain 'p' — the deep-marshal roadmap.
vkxml-check:
	python3 Tools/CodeGen/vkxmlcheck.py $(THUNK_SPECS) ThirdParty/VulkanHeaders/registry/vk.xml

# Generate the core-Vulkan rows thunk_dp.txt is missing (inside marked
# BEGIN/END comments in the spec, like the GL coverage block):
# VK_CMD_DEEP/_OUT when vkmarshalgen.py has a plan, plain VULKAN when every
# pointer pointee is pointer-free. Commands that need a hand arm (OUT struct
# writeback, template payloads, uncounted void*) are printed with the reason.
vkcoverage:
	python3 Tools/CodeGen/vkcoverage.py $(THUNK_SPECS) $(VKMARSHAL_XML)

vkcoverage-check:
	python3 Tools/CodeGen/vkcoverage.py --check $(THUNK_SPECS) $(VKMARSHAL_XML)

# Audit every GL/GLES row in the spec against the vendored Khronos gl.xml
# (ThirdParty/GLRegistry/gl.xml): arity + pointer-position agreement. Same
# bug class as vkxml-check catches for Vulkan.
glxml-check:
	python3 Tools/CodeGen/glxmlcheck.py $(THUNK_SPECS) ThirdParty/GLRegistry/gl.xml

# Verify the autogenerated core-GL coverage block inside thunk_dp.txt
# matches what glcoverage.py would generate from gl.xml (drift guard).
glcoverage-check:
	python3 Tools/CodeGen/glcoverage.py --check $(THUNK_SPECS) ThirdParty/GLRegistry/gl.xml

# Audit every EGL row against the vendored Khronos egl.xml.
egl-check:
	python3 Tools/CodeGen/eglcheck.py $(THUNK_SPECS) ThirdParty/GLRegistry/egl.xml

# Audit every GLFW/SDL row in the spec against the installed system headers
# (/usr/include/GLFW/glfw3.h, /usr/include/SDL2/*.h): arity +
# pointer-position + float agreement. Same bug class as vkxml-check catches
# for Vulkan (glfwGetVersion/GetWindowSize, SDL_CreateWindowAndRenderer).
# Informational only (discrepancies are a demand-driven backlog, not drift)
# — prints the backlog, always exits 0. Opaque host cookies (GLFWwindow*,
# SDL_Window*, ...) are verbatim 'i' by design; data/OUT pointers must
# be 'p'/'z'.
thunk-hdr-check:
	python3 Tools/CodeGen/thunkhdrcheck.py $(THUNK_SPECS) || true

# FP fixed-point conversion decode table (same pattern as SIMD_DP above):
# Tools/CodeGen/fp_fixconv.txt is the single source of truth for which
# SCVTF/UCVTF/FCVTZS/FCVTZU #fbits form is which (GPR vs FP register
# source/dest). Generated into Include/Generated/FixedPointTable.hpp, consumed by
# the interpreter (Dispatch.cpp), the IR translator (FloatSIMD.cpp)
# and the JIT block heuristic (BlockCompiler.cpp).
FPFIX_SPECS := Tools/CodeGen/fp_fixconv.txt
FPFIX_GEN   := Tools/CodeGen/fpgen.py
FPFIX_OUTS  := Include/Generated/FixedPointTable.hpp

opgen-fpfixed: $(FPFIX_OUTS)

$(FPFIX_OUTS): $(FPFIX_SPECS) $(FPFIX_GEN)
	python3 Tools/CodeGen/fpgen.py $(FPFIX_SPECS) $@

opgen-fpfixed-check:
	python3 Tools/CodeGen/fpgen.py --check $(FPFIX_SPECS) $(FPFIX_OUTS)

# Asgard uses the same metadata implementation without starting a child before its app scope.
$(DESKTOP_LIB): Source/System/Graphics/Display/DesktopRegistry.cpp Source/System/Graphics/Display/DesktopRegistry.hpp $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -fPIC -fvisibility=hidden -fvisibility-inlines-hidden -shared $< -o $@

$(TARGET): $(OBJECTS) $(SOURCE_STAMP) | $(DESKTOP_LIB)
	@rm -f "$@.new.build-info.json"
	$(CXX) $(CXXFLAGS) $(OBJECTS) -o "$@.new" $(LDFLAGS)
	@if command -v python3 >/dev/null; then \
		python3 -B Scripts/Setup/checkout_build.py stamp "$@.new" "$@" $(OBJECTS) || :; fi
	mv -f "$@.new" "$@"
	@if [ -f "$@.new.build-info.json" ]; then mv -f "$@.new.build-info.json" "$@.build-info.json"; \
	else rm -f "$@.build-info.json"; fi

# If flags change without changing a source timestamp, rebuild objects.
FORCE:

# Probe the actual flags only when the configuration changes, before building any objects.
$(CONFIG_STAMP): FORCE
	@mkdir -p $(OBJDIR)
	@tmp="$@.tmp"; { \
	  printf '%s\n' 'CXX=$(CXX)' 'CXXFLAGS=$(CXXFLAGS)' 'LDFLAGS=$(LDFLAGS)' \
	    'USE_SDL2=$(USE_SDL2)' 'USE_SDL3=$(USE_SDL3)' 'USE_THUNK_GL=$(USE_THUNK_GL)' 'BUILD_PROFILE=$(BUILD_PROFILE)'; \
	} > "$$tmp"; \
	if cmp -s "$$tmp" "$@"; then rm -f "$$tmp"; else \
	  printf '%s\n' '#include <span>' 'static_assert(__cplusplus >= 202002L);' 'using Probe = std::span<int>;' | \
	    $(CXX) $(CXXFLAGS) -MMD -MF /dev/null -x c++ -fsyntax-only - || { \
	      echo "Bifrost requires C++20 with std::span. Check CXX and CXXFLAGS (including -std=c++20)." >&2; \
	      rm -f "$$tmp"; exit 1; }; \
	  mv "$$tmp" "$@"; \
	fi

$(OBJECTS) $(LIB_OBJECTS): $(CONFIG_STAMP)
# Tracy's own sources are not ours to clean of warnings.
$(OBJDIR)/Tools/tracy/public/TracyClient.o: CXXFLAGS += -w

# Relink/rearchive when files are removed or renamed, even if the remaining
# objects are older than the output. Do not force recompilation for this.
$(SOURCE_STAMP): FORCE
	@mkdir -p $(OBJDIR)
	@printf '%s\n' $(SOURCES) $(LIB_SOURCES) > $@.tmp
	@if ! cmp -s $@.tmp $@; then mv $@.tmp $@; else rm -f $@.tmp; fi

# The persistent JIT cache fingerprints the value of every BIFROST_* switch the
# JIT and the debug flags read (Source/FrostJIT/Runtime/CacheRecording.cpp).
# Listed from the sources on every build (the quoted names in CoreDebugFlags.hpp
# and DebugFlags.hpp and any getenv("BIFROST_...") in Source/FrostJIT), so a new
# switch cannot be missed; the file is replaced only when the list changes.
JIT_SWITCHES := $(OBJDIR)/generated/JitCodegenSwitches.inc
$(JIT_SWITCHES): FORCE
	@mkdir -p $(dir $@)
	@{ grep -rhoE 'getenv\("BIFROST_[A-Z0-9_]+"' Source/FrostJIT; \
	   grep -hoE '"BIFROST_[A-Z0-9_]+"' Source/System/Core/CoreDebugFlags.hpp Source/System/Core/DebugFlags.hpp; } | \
	  grep -oE 'BIFROST_[A-Z0-9_]+' | grep -vE '^BIFROST_JIT_(DISK_CACHE.*|CACHE_APP)$$|^BIFROST_WINDOW_STATS' | \
	  LC_ALL=C sort -u | sed 's/.*/"&",/' > $@.tmp
	@if ! cmp -s $@.tmp $@; then mv $@.tmp $@; else rm -f $@.tmp; fi
$(OBJDIR)/Source/FrostJIT/Runtime/CacheRecording.o: $(JIT_SWITCHES)
$(OBJDIR)/Source/FrostJIT/Runtime/CacheRecording.o: private CXXFLAGS += -I$(OBJDIR)/generated

# Pattern rule: compile any .cpp under Source/ or Source/Main.cpp to an object under BUILD_DIR.
# Header dependencies are auto-tracked via -MMD -MP (see DEPS above).
$(OBJDIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# Include auto-generated header dependencies (silently ignore if missing).
-include $(DEPS)

# Build a configuration-specific archive and refresh the conventional root
# copy for existing API consumers.
lib: $(LIB)
ifneq ($(USE_TRACY),1)
	cp $(LIB) libbifrost.a
endif

$(LIB): $(LIB_OBJECTS) $(SOURCE_STAMP) Makefile
	@rm -f $@.tmp
	ar rcs $@.tmp $(LIB_OBJECTS)
	mv $@.tmp $@
	@echo "Built $@ (excludes Source/Main.cpp; link your own driver)"

# Standalone FrostJIT CPU library (Include/FrostJIT/FrostCPU.hpp).
.PHONY: frostlib lib-frost test-frost-cpu core-include-check
frostlib: $(FROST_LIB)
lib-frost: $(FROST_LIB)
	cp $(FROST_LIB) libfrostjit.a

$(FROST_LIB): $(FROST_LIB_OBJECTS) Makefile
	@rm -f $@.tmp
	ar rcs $@.tmp $(FROST_LIB_OBJECTS)
	mv $@.tmp $@
	@echo "Built $@ (standalone FrostJIT CPU library; link with -pthread -ldl)"

test-frost-cpu: $(FROST_LIB) $(OBJDIR)/Tests/Unit/frost_cpu_api.o
	$(CXX) -pthread $(OBJDIR)/Tests/Unit/frost_cpu_api.o $(FROST_LIB) -ldl -o $(OBJDIR)/frost_cpu_api
	$(OBJDIR)/frost_cpu_api
	BIFROST_NO_CHAIN_SKIP=1 $(OBJDIR)/frost_cpu_api

# frost-run: the CPU core's own runner for static AArch64 Linux programs (Tests/FrostRun/). It sees only the public
# Include/FrostJIT API (no -ISource) and links only libfrostjit.a. `make test-frost-run` runs the JIT fixtures on it.
.PHONY: frost-run test-frost-run
FROST_RUN_OBJECTS := $(patsubst %.cpp,$(OBJDIR)/%.o,$(sort $(wildcard Tests/FrostRun/*.cpp)))
DEPS += $(FROST_RUN_OBJECTS:.o=.d)
$(FROST_RUN_OBJECTS): private CXXFLAGS := $(filter-out -ISource,$(CXXFLAGS))
frost-run: $(OBJDIR)/frost-run
$(OBJDIR)/frost-run: $(FROST_RUN_OBJECTS) $(FROST_LIB)
	$(CXX) -pthread $(FROST_RUN_OBJECTS) $(FROST_LIB) -ldl -o $@
test-frost-run: $(OBJDIR)/frost-run
	@bash Scripts/Testing/test_frost_run.sh $(OBJDIR)/frost-run

# The core's sources compile against FROST_LIB_HEADERS alone (a Bifrost header fails there, though -ISource finds it).
core-include-check: $(JIT_SWITCHES)
	@CXX="$(CXX)" bash Scripts/Testing/check_core_includes.sh $(OBJDIR)/generated "$(FROST_LIB_SOURCES)" "$(FROST_LIB_HEADERS)"

# Debug + ASan/UBSan build uses isolated objects and can coexist with release.
debug:
	$(MAKE) BUILD_PROFILE=debug BUILD_DIR=build/debug TARGET=build/debug/bifrost-emu-dbg \
	  USE_SDL2=0 USE_THUNK_GL=0 all

# ── Test runner ────────────────────────────────────────────────────────
# `make check` runs the standalone test script (Scripts/Testing/run_tests.sh),
# which categorizes tests, colorizes output, and prints a summary table.
# Supports filters: `make check ARGS="--toybox"` or `make check ARGS="--filter md5"`.
# See `./Scripts/Testing/run_tests.sh --help` for all options.
.PHONY: check check-quick check-nojit check-fwd verify
check: $(TARGET)
	./Scripts/Testing/run_tests.sh --emu $(TARGET) $(ARGS)

check-quick: $(TARGET)
	./Scripts/Testing/run_tests.sh --emu $(TARGET) --quick

check-nojit: $(TARGET)
	./Scripts/Testing/run_tests.sh --emu $(TARGET) --no-jit --quick

check-fwd: $(TARGET)
	./Scripts/Testing/run_tests.sh --emu $(TARGET) --fwd --quick

# Run all test programs.
#
# JIT is the default execution mode. The first loop runs every .elf
# under the JIT (with stdin redirected from /dev/null so interactive
# programs don't block). The second loop runs the JIT-specific
# regression suite (Tests/Unit/jit_*.elf) under the interpreter (--no-jit)
# to catch decoder/interpreter drift. Interactive programs that need
# real stdin (echo, repl, sh, fgets_test, cat-with-args) and the
# infinite `yes` program are excluded from the auto-loop -- run them
# by hand.
test: $(TARGET)
	@echo "--- Running test suite (JIT, default) ---"
	@for f in Tests/Asm/*.elf Tests/Unit/*.elf Tests/Apps/*.elf; do \
	case "$$f" in \
	*/echo.elf|*/repl.elf|*/sh.elf|*/fgets_test.elf|*/yes.elf|*/cat.elf|*/tr.elf) \
	echo "--- skipping interactive/infinite: $$f ---"; continue;; \
	esac; \
	echo "--- $$f ---"; \
	timeout 10 ./$(TARGET) $$f </dev/null \
	|| echo "FAILED (rc=$$?): $$f"; \
	done
	@echo "--- Running JIT regression suite under interpreter (--no-jit) ---"
	@for f in Tests/Unit/jit_*.elf; do \
	echo "--- $$f (interp) ---"; \
	timeout 10 ./$(TARGET) --no-jit $$f </dev/null \
	|| echo "FAILED (rc=$$?): $$f"; \
	done
	@echo "--- Done. ---"

# Differential replay plus separate threaded oracle runs (no shared-memory replay).
SHELL := /bin/bash
verify: $(TARGET) test-register-passing-plan test-native-simd-helpers test-guest-debugger-before-fork test-frost-cpu \
        core-include-check test-frost-run
	@bash Scripts/Testing/verify_jit.sh "$(TARGET)"


# Cross-compile a test program with the bundled musl toolchain.
# Usage: make cross SRC=Tests/Unit/jit_csel.c OUT=Tests/Unit/jit_csel.elf
cross:
	@if [ -z "$(SRC)" ] || [ -z "$(OUT)" ]; then \
	echo "Usage: make cross SRC=<file.c> OUT=<file.elf>"; exit 1; \
	fi
	@extra="$(CROSS_EXTRA)"; \
	case "$(SRC)" in \
		Tests/Unit/test_lse_inline.c) extra="$$extra -march=armv8.1-a+lse";; \
		Tests/Apps/test_sha256_full.c|Tests/Apps/test_sha256_crypto.c) extra="$$extra -march=armv8-a+crypto";; \
	esac; \
	$(CROSS_CC) -static -O2 $$extra -o $(OUT) $(SRC)
	@echo "Built $(OUT)"

# Install to /usr/local/bin (override with `make install DESTDIR=/prefix PREFIX=/opt`)
#
# `make && sudo make install` is the way to update. Run as root in a checkout another user owns, install does not
# compile: after an update that would leave root-owned objects in build/ and a root-owned bifrost-emu beside the
# sources, which the next plain `make` cannot replace. It checks the linked build's recorded sources (or
# source timestamps on older builds) and stops with the command to run if they differ. ALLOW_ROOT_BUILD=1
# builds as root anyway. INSTALL_UID and CHECKOUT_UID exist so that this can be tested without root.
PREFIX ?= /usr/local
INSTALL_UID ?= $(shell id -u)
CHECKOUT_UID ?= $(shell stat -c %u . 2>/dev/null || echo 0)
# --setup-rootfs copies these files to a writable per-user cache. Keep the
# list explicit: uninstall must leave other packages and user rootfses alone.
ROOTFS_SETUP_DIR := $(DESTDIR)$(PREFIX)/share/bifrost/setup
LINUX_APP_BIN_DIR := $(DESTDIR)$(PREFIX)/bin
# Only the launcher and the existing pure-Python desktop/scope helpers it imports.
LINUX_APP_FILES := Scripts/Setup/bifrost-app.py Scripts/Android/android_desktop.py \
    Scripts/Android/android_paths.py Scripts/Android/android_sessions.py Scripts/Android/android_settings.py
# Match the SDL symlinks and numeric versions, not adjacent backups or notes.
SDL_LIBRARY_RE := ^libSDL3[.]so([.][0-9]+)*$$
ROOTFS_SETUP_FILES := Scripts/Setup/install-rootfs.sh Scripts/Setup/setup-rootfs.sh \
    Scripts/Setup/make-ld-cache.py Scripts/Setup/fetch-game-libs.py Scripts/Setup/fetch-rootfs-runtime.py \
    Scripts/Setup/fetch-realworld-libs.sh Scripts/Setup/fetch-curl-deps.sh \
    Scripts/Setup/debian-arm64-index.sh Tools/Fetch/fetch-glibc-toolchain.sh \
    Tools/Fetch/fetch-musl-toolchain.sh Tests/Apps/toybox

.PHONY: install-rootfs-setup
install-rootfs-setup:
	@set -e; for f in $(ROOTFS_SETUP_FILES); do \
		install -D -m 755 "$$f" "$(ROOTFS_SETUP_DIR)/$$f"; \
	done

.PHONY: install-linux-app
install-linux-app:
	install -D -m 755 Scripts/Setup/bifrost-app "$(LINUX_APP_BIN_DIR)/bifrost-app"
	@set -e; for f in $(LINUX_APP_FILES); do \
		install -D -m 644 "$$f" "$(ROOTFS_SETUP_DIR)/$$f"; \
	done

install: $(if $(filter 1,$(INSTALL_EXISTING)),install-check,$(if $(and $(filter 0,$(INSTALL_UID)),$(filter-out 0,$(CHECKOUT_UID)),$(if $(filter 1,$(ALLOW_ROOT_BUILD)),,yes)),install-check,$(TARGET)))
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 755 "$(TARGET)" "$(DESTDIR)$(PREFIX)/bin/"
	@if [ -f "$(DESKTOP_LIB)" ]; then \
		install -D -m 644 "$(DESKTOP_LIB)" "$(DESTDIR)$(PREFIX)/lib/bifrost/libbifrost-desktop.so"; \
	else echo "The reused build has no shared desktop metadata library."; fi
	$(MAKE) install-rootfs-setup install-linux-app
	@set -e; if [ -e Tools/sdl3/lib/libSDL3.so.0 ]; then \
		install -d "$(DESTDIR)$(PREFIX)/lib/bifrost"; \
		for f in Tools/sdl3/lib/libSDL3.so*; do \
			[[ $${f##*/} =~ $(SDL_LIBRARY_RE) ]] || continue; \
			cp -a "$$f" "$(DESTDIR)$(PREFIX)/lib/bifrost/"; \
		done; \
		echo "Installed the SDL3 built by Tools/Fetch/fetch-sdl3.py to $(PREFIX)/lib/bifrost."; \
	fi
	@echo "Dynamic programs also need a rootfs: make install-rootfs (system) or Scripts/Setup/install-rootfs.sh (user)."
	@echo "Android apps need Asgard: make install-asgard (system) or Scripts/Setup/install-asgard.py (user)."

.PHONY: install-check
install-check:
	@if [ ! -x "$(TARGET)" ]; then \
		echo "error: $(TARGET) is not built. Run make as your user first (so root owns no build files), then sudo make install." >&2; exit 1; \
	fi
	@test "$(INSTALL_EXISTING)" = 1 || test -f "$(DESKTOP_LIB)" || { echo "error: $(DESKTOP_LIB) is not built. Run make first." >&2; exit 1; }
	@if [ "$(INSTALL_EXISTING)" = 1 ] && [ "$$BIFROST_INSTALL_PREFLIGHT_DONE" = 1 ]; then exit 0; fi; \
	status=2; if command -v python3 >/dev/null; then \
		status=0; python3 -B Scripts/Setup/checkout_build.py check "$(TARGET)" \
			$(if $(filter 1,$(INSTALL_EXISTING)),,--strict) || status=$$?; \
	fi; \
	case "$$status" in 0) exit 0 ;; 3) exit 1 ;; esac; \
	[ "$(INSTALL_EXISTING)" = 1 ] || { newer=$$(find Source Include Plugins -type f \( -name '*.cpp' -o -name '*.hpp' -o -name '*.h' -o -name '*.c' -o -name '*.inc' \) -newer "$(TARGET)" -print -quit 2>/dev/null); \
	if [ -n "$$newer" ]; then \
		echo "error: $(TARGET) is older than $$newer. Run make as your user first (so root owns no build files), then sudo make install." >&2; exit 1; \
	fi; }

uninstall:
	@[ -e "$(DESTDIR)$(PREFIX)/bin/bifrost-emu" ] || { echo "no bifrost-emu in $(DESTDIR)$(PREFIX)/bin"; \
	  for h in "$$HOME" "$$(getent passwd "$$SUDO_USER" 2>/dev/null | cut -d: -f6)"; do \
	    [ -n "$$h" ] && [ -e "$$h/.local/bin/bifrost-emu" ] && echo "  there is one in $$h/.local: run make uninstall PREFIX=$$h/.local (as yourself, without sudo)"; \
	  done; true; }
	rm -f "$(DESTDIR)$(PREFIX)/bin/bifrost-emu" "$(LINUX_APP_BIN_DIR)/bifrost-app" "$(DESTDIR)$(PREFIX)/lib/bifrost/libbifrost-desktop.so"
	@set -e; for f in "$(DESTDIR)$(PREFIX)/lib/bifrost/"libSDL3.so*; do \
		[[ $${f##*/} =~ $(SDL_LIBRARY_RE) ]] || continue; \
		rm -f "$$f"; \
	done
	@rmdir "$(DESTDIR)$(PREFIX)/lib/bifrost" 2>/dev/null || :
	@set -e; for f in $(ROOTFS_SETUP_FILES) $(LINUX_APP_FILES); do rm -f "$(ROOTFS_SETUP_DIR)/$$f"; done
	@for d in Scripts/Setup Scripts/Android Scripts Tools/Fetch Tools Tests/Apps Tests ""; do \
		rmdir "$(ROOTFS_SETUP_DIR)/$$d" 2>/dev/null || :; \
	done

# Debian/Ubuntu package (needs build-essential, debhelper and the Build-Depends in debian/control):
# writes ../bifrost-emu_<version>_amd64.deb. Install it with `sudo apt install ../bifrost-emu_*.deb`.
.PHONY: deb
deb:
	dpkg-buildpackage -us -uc -b -j$$(nproc)

# The guest rootfs lives in $(PREFIX)/share/bifrost/rootfs, where bifrost-emu
# looks for it. This target uses already-cached pinned runtime packages
# (or existing SDKs with AARCH64_SYSROOT) and never downloads as root.
# A per-user install is simpler: run bifrost-emu --setup-rootfs.
# Asgard (the Android layer) goes to $(PREFIX)/share/bifrost/asgard with a `asgard`
# command in $(PREFIX)/bin. install-asgard first builds what the checkout lacks or has out of date
# (the app launcher after its Java changed, the adapters after theirs, a framework tree older than its
# scripts, anything not yet downloaded: the steps of android-provision, each of which keeps what is
# current), as the checkout's owner when make runs as root so that root owns no build files. Then
# only the files that differ are copied. To update: `git pull`, `make`, `sudo make install-asgard`.
# The microG APKs are downloaded by the installer when they are missing or the wrong size.
# Scripts/Setup/install-asgard.py --no-build installs only what is already built.
#
# provision-asgard does everything from a fresh clone: about 1.5 GB of pinned downloads and
# the builds (android-provision), then the install. Each step keeps what is already verified, so
# it can be run again. The default PREFIX, /usr/local, needs root, and that is checked first.
# `make android-provision` alone builds everything Android needs in the checkout (and rebuilds only
# what changed); install for yourself with PREFIX=$(HOME)/.local.
# android_framework.py builds ART only with the framework tree; the [ -f ] covers a tree left without ART.
# --replace-obsolete deletes a framework or ART tree that an update made unusable (another image, manifest format or
# codec adapters) and provisions it again; it never touches a current, modified or installed tree.
#
# bootstrap is the one command for a fresh clone: the host packages (deps), the emulator, then
# provision-asgard, all for your user under ~/.local unless you give a PREFIX. Run it as yourself:
# deps asks for sudo itself, and only if a package is missing.
ASGARD_TOOLS := python3 java javac keytool clang ld.lld debugfs readelf curl
BOOTSTRAP_PREFIX = $(if $(filter file undefined,$(origin PREFIX)),$(HOME)/.local,$(PREFIX))
.PHONY: install-asgard uninstall-asgard provision-asgard android-provision deps bootstrap install-local
install-local:
	sh ./install.sh --reuse-build --prefix "$(BOOTSTRAP_PREFIX)"
deps:
	bash Scripts/Setup/install-deps.sh

bootstrap:
	@if [ "$$(id -u)" = 0 ] && [ "$(origin PREFIX)" = file ]; then \
		echo "error: run make bootstrap as your own user, or give a PREFIX" >&2; exit 1; \
	fi
	python3 Scripts/Setup/install-asgard.py --prefix "$(DESTDIR)$(BOOTSTRAP_PREFIX)" --check-prefix
	bash Scripts/Setup/install-deps.sh
	python3 Tools/Fetch/fetch-sdl3.py || echo "warning: SDL3 could not be built; Android apps will have no host window"
	$(MAKE) -j$$(nproc) install PREFIX="$(BOOTSTRAP_PREFIX)"
	$(MAKE) provision-asgard PREFIX="$(BOOTSTRAP_PREFIX)"
	@case ":$$PATH:" in *":$(BOOTSTRAP_PREFIX)/bin:"*) ;; \
		*) echo "Add $(BOOTSTRAP_PREFIX)/bin to PATH to run bifrost-emu and asgard by name." ;; esac

provision-asgard:
	python3 Scripts/Setup/install-asgard.py --prefix "$(DESTDIR)$(PREFIX)" --check-prefix
	$(MAKE) android-provision
	python3 Scripts/Setup/install-asgard.py --prefix "$(DESTDIR)$(PREFIX)"

android-provision:
	bash Scripts/Setup/find-host-tools.sh $(ASGARD_TOOLS)
	python3 Tools/Android/fetch-android-runtime.py
	python3 Tools/Android/fetch-aapt2.py
	python3 Tools/Android/fetch-android-package-tools.py
	python3 Tools/Android/build-android-adapters.py
	python3 Scripts/Android/android_managed.py build
	python3 Tools/Android/android_framework.py --replace-obsolete
	[ -f build/android-art/rootfs/bifrost-art.json ] || python3 Tools/Android/android_art.py --replace-obsolete
	python3 Tools/Android/android_microg.py

install-asgard:
	python3 Scripts/Setup/install-asgard.py --prefix "$(DESTDIR)$(PREFIX)" $(if $(filter 1,$(ASGARD_OFFLINE)),--offline)

uninstall-asgard:
	python3 Scripts/Setup/install-asgard.py --prefix "$(DESTDIR)$(PREFIX)" --uninstall

.PHONY: install-rootfs uninstall-rootfs
install-rootfs:
	bash Scripts/Setup/install-rootfs.sh --prefix "$(DESTDIR)$(PREFIX)" --no-fetch

uninstall-rootfs:
	bash Scripts/Setup/install-rootfs.sh --prefix "$(DESTDIR)$(PREFIX)" --uninstall

# Remove only the source install under /usr/local, even if PREFIX is set.
.PHONY: uninstall-global
uninstall-global:
	$(MAKE) PREFIX=/usr/local uninstall-asgard uninstall uninstall-rootfs

clean:
	rm -rf build bifrost-emu bifrost-emu-dbg *.o *.d libbifrost.a libfrostjit.a libbifrost-desktop.so

# ── One-click setup ───────────────────────────────────────────────────
# `make setup` runs the bundled bootstrap script: builds the emulator,
# fetches the musl toolchain (if missing), cross-compiles every test,
# sets up the rootfs, and runs the test suite. Idempotent.
setup: all
	./Scripts/Setup/setup.sh

# ── Test toolchains ────────────────────────────────────────────────────
# Most Tests/Unit and Tests/Apps tests are self-contained and are built STATICALLY
# with the musl toolchain (no rootfs needed to run). The tests listed
# below must be DYNAMICALLY linked so they exercise the emulator's ELF
# loader, interpreter, and dl* plumbing — glibc ones use the glibc cross
# toolchain, *_musl variants use the musl toolchain without -static.
# All dynamic tests need the rootfs (BIFROST_ROOT) to run.
GLIBC_DYN_SRCS := \
	Tests/Apps/test_dlopen.c \
	Tests/Apps/test_dlopen_mt.c \
	Tests/Apps/test_dladdr_glibc.c \
	Tests/Apps/test_dyn_legacy_start.c \
	Tests/Apps/test_dyn_thunk_stub.c \
	Tests/Apps/test_dyn_sdl_exit.c \
	Tests/Apps/test_dyn_sdl_thread_malloc.c \
	Tests/Apps/test_dyn_tls_template.c \
	Tests/Apps/test_dyn_hello.c \
	Tests/Apps/test_dyn_write.c \
	Tests/Apps/test_dyn_malloc.c \
	Tests/Apps/test_dyn_printf.c \
	Tests/Apps/test_dyn_system.c \
	Tests/Apps/test_dyn_pthread_min.c \
	Tests/Apps/test_dyn_threads.c \
	Tests/Apps/test_dyn_pthread_stress.c \
	Tests/Apps/test_dyn_pthread_8thread.c \
	Tests/Apps/test_dyn_thread_stack_cache.c \
	Tests/Apps/test_dyn_main_locks.c \
	Tests/Apps/xwayland_wire.c

# Dynamically-linked variants whose .elf name differs from the source.
MUSL_DYN_PAIRS := Tests/Apps/hello_dyn_musl.elf:Tests/Apps/hello_dyn.c \
	Tests/Apps/test_dyn_full_musl.elf:Tests/Apps/test_dyn_full.c
GLIBC_DYN_PAIRS := Tests/Apps/hello_dyn_glibc.elf:Tests/Apps/hello_dyn.c \
	Tests/Unit/jit_native_libc_glibc.elf:Tests/Unit/jit_native_libc.c

# `make setup-tests` fetches the toolchains (if missing) and cross-
# compiles the test .elf files — it does NOT run the test suite or build
# the rootfs. Useful for CI jobs that want to build tests once and run
# them later. A fresh checkout then yields the complete test set.
setup-tests:
	@if ! command -v "$(MUSL_CC)" >/dev/null 2>&1 && [ ! -x "$(MUSL_CC)" ]; then \
	  if [ "$(MUSL_CC)" != "Tools/aarch64-linux-musl-cross/bin/aarch64-linux-musl-gcc" ]; then echo "error: MUSL_CC not found: $(MUSL_CC)" >&2; exit 1; fi; \
		echo "Fetching musl toolchain ..."; \
		./Tools/Fetch/fetch-musl-toolchain.sh; \
	fi
	@if ! command -v "$(GLIBC_CC)" >/dev/null 2>&1 && [ ! -x "$(GLIBC_CC)" ]; then \
	  if [ "$(GLIBC_CC)" != "Tools/aarch64-linux-gnu-cross/bin/aarch64-none-linux-gnu-gcc" ]; then echo "error: GLIBC_CC not found: $(GLIBC_CC)" >&2; exit 1; fi; \
		echo "Fetching glibc toolchain ..."; \
		./Tools/Fetch/fetch-glibc-toolchain.sh; \
	fi
	@CC="$(MUSL_CC)"; \
	count=0; \
	for src in Tests/Unit/*.c Tests/Apps/*.c; do \
		[ -f "$$src" ] || continue; \
		case " $(GLIBC_DYN_SRCS) " in *" $$src "*) continue ;; esac; \
		case "$$src" in Tests/Unit/test_capi.c|Tests/Unit/nb_lib.c) continue ;; esac; \
		elf="$${src%.c}.elf"; \
		[ -f "$$elf" ] && [ "$$elf" -nt "$$src" ] && continue; \
		extra=""; \
		case "$$src" in \
			Tests/Unit/test_lse_inline.c) extra="-march=armv8.1-a+lse";; \
			Tests/Apps/test_sha256_full.c|Tests/Apps/test_sha256_crypto.c) extra="-march=armv8-a+crypto";; \
			Tests/Apps/test_*vulkan*.c) extra="-ITests/Apps/vulkan_headers/include";; \
		esac; \
		if $$CC -static -O2 $$extra -o "$$elf" "$$src" 2>/dev/null; then \
			count=$$((count + 1)); \
		fi; \
	done; \
	echo "Cross-compiled $$count musl-static test binaries."
	@python3 Scripts/Testing/build_asm_tests.py "$(MUSL_CC)"
	@CC="$(MUSL_CC)"; \
	if [ ! -f Tests/Unit/nb_testlib.so ] || [ "Tests/Unit/nb_testlib.so" -ot "Tests/Unit/nb_lib.c" ]; then \
		$$CC -O2 -shared -fPIC -nostdlib Tests/Unit/nb_lib.c -o Tests/Unit/nb_testlib.so && \
		echo "Built Tests/Unit/nb_testlib.so (native bridge test lib)."; \
	fi
	@CC="$(GLIBC_CC)"; \
	count=0; \
	for src in $(GLIBC_DYN_SRCS); do \
		elf="$${src%.c}.elf"; \
		[ -f "$$elf" ] && [ "$$elf" -nt "$$src" ] && [ "$$elf" -nt Makefile ] && continue; \
		if [ "$$src" = Tests/Apps/xwayland_wire.c ]; then \
			if [ -f rootfs/usr/lib/libX11.so.6 ] && [ -f /usr/include/X11/Xlib.h ]; then \
				$$CC -O2 -idirafter /usr/include "$$src" -Lrootfs/usr/lib -Wl,-rpath-link,rootfs/usr/lib -l:libX11.so.6 -o "$$elf" && count=$$((count + 1)); \
			fi; \
			continue; \
		fi; \
		extra=""; \
		case "$$src" in Tests/Apps/test_dlopen.c|Tests/Apps/test_dlopen_mt.c|Tests/Apps/test_dyn_thunk_stub.c|Tests/Apps/test_dyn_sdl_exit.c|Tests/Apps/test_dyn_sdl_thread_malloc.c|Tests/Apps/test_dyn_tls_template.c) extra="-pthread -ldl -lm";; Tests/Apps/test_dyn_legacy_start.c) extra="-nostartfiles";; esac; \
		if $$CC -O2 -o "$$elf" "$$src" $$extra 2>/dev/null; then \
			count=$$((count + 1)); \
		fi; \
	done; \
	echo "Cross-compiled $$count glibc-dynamic test binaries."
	@CC="$(MUSL_CC)"; \
	count=0; \
	for pair in $(MUSL_DYN_PAIRS); do \
		elf="$${pair%%:*}"; src="$${pair#*:}"; \
		[ -f "$$elf" ] && [ "$$elf" -nt "$$src" ] && continue; \
		if $$CC -O2 -o "$$elf" "$$src" 2>/dev/null; then \
			count=$$((count + 1)); \
		fi; \
	done; \
	echo "Cross-compiled $$count musl-dynamic test binaries."
	@CC="$(GLIBC_CC)"; \
	count=0; \
	for pair in $(GLIBC_DYN_PAIRS); do \
		elf="$${pair%%:*}"; src="$${pair#*:}"; \
		[ -f "$$elf" ] && [ "$$elf" -nt "$$src" ] && continue; \
		if $$CC -O2 -o "$$elf" "$$src" 2>/dev/null; then \
			count=$$((count + 1)); \
		fi; \
	done; \
	echo "Cross-compiled $$count glibc-dynamic variant binaries."

# Generated source checks share one entry point for CI and local reviews.
generated-check: spirvgen-check opgen-check nativegen-check opgen-thunk-check wlgen-check wlviewporter-check vkmarshal-check vkcoverage-check vkxml-check glxml-check glcoverage-check egl-check opgen-fpfixed-check

# Local guest-correctness gate: generator drift, host APIs, JIT/interpreter
# regressions, sandbox coverage, and a focused dynamic-glibc run.
# Host tests of the Android window and conversion code: no guest, no real window.
ANDROID_HOST_TESTS := test-android-window-backend test-android-yuv420 test-android-wheel-gestures test-android-pad-cursor test-android-window-size test-android-panel-resolution test-android-window-plugin-cli test-shader-index-conversion

ci: setup-tests generated-check $(TARGET)
	$(MAKE) test-capi
	$(MAKE) test-nb
	$(MAKE) $(ANDROID_HOST_TESTS)
	$(MAKE) verify
	./Scripts/Testing/run_tests.sh --emu $(TARGET) --unit --quick --strict
	./Scripts/Testing/run_tests.sh --emu $(TARGET) --unit --quick --strict --no-jit
	./Scripts/Testing/run_tests.sh --emu $(TARGET) --integration --strict --filter '^test_sandbox$$'
	@./Scripts/Setup/setup-rootfs.sh
	@test -f rootfs/lib/ld-linux-aarch64.so.1 || { echo "error: glibc loader missing from rootfs" >&2; exit 1; }
	./Scripts/Testing/run_tests.sh --emu $(TARGET) --dynamic --strict --filter '^(hello_dyn_glibc|test_dyn_(write|hello|malloc|printf|pthread_min|threads|pthread_stress|pthread_8thread)|test_dladdr_glibc|test_dyn_legacy_start)$$'

# Full validation provisions the rootfs and requires every selected fixture
# except the optional external iperf3/coreutils bundle, which is reported as
# a visible skip when it is not installed. Setup failures are fatal.
check-all: setup-tests generated-check $(TARGET)
	$(MAKE) test-capi
	$(MAKE) test-nb
	$(MAKE) $(ANDROID_HOST_TESTS)
	@./Scripts/Setup/setup-rootfs.sh
	@test -f rootfs/lib/ld-linux-aarch64.so.1 || { echo "error: glibc loader missing from rootfs" >&2; exit 1; }
	@test -f rootfs/lib/ld-musl-aarch64.so.1 || { echo "error: musl loader missing from rootfs" >&2; exit 1; }
	@./Scripts/Testing/run_tests.sh --emu $(TARGET) --strict --allow-missing '^(rw_(iperf3_version|coreutils_)|xwayland_wire$$)'

# The whole suite on a machine that only ran Scripts/Setup/install-deps.sh --tests: fetches the toolchains, builds the
# rootfs and fetches the fixtures first (what check-all leaves to CI's package list), then runs every stage and ends with
# a summary that names each skipped test. See Docs/Development/TESTS.md.
.PHONY: check-fresh
check-fresh: $(TARGET)
	ANDROID_HOST_TESTS="$(ANDROID_HOST_TESTS)" ./Scripts/Testing/check_fresh.sh --emu "$(TARGET)" $(ARGS)

# Host-side C API test: test_capi.c links libbifrost.a and runs on the
# HOST (it cannot be cross-compiled as a guest ELF). Builds and runs it.
# Note: the guest hello.elf path is relative to the repo root.
CAPI_TESTLIB := Tests/Unit/capi_testlib.so
$(CAPI_TESTLIB): Tests/Unit/capi_call_lib.c
	@$(CROSS_CC) -O2 -shared -fPIC -nostdlib $< -o $@
	@echo "Built $@"

test-capi: lib $(TARGET) $(CAPI_TESTLIB)
	@echo "=== Building host C API test ==="
	@mkdir -p $(OBJDIR)
	@$(CXX) -O1 -g -MMD -MP -MF $(OBJDIR)/test_capi_host.d -ISource -x c -c Tests/Unit/test_capi.c -o $(OBJDIR)/test_capi_host.o
	@$(CXX) $(OBJDIR)/test_capi_host.o $(LIB) -o $(OBJDIR)/test_capi_host $(LDFLAGS)
	@echo "=== Running host C API test ==="
	@./$(OBJDIR)/test_capi_host

.PHONY: test-register-passing-plan
test-register-passing-plan:
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) Tests/Host/register_passing_plan.cpp -o $(OBJDIR)/register_passing_plan $(LDFLAGS)
	./$(OBJDIR)/register_passing_plan

.PHONY: test-native-simd-helpers
test-native-simd-helpers:
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) Tests/Host/native_simd_helpers.cpp Source/FrostJIT/CodeGen/Native/NativeSIMD.cpp Source/System/Core/DecodeCache.cpp -o $(OBJDIR)/native_simd_helpers $(LDFLAGS)
	./$(OBJDIR)/native_simd_helpers Tools/CodeGen/native_simd_expected.txt

.PHONY: test-guest-debugger-before-fork
test-guest-debugger-before-fork: $(LIB)
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) Tests/Host/guest_debugger_before_fork.cpp $(LIB) -o $(OBJDIR)/guest_debugger_before_fork $(LDFLAGS)
	./$(OBJDIR)/guest_debugger_before_fork

.PHONY: test-host-timezone
test-host-timezone:
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) Tests/Host/host_timezone.cpp Source/System/Android/Properties/HostTimeZone.cpp Source/System/Android/Properties/Properties.cpp -o $(OBJDIR)/host_timezone $(LDFLAGS)
	./$(OBJDIR)/host_timezone

.PHONY: test-rootfs-discovery
test-rootfs-discovery:
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) Tests/Host/rootfs_discovery.cpp Source/System/Loader/RootfsDiscovery.cpp -o $(OBJDIR)/rootfs_discovery $(LDFLAGS)
	./$(OBJDIR)/rootfs_discovery

.PHONY: test-audio-declick
test-audio-declick:
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) Tests/Host/audio_declick.cpp -o $(OBJDIR)/audio_declick $(LDFLAGS)
	./$(OBJDIR)/audio_declick

.PHONY: test-astc-bc7-transcode
test-astc-bc7-transcode:
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) Tests/Host/astc_bc7_transcode.cpp -o $(OBJDIR)/astc_bc7_transcode -pthread $(LDFLAGS)
	./$(OBJDIR)/astc_bc7_transcode

.PHONY: test-audio-frame-counters
test-audio-frame-counters:
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) Tests/Host/audio_frame_counters.cpp Source/System/Audio/Audio.cpp -o $(OBJDIR)/audio_frame_counters $(LDFLAGS)
	./$(OBJDIR)/audio_frame_counters

.PHONY: test-android-yuv420
test-android-yuv420: $(LIB)
	$(CXX) $(CXXFLAGS) Tests/Unit/android_yuv420_host.cpp $(LIB) -o $(OBJDIR)/android_yuv420_host $(LDFLAGS)
	./$(OBJDIR)/android_yuv420_host

.PHONY: test-android-window-backend
test-android-window-backend: $(LIB)
	$(CXX) $(CXXFLAGS) Tests/Unit/android_window_backend_host.cpp $(LIB) -o $(OBJDIR)/android_window_backend_host $(LDFLAGS)
	./$(OBJDIR)/android_window_backend_host

.PHONY: test-android-pad-cursor
test-android-pad-cursor:
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) Tests/Unit/android_pad_cursor.cpp -o $(OBJDIR)/android_pad_cursor
	./$(OBJDIR)/android_pad_cursor

.PHONY: test-android-window-size
test-android-window-size:
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) Tests/Unit/android_window_size.cpp -o $(OBJDIR)/android_window_size
	./$(OBJDIR)/android_window_size

.PHONY: test-android-panel-resolution
test-android-panel-resolution:
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) Tests/Unit/android_panel_resolution.cpp -o $(OBJDIR)/android_panel_resolution
	./$(OBJDIR)/android_panel_resolution

.PHONY: test-android-wheel-gestures
test-android-wheel-gestures:
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) Tests/Unit/android_wheel_gestures.cpp Source/System/Android/Window/WheelGestures.cpp -o $(OBJDIR)/android_wheel_gestures
	./$(OBJDIR)/android_wheel_gestures

.PHONY: test-shader-index-conversion
test-shader-index-conversion:
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) Tests/Unit/shader_index_conversion.cpp Source/System/Graphics/Thunks/GraphicThunk/ShaderIndexConversion.cpp -o $(OBJDIR)/shader_index_conversion
	./$(OBJDIR)/shader_index_conversion

.PHONY: test-android-goldfish-media
test-android-goldfish-media: $(LIB)
	$(CXX) $(CXXFLAGS) Tests/Unit/android_goldfish_media_host.cpp $(LIB) -o $(OBJDIR)/android_goldfish_media_host $(LDFLAGS)
	./$(OBJDIR)/android_goldfish_media_host

.PHONY: test-android-sdl-backend
test-android-sdl-backend:
ifeq ($(SDL3_AVAILABLE),yes)
	@mkdir -p $(OBJDIR)/test-wayland
	$(CC) -std=c11 -Wall -Wextra -fPIC -shared Tests/Host/android_sdl3_fixture.c $(SDL3_CFLAGS) -o $(OBJDIR)/test-wayland/libSDL3.so.0
	$(CC) -std=c11 -Wall -Wextra -fPIC -shared Tests/Host/wayland_egl_lifetime_fixture.c -o $(OBJDIR)/test-wayland/libwayland-egl.so.1
	$(CXX) $(CXXFLAGS) Tests/Host/android_sdl_backend_lifetime.cpp Source/System/Android/Window/WindowBackend.cpp Source/System/Android/Window/WheelGestures.cpp -o $(OBJDIR)/android_sdl_backend_lifetime -pthread -ldl $(shell $(PKGCONFIG) --libs wayland-client x11)
	LD_LIBRARY_PATH=$(abspath $(OBJDIR)/test-wayland) ./$(OBJDIR)/android_sdl_backend_lifetime
else
	@echo "error: test-android-sdl-backend requires USE_SDL3=1 and SDL3 development headers" >&2
	@exit 1
endif

ANDROID_WINDOW_PLUGIN := $(OBJDIR)/plugins/android-window-sdl.so
.PHONY: android-window-plugin test-android-window-plugin test-android-window-plugin-cli

.PHONY: android-runtime-adapters test-android-package
.PHONY: android-managed-launcher
# Both builds below skip when their output matches the sources; add --force to the script to rebuild anyway.
android-managed-launcher:
	python3 Scripts/Android/android_managed.py build

android-runtime-adapters:
	python3 Tools/Android/build-android-adapters.py

test-android-package: $(TARGET) android-window-plugin android-runtime-adapters
	python3 Scripts/Android/test_android_package.py --emu $(abspath $(TARGET)) --plugin $(abspath $(ANDROID_WINDOW_PLUGIN))
	python3 Scripts/Android/test_android_gamepad.py
	python3 Scripts/Android/test_android_provisioning.py
	python3 Scripts/Android/test_android_pairing.py
	python3 Scripts/Android/test_android_updates.py
	python3 Scripts/Android/test_android_steam.py

android-window-plugin: $(ANDROID_WINDOW_PLUGIN)

$(ANDROID_WINDOW_PLUGIN): Plugins/AndroidWindowSDL/plugin.cpp Source/System/Android/Window/WindowBackend.cpp Source/System/Android/Window/WheelGestures.cpp Source/System/Android/Window/WheelGestures.hpp Source/System/Android/Window/WindowBackend.hpp Include/Bifrost/AndroidWindowPlugin.h Makefile $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -fPIC -fvisibility=hidden -shared Plugins/AndroidWindowSDL/plugin.cpp Source/System/Android/Window/WindowBackend.cpp Source/System/Android/Window/WheelGestures.cpp -o $@ -pthread -ldl $(shell $(PKGCONFIG) --libs wayland-client x11)

test-android-window-plugin: $(LIB)
	$(CC) -std=c11 -Wall -Wextra -IInclude -fPIC -shared Tests/Host/android_window_plugin_fixture.c -o $(OBJDIR)/android_window_plugin_fixture.so
	$(CC) -std=c11 -IInclude -fPIC -shared -DBIFROST_TEST_NO_ENTRY Tests/Host/android_window_plugin_fixture.c -o $(OBJDIR)/android_window_plugin_no_entry.so
	$(CXX) $(CXXFLAGS) Tests/Unit/android_window_plugin_host.cpp $(LIB) -o $(OBJDIR)/android_window_plugin_host $(LDFLAGS)
	./$(OBJDIR)/android_window_plugin_host ./$(OBJDIR)/android_window_plugin_fixture.so ./$(OBJDIR)/android_window_plugin_no_entry.so

# Requires setup-tests (or a cross-built Tests/Unit/hello.elf); never silently skip.
test-android-window-plugin-cli: $(TARGET) test-android-window-plugin
	python3 Scripts/Android/test_android_window_plugin_cli.py --emu $(TARGET) --plugin $(OBJDIR)/android_window_plugin_fixture.so

# Cross-compile the guest AArch64 shared object used by the native bridge
# host test (a -nostdlib -shared lib with JNI-shaped functions; must be
# rebuilt whenever Tests/Unit/nb_lib.c changes).
NB_TESTLIB := Tests/Unit/nb_testlib.so
$(NB_TESTLIB): Tests/Unit/nb_lib.c
	@$(CROSS_CC) -O2 -shared -fPIC -nostdlib Tests/Unit/nb_lib.c -o $@
	@echo "Built $@"

# Host-side native bridge test: test_nb.c links libbifrost.a (which
# contains the adapter when libffi is present) and runs on the HOST. It
# drives the NativeBridgeItf table exactly as ART's libnativebridge would:
# loadLibrary the guest .so, getTrampoline per JNI shorty, and call each
# trampoline through the borrow-CPU path.
test-nb: lib $(TARGET) $(NB_TESTLIB)
	@echo "=== Building host native bridge test ==="
	@mkdir -p $(OBJDIR)
	@$(CXX) -O1 -g -MMD -MP -MF $(OBJDIR)/test_nb_host.d -ISource -x c -c Tests/Unit/test_nb.c -o $(OBJDIR)/test_nb_host.o
	@$(CXX) $(OBJDIR)/test_nb_host.o $(LIB) -o $(OBJDIR)/test_nb_host $(LDFLAGS)
	@echo "=== Running host native bridge test ==="
	@./$(OBJDIR)/test_nb_host

# Hardware telemetry uses the vendored Vulkan ABI without a host SDK dependency.
$(OBJDIR)/Source/System/Graphics/Display/WindowStats.o: CXXFLAGS += -IThirdParty/VulkanHeaders/include
$(OBJDIR)/Source/System/Graphics/Thunks/DisplayThunk/VulkanAstc.o: CXXFLAGS += -IThirdParty/VulkanHeaders/include
$(OBJDIR)/Source/System/Graphics/Thunks/DisplayThunk/Dispatch.o: CXXFLAGS += -IThirdParty/VulkanHeaders/include
