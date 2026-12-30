# Embedding the CPU core

Use `libfrostjit.a` to run AArch64 user code on an x86-64 Linux host, through `frost::CPU`
(`Include/FrostJIT/FrostCPU.hpp`) or its C API (`Include/FrostJIT/frost_cpu.h`). Your program
loads the guest bytes, maps memory and handles traps. You choose the calling
convention and services. The library has no guest loader, Linux syscall layer,
Android runtime or graphics and audio dependencies. A guest kernel would also
need privileged instructions, devices and an MMU, which this API doesn't provide.

Run `make` in this folder to build `build/release/libfrostjit.a` (a host that includes
`frostjit.mk`, like Bifrost, builds it with `make lib-frost`). Copy `libfrostjit.a` and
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
guest memory faults and to end a loop when you call `stop()`. If your host needs to own those handlers, set
`BIFROST_JIT_SOFTWARE_GUARD=1` before the first CPU is created. This selects
explicit memory checks and a check on every pass of a loop. See the [JIT guide](JIT.md#standalone-cpu-library)
for event and instruction budget details. Run `make test-frost-cpu` to test both
chain layouts.

The library has its own version, separate from its hosts': `FROST_VERSION_STRING` in
`frost_cpu.h` is the one you built against, and `frost_cpu_version()` returns the one you
linked.

`frost_cpu_features()` in `frost_cpu.h` says which optional Arm features the linked library
runs, such as AES, SHA3 or half precision, as `FROST_FEAT_*` bits. Tell your guest programs
about as many as you like, in the way their system does it. For Linux programs,
`frost::linux_hwcap()` is a ready `AT_HWCAP` value with a smaller set, which matches the ID
registers a program can read. It has AES, PMULL, SHA1 and SHA2 only on a host with instructions
for them. `Tests/FrostRun/` is a small example: it runs static
Linux programs on this API alone, with threads, futexes and anonymous memory.

The guest's counter, `cntvct_el0`, is the host's `CLOCK_MONOTONIC` in nanoseconds, and
`cntfrq_el0` reads 1000000000. If your host also gives programs a clock or a timebase,
make it agree with these.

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

### Forking

A child of `fork()` has only the thread that forked. If another thread was translating or
running guest code at that moment, the child would wait forever for a lock nobody can
release. Three calls prevent that:

```cpp
if (!cpu.before_fork()) return -1;   // busy for 3 seconds, nothing is held
const pid_t pid = fork();
if (pid == 0) cpu.after_fork_child();
else cpu.after_fork_parent();        // also when fork() failed
```

- Call them on the thread that forks, while it isn't inside `run()` itself. A supervisor call
  is a good moment. Other vCPUs can keep running.
- One vCPU per address space is enough. If you have several address spaces, do it for each.
  Between the calls, use nothing else of that address space on this thread.
- The child keeps the guest memory and the translations, so it starts warm. Memory from `map`
  is its own copy, memory from `map_shared` stays shared with the parent.
- The threads that ran the other vCPUs don't exist in the child. Destroy those handles there,
  or give them a whole new state with `set_state` before you run them.
- You don't need any of this if the child only calls `exec`.

In C, use `frost_cpu_before_fork`, `frost_cpu_after_fork_parent` and `frost_cpu_after_fork_child`.

### Zero-copy host memory

- `map(addr, size)` creates zeroed anonymous pages. Both mapping functions
  require a vacant range and a 4 KiB aligned guest address. Size rounds up to
  whole pages. Use `protect` to change permissions or `unmap` before reusing a range.
- `cpu.map_shared(addr, size, fd, offset, frost::ReadWrite)` maps a regular
  file or Linux memfd with shared writes. The offset must be 4 KiB aligned.
  The range may end in the file's last, partly filled page, but not after it.
  Bytes past the end of the file read as zeros there, and writes to them do not
  reach the file. A host mapping of the same bytes with `MAP_SHARED` sees the
  guest's writes directly. You can close the original fd after success.
- Keep the file at least as long as its mapping. If it does get shorter, guest accesses
  to the lost pages stop with `MemoryFault`, and `read` and `write` return false. A failed
  `write` may have stored the bytes before the lost page. This needs FrostJIT's own signal
  handlers: with `BIFROST_JIT_SOFTWARE_GUARD=1` the host gets the `SIGBUS` instead.
- `host_read_ptr(addr, len)` and `host_write_ptr(addr, len)` borrow pointers
  into either kind of memory. They return null for empty, inaccessible or
  partly unmapped ranges. Synchronize access and discard pointers when the
  range is protected or unmapped, or the last sibling is destroyed. Using one on a page
  the file has lost raises `SIGBUS` in the host.
- After editing code through a pointer or the backing file, call
  `cpu.invalidate(addr, len)` before resuming. This covers executable aliases
  in that address space. Repeat for other independent address spaces using the
  same backing. `cpu.write` does this automatically.

The matching C functions are `frost_cpu_map_shared`, `frost_cpu_host_read_ptr`,
`frost_cpu_host_write_ptr` and `frost_cpu_invalidate`.
