// RuntimeSampler.hpp — BIFROST_PROF SIGPROF buckets shared with the emulator's report.
#pragma once
#include <cstdint>
namespace arm64emu {
struct ProfBuckets {
    uint64_t jit, dispatch, translate, interp, other;
};
bool bifrost_prof_enabled();
ProfBuckets bifrost_prof_buckets();
} // namespace arm64emu
