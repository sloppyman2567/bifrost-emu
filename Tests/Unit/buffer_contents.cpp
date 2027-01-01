// buffer_contents.cpp — ByteRanges against a plain row of flags, and which OpenGL commands count as writing a buffer (BufferContents.hpp).
#include "System/Graphics/Thunks/GraphicThunk/BufferContents.hpp"
#include <cstdio>
#include <random>
#include <vector>
using namespace arm64emu;

static int failures;
#define CHECK(condition) do { if (!(condition)) { printf("FAIL line %d: %s\n", __LINE__, #condition); ++failures; } } while (0)

int main() {
    constexpr uint64_t size = 64;
    for (unsigned seed = 0; seed < 2000 && !failures; ++seed) {
        std::mt19937 random(seed);
        ByteRanges ranges;
        std::vector<bool> flags(size);
        for (int step = 0; step < 60; ++step) {
            const uint64_t start = random() % size, end = start + random() % (size - start + 1);
            if (random() % 2) { ranges.add(start, end); for (uint64_t i = start; i < end; ++i) flags[i] = true; }
            else { ranges.remove(start, end); for (uint64_t i = start; i < end; ++i) flags[i] = false; }
            const uint64_t from = random() % size, to = from + random() % (size - from + 1);
            std::vector<bool> missing(size);
            uint64_t last = from;
            ranges.gaps(from, to, [&](uint64_t a, uint64_t b) {
                CHECK(a < b && a >= last && b <= to);
                last = b;
                for (uint64_t i = a; i < b; ++i) missing[i] = true;
            });
            for (uint64_t i = from; i < to; ++i) CHECK(missing[i] == !flags[i]);
        }
    }
    CHECK(buffer_effect("glBindBuffer") == BufferEffect::Bind && !gpu_only_reads(0x90D2) && !gpu_only_reads(0x8C8E) && gpu_only_reads(0x8892));
    CHECK(buffer_effect("glBindBufferRangeEXT") == BufferEffect::Attach && buffer_effect("glTexBufferRangeOES") == BufferEffect::Attach);
    CHECK(buffer_effect("glTransformFeedbackBufferBase") == BufferEffect::Attach);
    CHECK(buffer_effect("glBufferStorageEXT") == BufferEffect::Data && buffer_effect("glCopyBufferSubData") == BufferEffect::Copy);
    for (const char* name : {"glCopyNamedBufferSubData", "glNamedBufferSubData", "glClearBufferSubData", "glClearNamedBufferData", "glBindBuffersRange",
                             "glMultiTexBufferEXT", "glGetQueryBufferObjectiv", "glMakeBufferResidentNV", "glBufferStorageMemEXT", "glMapNamedBufferRange"})
        CHECK(buffer_effect(name) == BufferEffect::Unknown);
    for (const char* name : {"glClearBufferfv", "glDrawBuffers", "glGetBufferSubData", "glGetNamedBufferParameteriv", "glNamedFramebufferDrawBuffer",
                             "glBindVertexBuffer", "glBindFramebuffer", "glDrawArrays", "eglSwapBuffers"})
        CHECK(buffer_effect(name) == BufferEffect::None);
    printf(failures ? "buffer_contents: FAILED\n" : "buffer_contents: ALL PASS\n");
    return failures != 0;
}
