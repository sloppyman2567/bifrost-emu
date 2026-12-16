#pragma once

#include <cstddef>

// Private versioned ABI for the installed Asgard Python adapter. The
// emulator links the same implementation directly for bare Linux windows.
// Inputs are UTF-8, borrowed for the duration of a call.
extern "C" {

struct BifrostDesktopEntryV1 {
    const char* id;
    const char* name;
    const char* exec;
    const char* icon;
    const char* comment;
    const char* categories;
    const char* android_package;
    const char* android_state;
    int visible;
};

// Return byte length (without NUL), or a negative errno.
int bifrost_desktop_render_v1(const BifrostDesktopEntryV1* entry, char* output, size_t capacity);
// Existing owned Android entries may be updated. Bare Linux entries are
// create-only in a user-owned directory. 1 = present, 0 = conflict/limit.
int bifrost_desktop_publish_v1(const char* applications, const BifrostDesktopEntryV1* entry);

}


// Host-only readiness check before applying a generated SDL ID. It cannot
// create the applications directory or modify any entry.
bool desktop_bare_identity_available(const char* applications, const BifrostDesktopEntryV1* entry);
