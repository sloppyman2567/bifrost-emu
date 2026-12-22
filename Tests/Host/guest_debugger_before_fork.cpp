// A guest fork must survive a debugger service that cannot start (System/Core/GuestDebugger.cpp).
// before_fork() creates the service thread; when thread creation is refused, the error used to
// escape past the fork, reach std::unexpected and abort the emulator. RLIMIT_NPROC=0 makes
// pthread_create fail for real, so the guard is exercised with no test hook in the emulator.
// The second part forks from several threads at once, which must start one service, not one each.
#include "System/Core/Emulator.hpp"
#include <sys/resource.h>
#include <atomic>
#include <cstdio>
#include <system_error>
#include <thread>
#include <vector>
using namespace arm64emu;

int main() {
    Emulator emu;
    GuestDebugger& debugger = emu.debugger();
    // This test never calls fork(), so it hands back what a refused one does: no child to register, only the lock to release.
    CPU forking;
    constexpr int kNoChild = -1;

    rlimit original{};
    if (getrlimit(RLIMIT_NPROC, &original) != 0) { std::perror("getrlimit"); return 1; }
    rlimit none = original;
    none.rlim_cur = 0;
    if (setrlimit(RLIMIT_NPROC, &none) != 0) { std::perror("setrlimit"); return 1; }

    // Prove the premise: if this host does not refuse threads for RLIMIT_NPROC, the test would
    // pass without exercising anything.
    bool refused = false;
    try {
        std::thread probe([] {});
        probe.join();
    } catch (const std::system_error&) {
        refused = true;
    }
    if (!refused) {
        setrlimit(RLIMIT_NPROC, &original);
        std::printf("SKIP: this host does not refuse a thread for RLIMIT_NPROC=0\n");
        return 77;
    }

    // The contract: nothing escapes and the caller goes on to fork.
    debugger.before_fork();
    setrlimit(RLIMIT_NPROC, &original);
    debugger.fork_return(kNoChild, forking);  // unlock for the next fork

    // With the limit lifted the same path has to work, so the failure must not have left the
    // service or the fork lock wedged.
    debugger.before_fork();
    debugger.fork_return(kNoChild, forking);

    // Several threads of one process can fork at once: Bionic's and musl's vfork() skip the
    // atfork lock that serializes libc fork(), and libcore's Runtime.exec uses vfork. Only a
    // process's first fork starts the service, so each round takes a fresh debugger and releases
    // its callers together. Two callers that both started a service thread aborted Solar Smash.
    constexpr int kRounds = 50, kCallers = 8;
    for (int round = 0; round < kRounds; ++round) {
        GuestDebugger fresh(emu);
        std::atomic<int> ready{0};
        std::atomic<bool> go{false};
        std::vector<std::thread> callers;
        for (int i = 0; i < kCallers; ++i)
            callers.emplace_back([&] {
                ready.fetch_add(1);
                while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
                fresh.before_fork();
                fresh.fork_return(kNoChild, forking);
            });
        while (ready.load() < kCallers) std::this_thread::yield();
        go.store(true, std::memory_order_release);
        for (auto& caller : callers) caller.join();
    }

    std::printf("guest_debugger_before_fork: PASS\n");
    return 0;
}
