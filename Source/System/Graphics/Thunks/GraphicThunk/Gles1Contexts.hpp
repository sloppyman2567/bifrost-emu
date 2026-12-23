// Gles1Contexts.hpp — OpenGL ES 1 contexts for Android apps, on a desktop OpenGL compatibility context.
//
// Host drivers no longer have to offer ES 1 (Mesa can be built without it, and then refuses the context with
// EGL_BAD_ALLOC while its configs still claim it). A compatibility context has the same fixed-function pipeline. The guest's
// libGLESv1_CM (Guest/Android/Adapters/gles1_fixed_function.c) turns ES 1's own commands into desktop ones, so an app that
// asks for ES 1 gets a desktop context on every host, also where the driver has ES 1.
#pragma once
#include <cstdint>
#include <string_view>

namespace arm64emu::gles1 {
constexpr int32_t kClientVersion = 0x3098;  // EGL_CONTEXT_CLIENT_VERSION
// A desktop context for an eglCreateContext call that asks for ES 1 (version 1, or none), with the host's arguments; 0 when
// it asks for another version or the host has no such context.
uint64_t create_context(uint64_t display, uint64_t config, uint64_t share, const int32_t* attributes);
// Whether a desktop command is one libGLESv1_CM uses: outside an ES 1 context it must not reach the driver.
bool fixed_function(std::string_view name);
// Says once that `name` was called without an ES 1 context.
void report_no_context(const char* name);
// What glGetString tells the app in such a context, from the host's own strings. Valid until the thread's next call.
const char* version(const char* host);
const char* extensions(const char* host);
}  // namespace arm64emu::gles1
