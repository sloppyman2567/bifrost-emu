// A guest fork must survive a debugger service that cannot start (System/Core/GuestDebugger.cpp).
// before_fork() creates the service thread; when thread creation is refused, the error used to
// escape past the fork, reach std::unexpected and abort the emulator. RLIMIT_NPROC=0 makes
// pthread_create fail for real, so the guard is exercised with no test hook in the emulator.
#include "System/Core/Emulator.hpp"
#include <sys/resource.h>
#include <cstdio>
#include <system_error>
#include <thread>
using namespace arm64emu;

int main() {
    Emulator emu;
    GuestDebugger& debugger = emu.debugger();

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
    debugger.fork_return(false); // parent side: unlock for the next fork

    // With the limit lifted the same path has to work, so the failure must not have left the
    // service or the fork lock wedged.
    debugger.before_fork();
    debugger.fork_return(false);

    std::printf("guest_debugger_before_fork: PASS\n");
    return 0;
}
