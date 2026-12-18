# Embedding Bifrost

Bifrost can run inside another program through a C API, and exposes an
Android native-bridge adapter built on that API.

## C API (libbifrost)

bifrost-emu exposes a stable C API (`Source/System/API/Bifrost.h`) for embedding the
emulator in host programs. Build it with `make lib` (produces
`libbifrost.a`; `Source/Main.cpp` is excluded — link your own driver).
Link with the `LDFLAGS=` line recorded in that build's
`build/<config>/.build-config`. Media-enabled builds (`USE_MEDIA=1`) need
FFmpeg's libraries, and SDL/GL builds need theirs:

```c
#include "Bifrost.h"

bifrost_emu_t* emu = bifrost_create();
bifrost_load_elf(emu, "hello.elf", argc, argv);
int exit_code = bifrost_run(emu);   // JIT is on by default
bifrost_destroy(emu);
```

Key features:

- **JIT default-on.** `bifrost_run` enables the frostJIT automatically;
  call `bifrost_set_jit(emu, 0)` to force the interpreter, or
  `bifrost_set_jit_verify(emu, 1)` (before run) for JIT-vs-interpreter
  divergence checking.
- **Register/FP/flag/memory access** — `bifrost_get/set_reg`,
  `bifrost_get/set_fp_reg_*`, `bifrost_get/set_pstate`, flags,
  `bifrost_read/write_mem`, SP/PC getters and setters.
- **Step-loop debugging** — `bifrost_step`/`bifrost_step_n` plus real
  breakpoints: `bifrost_set_breakpoint(emu, addr)` makes the next
  `bifrost_step` stop *before* executing that instruction and return 1.
  (`bifrost_run` ignores breakpoints and runs to completion.)
- **Guest function calls** — `bifrost_call(emu, fn, iargs, n, fargs, n)`
  invokes any guest function with up to 8 integer + 8 FP arguments,
  saving/restoring all CPU state around the call and returning x0.
  `bifrost_call_f` returns the FP (d0) result instead — use it for
  functions returning `double`/`float`.
- **Symbol lookup** — `bifrost_lookup_symbol(emu, "name")` resolves a
  symbol across loaded dynamic objects and thunk-registered libraries.
- **Syscall hook** — `bifrost_set_svc_hook(emu, fn, userdata)` installs
  a callback invoked for every guest syscall before emulator dispatch;
  return 1 and set `*result` to handle the syscall yourself (or 0 to
  pass it through). Note: the internal thunk fast path (syscall
  `0x1000`) bypasses the hook.
- **Guest dlopen/dlsym/dlclose** — `bifrost_dlopen(emu, path, flags)`
  loads a guest shared object and returns its base address as an opaque
  handle (re-load bumps the refcount), `bifrost_dlsym(emu, handle, name)`
  resolves a guest symbol (0 on miss), `bifrost_dlclose(emu, handle)`
  unloads it (0 success / -1 error). Foundation for the native bridge
  adapter below.

The full API reference and semantics live in `Source/System/API/Bifrost.h`. A
host-side test (`Tests/Unit/test_capi.c`, built via `make test-capi`, wired
into `make check-all`) covers the API with 57 checks.

## Standalone CPU library (libfrostjit)

Use this library to run AArch64 user code on an x86-64 Linux host. Your program
loads the guest bytes, maps memory and handles traps. You choose the calling
convention and services. The library has no guest loader, Linux syscall layer,
Android runtime or graphics and audio dependencies. A guest kernel would also
need privileged instructions, devices and an MMU, which this API doesn't provide.

Build with `make -j8 lib-frost`. For a minimal build add
`USE_SDL2=0 USE_THUNK_GL=0 USE_MEDIA=0`. Copy `libfrostjit.a` and
`Include/FrostJIT/` together. Compile C callers with the C header
`FrostJIT/frost_cpu.h` and link their objects with the C++ linker.
For a C++ caller, use `c++ -std=c++20 -IInclude host.cpp libfrostjit.a -pthread -ldl -o host`.

This example defines service 0xcafe to increment x0. The guest resumes after
the SVC and halts with a second immediate.

```cpp
#include <FrostJIT/FrostCPU.hpp>

int main() {
    frost::CPU cpu;
    const uint32_t code[] = {0xd4195fc1, 0xd45e01a0};  // svc #0xcafe; hlt #0xf00d
    if (!cpu.map(0, 4096) || !cpu.write(0, code, sizeof(code)) ||
        !cpu.protect(0, 4096, frost::ReadExec)) return 1;
    cpu.set_pc(0);
    cpu.set_x(0, 41);
    if (cpu.run() != frost::ExitReason::SupervisorCall ||
        cpu.trap_immediate() != 0xcafe) return 2;
    cpu.set_x(0, cpu.get_x(0) + 1);
    if (cpu.run() != frost::ExitReason::Halt ||
        cpu.trap_immediate() != 0xf00d || cpu.get_x(0) != 42) return 3;
    return 0;
}
```

For compiled functions, map a writable stack and set SP before entry. To catch
a return, point x30 at a mapped HLT instruction. Use `get_state` and `set_state`
to switch register contexts, including the guest thread pointers. Restoring
registers leaves the guest mappings intact.

FrostJIT normally installs process-wide SIGSEGV and SIGBUS handlers to recover
guest memory faults. If your host needs to own those handlers, set
`BIFROST_JIT_SOFTWARE_GUARD=1` before the first CPU is created. This selects
explicit memory checks. See the [JIT guide](JIT.md#standalone-cpu-library)
for event and instruction budget details. Run `make test-frost-cpu` to test both
chain layouts.

The library has its own version, separate from Bifrost's: `FROST_VERSION_STRING` in
`frost_cpu.h` is the one you built against, and `frost_cpu_version()` returns the one you
linked.

To run Linux programs on it, report `frost::kLinuxHwcap` as `AT_HWCAP`. It lists the
optional instructions the CPU runs. `Tests/FrostRun/` is a small example: it runs static
Linux programs on this API alone, with threads, futexes and anonymous memory.

### Sharing memory between vCPUs

A new `frost::CPU` starts with a private address space. Call `create_vcpu()` on it
to create a sibling with fresh registers and the same memory and translations.
The C equivalent is `frost_cpu_create_vcpu(cpu)`. Each handle has its own PC,
thread pointers, exit reason and stop request. You can destroy the handles in
any order once their own execution has ended.

This example runs the same code on two host threads. The guest loads x0 from
the shared page at x1, then adds its own x2 and calls the host.

```cpp
#include <FrostJIT/FrostCPU.hpp>
#include <thread>

int main() {
    frost::CPU first;
    const uint32_t code[] = {0xf9400020, 0x8b020000, 0xd4000001};
    const uint64_t value = 40;
    if (!first.map(0x10000, 4096) || !first.write(0x10000, code, sizeof(code)) ||
        !first.protect(0x10000, 4096, frost::ReadExec) ||
        !first.map(0x20000, 4096) || !first.write(0x20000, &value, sizeof(value))) return 1;
    auto second = first.create_vcpu();
    if (!second) return 2;
    auto run = [](frost::CPU& cpu, unsigned id) {
        cpu.set_pc(0x10000);
        cpu.set_x(1, 0x20000);
        cpu.set_x(2, id);
        cpu.run();
    };
    std::thread worker([&] { run(*second, 2); });
    run(first, 1);
    worker.join();
    return first.exit_reason() == frost::ExitReason::SupervisorCall &&
           second->exit_reason() == frost::ExitReason::SupervisorCall &&
           first.get_x(0) == 41 && second->get_x(0) == 42 ? 0 : 3;
}
```

Give each vCPU its own stack for code that uses SP. Run a given handle on one
thread at a time. Only `stop()` may be called concurrently on that handle.
Stop all siblings and wait for their runs to return before adding vCPUs or
changing memory from the host. While execution is active, `create_vcpu()`
returns null and `map`, `map_shared`, `protect`, `unmap` and `write` return false.
Guest threads can still access shared data concurrently using guest synchronization.

### Zero-copy host memory

- `map(addr, size)` creates zeroed anonymous pages. Both mapping functions
  require a vacant range and a 4 KiB aligned guest address. Size rounds up to
  whole pages. Use `protect` to change permissions or `unmap` before reusing a range.
- `cpu.map_shared(addr, size, fd, offset, frost::ReadWrite)` maps a regular
  file or Linux memfd with shared writes. The offset must be 4 KiB aligned.
  Size the file to cover the rounded range before mapping. A host mapping of
  the same bytes with `MAP_SHARED` sees the guest's writes directly. You can
  close the original fd after success. Never truncate the backing while mapped.
- `host_read_ptr(addr, len)` and `host_write_ptr(addr, len)` borrow pointers
  into either kind of memory. They return null for empty, inaccessible or
  partly unmapped ranges. Synchronize access and discard pointers when the
  range is protected or unmapped, or the last sibling is destroyed.
- After editing code through a pointer or the backing file, call
  `cpu.invalidate(addr, len)` before resuming. This covers executable aliases
  in that address space. Repeat for other independent address spaces using the
  same backing. `cpu.write` does this automatically.

The matching C functions are `frost_cpu_map_shared`, `frost_cpu_host_read_ptr`,
`frost_cpu_host_write_ptr` and `frost_cpu_invalidate`.

## Android native bridge adapter

bifrost exposes an Android native-bridge integration adapter. Its host
API tests do not demonstrate an actual ART runtime or a drop-in Android
translation environment. `Source/System/API/NativeBridge.h` is a clean-room ABI mirror of Android's
`NativeBridgeCallbacks`; `Source/System/API/NativeBridge.cpp` fills the table over
the C API:

```c
#include "NativeBridge.h"
bifrost_emu_t* emu = bifrost_create();
bifrost_load_elf(emu, "system_lib.elf", argc, argv);
bifrost_nb_init(emu);                     // fills NativeBridgeItf
void* lib = NativeBridgeItf.loadLibrary("game_native.so", 0);
// ART: NativeBridgeGetTrampoline(lib, "Java_com_example_Native_foo", "JID", 3)
long (*foo)(void*, void*, long, double) =
    (long(*)(void*, void*, long, double))
    NativeBridgeItf.getTrampoline(lib, "Java_com_example_Native_foo", "JID", 3);
long r = foo(NULL, NULL, 42, 2.5);        // borrows the CPU, calls into guest
bifrost_nb_shutdown();
```

The thin adapter scope: `loadLibrary`/`isSupported`/`getError`/
`getSignalHandler` + borrow-CPU trampolines for scalar shorty
signatures (JNIEnv/jobject prefix, x/d-reg split per AAPCS, libffi
closures, `bifrost_call`/`bifrost_call_f` drive). No namespaces, no
CriticalNative, no borrowed method pointers — `version = 4` claims the
pre-Q ABI so ART uses the legacy `getTrampoline` path. Host test
`Tests/Unit/test_nb.c` (61 checks, `make test-nb`, wired into `check-all`).

This adapter is a separate integration interface, not the Asgard Android
runtime described in [the Android runtime guide](Android/ANDROID_RUNTIME.md).
