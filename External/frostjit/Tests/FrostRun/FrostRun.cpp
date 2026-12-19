// FrostRun.cpp — frost-run: runs a static AArch64 Linux program on the CPU core alone (libfrostjit.a and the
// public FrostJIT/FrostCPU.hpp API), with the JIT or, with --no-jit, the reference interpreter.
#include "GuestProcess.hpp"
#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

int main(int argc, char** argv) {
    bool use_jit = true;
    int first = 1;
    for (; first < argc && argv[first][0] == '-'; ++first) {
        if (!std::strcmp(argv[first], "--no-jit")) use_jit = false;
        else if (!std::strcmp(argv[first], "--")) { ++first; break; }
        else { first = argc; break; }
    }
    if (first >= argc) {
        std::fprintf(stderr, "usage: frost-run [--no-jit] PROGRAM [ARGS...]\n");
        return 2;
    }
    const std::vector<std::string> guest_argv(argv + first, argv + argc);
    std::vector<std::string> guest_envp;
    for (char** e = environ; *e; ++e) guest_envp.emplace_back(*e);

    frost::CPU cpu;  // lives until the process exits (run_process never returns)
    frost_run::AddressMap map;
    frost_run::Image image;
    std::string error;
    uint64_t sp = 0;
    if (frost_run::load_image(cpu, map, guest_argv[0], image, error))
        sp = frost_run::build_stack(cpu, map, image, guest_argv, guest_envp, error);
    if (!sp) {
        std::fprintf(stderr, "frost-run: %s: %s\n", guest_argv[0].c_str(), error.c_str());
        return frost_run::kUnsupportedExit;
    }
    cpu.set_pc(image.entry);
    cpu.set_sp(sp);
    frost_run::run_process(cpu, std::move(map), image, use_jit);
}
