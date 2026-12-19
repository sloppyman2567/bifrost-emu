// The host function a guest call is running on this thread, for the host-fault report (FaultHandler.cpp prints it as
// `thunk=<name>`). A host crash in a driver or libc called on the guest's behalf otherwise names only a libc PC, and
// finding the GL call took a core dump. Bifrost's graphics and audio thunk dispatchers set it. The pointer is the
// function's name (a literal in a generated table, else a registered entry's, which outlives dispatch); the fault handler
// only reads it, so nothing here allocates.
#pragma once

namespace arm64emu::host_call {

inline thread_local const char* in_flight = nullptr;

// Nests: a host call may run guest code (a callback) that makes another host call.
struct Scope {
    const char* previous;
    explicit Scope(const char* name) : previous(in_flight) { in_flight = name; }
    ~Scope() { in_flight = previous; }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};

}  // namespace arm64emu::host_call
