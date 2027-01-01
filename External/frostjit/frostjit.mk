# frostjit.mk — how to build and check the CPU core (FrostJIT, the interpreter, guest memory and the frost::CPU API).
#
# Included by the core's own Makefile and by a host's (Bifrost's). Before including it, set:
#   FROST_DIR   this folder, relative to make's directory ("." in the core's own Makefile)
#   OBJDIR      the object directory; CXX and CXXFLAGS (with $(FROST_INCLUDES)); MUSL_CC for the guest fixtures
#   FROST_SWITCH_HEADERS (optional) more headers whose quoted BIFROST_* names key the JIT disk cache
# The includer provides the pattern rule $(OBJDIR)/%.o: %.cpp and the FORCE target.

FROST_PREFIX   := $(if $(filter .,$(FROST_DIR)),,$(FROST_DIR)/)
FROST_INCLUDES := -I$(FROST_PREFIX)Include -I$(FROST_PREFIX)Source

# Sources a host compiles into its own program, and the standalone wrapper (frost::CPU, its C API and the standalone
# definitions of the host hooks) that only libfrostjit.a carries.
FROST_SOURCES     := $(shell find $(FROST_PREFIX)Source -name '*.cpp' -not -path '$(FROST_PREFIX)Source/FrostCPU/*' | sort)
FROST_CPU_SOURCES := $(shell find $(FROST_PREFIX)Source/FrostCPU -name '*.cpp' | sort)
FROST_LIB_SOURCES := $(FROST_SOURCES) $(FROST_CPU_SOURCES)
FROST_LIB_OBJECTS := $(patsubst %.cpp,$(OBJDIR)/%.o,$(FROST_LIB_SOURCES))
FROST_LIB         := $(OBJDIR)/libfrostjit.a
FROST_TEST_OBJECTS := $(OBJDIR)/$(FROST_PREFIX)Tests/Unit/frost_cpu_api.o
DEPS += $(FROST_LIB_OBJECTS:.o=.d) $(FROST_TEST_OBJECTS:.o=.d)

.PHONY: frostlib lib-frost test-frost-cpu core-include-check frost-run test-frost-run frost-fixtures \
        test-native-simd-helpers test-frostinst frostinst-update frostinst-show frostinst-race opgen opgen-check opgen-fpfixed opgen-fpfixed-check nativegen nativegen-check \
        nativegen-expect frost-generated-check

# ── libfrostjit.a ─────────────────────────────────────────────────────────
frostlib: $(FROST_LIB)
lib-frost: $(FROST_LIB)
	cp $(FROST_LIB) libfrostjit.a

$(FROST_LIB): $(FROST_LIB_OBJECTS)
	@rm -f $@.tmp
	ar rcs $@.tmp $(FROST_LIB_OBJECTS)
	mv $@.tmp $@
	@echo "Built $@ (standalone FrostJIT CPU library; link with -pthread -ldl)"

# The persistent JIT cache fingerprints the value of every BIFROST_* switch the JIT and the debug flags read
# (Source/FrostJIT/Runtime/DiskCache/CacheRecording.cpp): the quoted names in CoreDebugFlags.hpp and FROST_SWITCH_HEADERS, and
# any getenv("BIFROST_...") in Source/FrostJIT. Listed on every build, replaced only when the list changes.
FROST_SWITCH_HEADERS += $(FROST_PREFIX)Source/System/Core/CoreDebugFlags.hpp
JIT_SWITCHES := $(OBJDIR)/generated/JitCodegenSwitches.inc
$(JIT_SWITCHES): FORCE
	@mkdir -p $(dir $@)
	@{ grep -rhoE 'getenv\("BIFROST_[A-Z0-9_]+"' $(FROST_PREFIX)Source/FrostJIT; \
	   grep -hoE '"BIFROST_[A-Z0-9_]+"' $(FROST_SWITCH_HEADERS); } | \
	  grep -oE 'BIFROST_[A-Z0-9_]+' | grep -vE '^BIFROST_JIT_(DISK_CACHE.*|CACHE_APP)$$|^BIFROST_WINDOW_STATS' | \
	  LC_ALL=C sort -u | sed 's/.*/"&",/' > $@.tmp
	@if ! cmp -s $@.tmp $@; then mv $@.tmp $@; else rm -f $@.tmp; fi
$(OBJDIR)/$(FROST_PREFIX)Source/FrostJIT/Runtime/DiskCache/CacheRecording.o: $(JIT_SWITCHES)
$(OBJDIR)/$(FROST_PREFIX)Source/FrostJIT/Runtime/DiskCache/CacheRecording.o: private CXXFLAGS += -I$(OBJDIR)/generated

# The C++ FP helpers run in the guest's rounding mode (Source/System/Core/HostFloat.hpp), so the compiler must not
# assume round-to-nearest in them.
FROST_FP_OBJECTS := $(filter $(OBJDIR)/$(FROST_PREFIX)Source/Interpreter/FloatSIMD/% \
                            $(OBJDIR)/$(FROST_PREFIX)Source/FrostJIT/CodeGen/Native/NativeSIMD.o,$(FROST_LIB_OBJECTS))
$(FROST_FP_OBJECTS): private CXXFLAGS += -frounding-math

# ── Checks ────────────────────────────────────────────────────────────────
test-frost-cpu: $(FROST_LIB) $(FROST_TEST_OBJECTS)
	$(CXX) -pthread $(FROST_TEST_OBJECTS) $(FROST_LIB) -ldl -Wl,--wrap=jit_carry_promote -o $(OBJDIR)/frost_cpu_api
	$(OBJDIR)/frost_cpu_api
	BIFROST_NO_CHAIN_SKIP=1 $(OBJDIR)/frost_cpu_api
	BIFROST_NO_POLL_PAGE=1 $(OBJDIR)/frost_cpu_api
	BIFROST_QUICK_START=0 $(OBJDIR)/frost_cpu_api

# The core's sources compile with only the core's include folders (a host header fails here, though the host's
# build finds it).
core-include-check: $(JIT_SWITCHES)
	@CXX="$(CXX)" bash $(FROST_PREFIX)Scripts/Testing/check_core_includes.sh $(OBJDIR)/generated $(FROST_LIB_SOURCES)

# frost-run (Tests/FrostRun/): runs static AArch64 Linux programs on libfrostjit.a. It sees only Include/ (every other
# -I is dropped), so it uses the public API alone. `make test-frost-run` runs the JIT fixtures on it.
FROST_RUN_OBJECTS := $(patsubst %.cpp,$(OBJDIR)/%.o,$(sort $(wildcard $(FROST_PREFIX)Tests/FrostRun/*.cpp)))
DEPS += $(FROST_RUN_OBJECTS:.o=.d)
$(FROST_RUN_OBJECTS): private CXXFLAGS := $(filter-out -I%,$(CXXFLAGS)) -I$(FROST_PREFIX)Include
frost-run: $(OBJDIR)/frost-run
$(OBJDIR)/frost-run: $(FROST_RUN_OBJECTS) $(FROST_LIB)
	$(CXX) -pthread $(FROST_RUN_OBJECTS) $(FROST_LIB) -ldl -o $@
test-frost-run: $(OBJDIR)/frost-run
	@bash $(FROST_PREFIX)Scripts/Testing/test_frost_run.sh $(OBJDIR)/frost-run

# Check only the emitters with declared bodies. Link those objects first
# so production binaries and the ordinary archive stay independent of Capstone.
FROST_CHECKED := $(addprefix $(OBJDIR)/checked/,CodeGen/FloatSIMD/SIMD/Dispatch.o CodeGen/Integer/Arithmetic.o \
    CodeGen/FloatSIMD/FloatArithmetic.o CodeGen/Integer/Memory.o)
$(FROST_CHECKED): $(OBJDIR)/checked/%.o: $(FROST_PREFIX)Source/FrostJIT/%.cpp $(JIT_SWITCHES)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -DFROST_CHECK_EFFECTS -c $< -o $@
DEPS += $(FROST_CHECKED:.o=.d)
.PHONY: test-frost-effects
test-frost-effects: $(FROST_RUN_OBJECTS) $(FROST_LIB) $(FROST_CHECKED) \
        $(addprefix $(FROST_PREFIX)Tests/Unit/,jit_mvni_softfloat.elf jit_neon_struct.elf jit_csel.elf jit_scvtf_fp.elf jit_int_fp_conv.elf jit_mulh_shift.elf jit_fcsel.elf)
	$(CXX) -pthread $(FROST_RUN_OBJECTS) $(FROST_CHECKED) $(FROST_LIB) -lcapstone -ldl -o $(OBJDIR)/frost-run-effects
	$(OBJDIR)/frost-run-effects $(FROST_PREFIX)Tests/Unit/jit_csel.elf
	$(OBJDIR)/frost-run-effects $(FROST_PREFIX)Tests/Unit/jit_fcsel.elf
	BIFROST_NO_VEC_CACHE=1 $(OBJDIR)/frost-run-effects $(FROST_PREFIX)Tests/Unit/jit_fcsel.elf
	$(OBJDIR)/frost-run-effects $(FROST_PREFIX)Tests/Unit/jit_scvtf_fp.elf
	BIFROST_NO_VEC_CACHE=1 $(OBJDIR)/frost-run-effects $(FROST_PREFIX)Tests/Unit/jit_scvtf_fp.elf
	$(OBJDIR)/frost-run-effects $(FROST_PREFIX)Tests/Unit/jit_mvni_softfloat.elf
	BIFROST_NO_VEC_CACHE=1 $(OBJDIR)/frost-run-effects $(FROST_PREFIX)Tests/Unit/jit_mvni_softfloat.elf
	$(OBJDIR)/frost-run-effects $(FROST_PREFIX)Tests/Unit/jit_int_fp_conv.elf
	$(OBJDIR)/frost-run-effects $(FROST_PREFIX)Tests/Unit/jit_mulh_shift.elf
	$(OBJDIR)/frost-run-effects $(FROST_PREFIX)Tests/Unit/jit_neon_struct.elf no-fault
	BIFROST_NO_VEC_CACHE=1 BIFROST_JIT_SOFTWARE_GUARD=1 $(OBJDIR)/frost-run-effects $(FROST_PREFIX)Tests/Unit/jit_neon_struct.elf no-fault

# The same check where Capstone's development files are installed, a note where they are not. `check` and Bifrost's
# `verify` run this one. The library is built here first, so the inner make does not build it a second time alongside.
.PHONY: test-frost-effects-if-capstone
test-frost-effects-if-capstone: $(FROST_RUN_OBJECTS) $(FROST_LIB)
	@if printf '#include <capstone/capstone.h>\nint main() { return !cs_version(0, 0); }\n' | \
	    $(CXX) -x c++ - -lcapstone -o /dev/null >/dev/null 2>&1; then \
	    $(MAKE) --no-print-directory test-frost-effects; \
	else echo "test-frost-effects: skipped, Capstone development files not found"; fi

# The guest fixtures (Tests/Unit/jit_*.c), static musl programs: make frost-fixtures MUSL_CC=aarch64-linux-musl-gcc
FROST_FIXTURES := $(patsubst %.c,%.elf,$(sort $(wildcard $(FROST_PREFIX)Tests/Unit/jit_*.c)))
frost-fixtures: $(FROST_FIXTURES)
$(FROST_PREFIX)Tests/Unit/%.elf: $(FROST_PREFIX)Tests/Unit/%.c
	$(MUSL_CC) -static -O2 -o $@ $<

test-native-simd-helpers:
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) $(FROST_PREFIX)Tests/Host/native_simd_helpers.cpp \
	  $(FROST_PREFIX)Source/FrostJIT/CodeGen/Native/NativeSIMD.cpp $(FROST_PREFIX)Source/System/Core/DecodeCache.cpp \
	  $(FROST_PREFIX)Source/Interpreter/Decoder/Decoder.cpp $(FROST_PREFIX)Source/FrostJIT/Backend/CpuFeatures.cpp \
	  -o $(OBJDIR)/native_simd_helpers $(LDFLAGS)
	$(OBJDIR)/native_simd_helpers $(FROST_PREFIX)Tools/CodeGen/native_simd_expected.txt

# FrostInst: the x86-64 instructions that run for common ARM64 code, against the listing in frostinst.txt. After a change that is
# meant to alter it, `make frostinst-update` rewrites the listing (it needs MUSL_CC); commit that with the change.
FROST_INST := $(FROST_PREFIX)Tests/Host/frostinst
FROST_INST_WRAPS := _ZN8arm64emu19make_standalone_jitERNS_6MemoryE _ZN8arm64emu24jit_start_preempt_tickerEv
$(OBJDIR)/frostinst: $(FROST_INST).cpp $(FROST_LIB)
	$(CXX) $(CXXFLAGS) $< $(FROST_LIB) $(FROST_INST_WRAPS:%=-Wl,--wrap=%) $(LDFLAGS) -ldl -o $@
test-frostinst: $(OBJDIR)/frostinst
	@python3 $(FROST_PREFIX)Scripts/Testing/frostinst.py check $< $(FROST_INST).txt
frostinst-update: $(OBJDIR)/frostinst
	@python3 $(FROST_PREFIX)Scripts/Testing/frostinst.py update $< $(FROST_INST).txt $(MUSL_CC)
# The same for any code: make frostinst-show CODE='subs x0, x0, #1; b.ne .-4' GIVEN='x0 = 6' TIER=app
frostinst-show: $(OBJDIR)/frostinst
	@python3 $(FROST_PREFIX)Scripts/Testing/frostinst.py show $< $(MUSL_CC)
# Times its loops beside an older version's: make frostinst-race OLD=commit ROUNDS=9
frostinst-race: $(OBJDIR)/frostinst
	@python3 $(FROST_PREFIX)Scripts/Testing/frostinst.py race $< $(FROST_INST).txt $(OBJDIR)

# ── Generated tables ──────────────────────────────────────────────────────
# The headers are committed, so a plain build never runs these; run the generator target after editing a spec.
# The generators run from this folder, so the paths they write into the headers stay relative to it.
FROST_GEN = cd $(FROST_DIR) && python3

# SIMD data-processing decode table (Include/Generated/SIMDTable.hpp) from Tools/CodeGen/simd_dp.txt.
OPGEN_ARGS := Tools/CodeGen/simd_dp.txt Include/Generated/SIMDTable.hpp
opgen:
	$(FROST_GEN) Tools/CodeGen/opgen.py $(OPGEN_ARGS)
opgen-check:
	$(FROST_GEN) Tools/CodeGen/opgen.py --check $(OPGEN_ARGS)

# SCVTF/UCVTF/FCVTZS/FCVTZU #fbits forms (Include/Generated/FixedPointTable.hpp) from Tools/CodeGen/fp_fixconv.txt,
# used by the interpreter, the IR translator and the block heuristic.
FPFIX_ARGS := Tools/CodeGen/fp_fixconv.txt Include/Generated/FixedPointTable.hpp
opgen-fpfixed:
	$(FROST_GEN) Tools/CodeGen/fpgen.py $(FPFIX_ARGS)
opgen-fpfixed-check:
	$(FROST_GEN) Tools/CodeGen/fpgen.py --check $(FPFIX_ARGS)

# Native SIMD helper encodings: one spec drives FrostJIT's classifier and a generated guest test checked against
# QEMU hashes (nativegen-expect needs qemu-aarch64 and MUSL_CC; commit the refreshed expectations).
NATIVEGEN_ARGS := Tools/CodeGen/native_simd.txt Tools/CodeGen/native_simd_expected.txt \
	Include/Generated/NativeSimdTable.hpp Tests/Unit/jit_native_simd_gen.c
nativegen:
	$(FROST_GEN) Tools/CodeGen/nativegen.py $(NATIVEGEN_ARGS)
nativegen-check:
	$(FROST_GEN) Tools/CodeGen/nativegen.py --check $(NATIVEGEN_ARGS)
nativegen-expect: nativegen
	$(MUSL_CC) -static -O2 -o $(FROST_PREFIX)Tests/Unit/jit_native_simd_gen.elf $(FROST_PREFIX)Tests/Unit/jit_native_simd_gen.c
	qemu-aarch64 $(FROST_PREFIX)Tests/Unit/jit_native_simd_gen.elf gen > $(FROST_PREFIX)Tools/CodeGen/native_simd_expected.txt
	$(FROST_GEN) Tools/CodeGen/nativegen.py $(NATIVEGEN_ARGS)
	$(MUSL_CC) -static -O2 -o $(FROST_PREFIX)Tests/Unit/jit_native_simd_gen.elf $(FROST_PREFIX)Tests/Unit/jit_native_simd_gen.c

frost-generated-check: opgen-check opgen-fpfixed-check nativegen-check
