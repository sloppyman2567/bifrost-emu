# Makefile — build and check the CPU core on its own. The rules are in frostjit.mk, which a host (Bifrost) includes
# from its own Makefile instead.
#
#   make                      libfrostjit.a and frost-run
#   make frost-fixtures       the guest fixtures (needs MUSL_CC, an AArch64 musl cross compiler)
#   make check                the include check, the API and helper tests, the generated-table check, the listing of the code the
#                             JIT makes and the fixtures on frost-run with the JIT and the interpreter, and the check of what
#                             each emitter writes where Capstone is installed
#   make frostinst-update     a new listing after a change to the code the JIT makes (needs MUSL_CC)
#   make frostinst-show       the x86 code of any ARM64 code: CODE='add x0, x1, #16' (needs MUSL_CC)
#   make frostinst-race       the time of the listing's loops, beside an older version's (OLD=commit)

BUILD_PROFILE ?= release
BUILD_DIR ?= build/$(BUILD_PROFILE)
OBJDIR := $(BUILD_DIR)
MUSL_CC ?= aarch64-linux-musl-gcc
FROST_DIR := .

ifeq ($(BUILD_PROFILE),debug)
CXXFLAGS ?= -O0 -g -std=c++20 -pthread -Wall -Wextra -fsanitize=address,undefined $(FROST_INCLUDES) -MMD -MP
LDFLAGS ?= -pthread -fsanitize=address,undefined
endif
CXXFLAGS ?= -O3 -std=c++20 -pthread -Wall -Wextra $(FROST_INCLUDES) -MMD -MP
LDFLAGS ?= -pthread

.PHONY: all check clean FORCE
all: frostlib frost-run

include frostjit.mk

check: core-include-check test-frost-cpu test-native-simd-helpers test-frostinst frost-generated-check test-frost-run test-frost-effects-if-capstone

$(OBJDIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -rf -- build

FORCE:

-include $(DEPS)
