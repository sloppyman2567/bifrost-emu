// RootfsSetup.cpp — locate and run the rootfs installer for `--setup-rootfs`.
#include "System/Loader/RootfsSetup.hpp"
#include "System/Core/Emulator.hpp"
#include "System/Loader/LibrarySearch.hpp"
#include "System/Loader/RootfsDiscovery.hpp"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <sys/wait.h>
#include <unistd.h>

namespace arm64emu {

static const char* const kPackagedTree = "/share/bifrost/setup";

static std::string find_setup_script(const std::string& exe_dir, const std::string& name) {
    // <checkout>/bifrost-emu, or <checkout>/build/<config>/bifrost-emu.
    for (const char* up : {"", "/..", "/../.."}) {
        const std::string script = exe_dir + up + "/Scripts/Setup/" + name;
        if (::access(script.c_str(), R_OK) == 0) return script;
    }
    // An installed package keeps the scripts in <prefix>/share/bifrost/setup.
    const std::string packaged = exe_dir + "/.." + kPackagedTree + "/Scripts/Setup/" + name;
    if (::access(packaged.c_str(), R_OK) == 0) return packaged;
    return {};
}
std::string find_rootfs_installer(const std::string& exe_dir) { return find_setup_script(exe_dir, "install-rootfs.sh"); }

// Runs argv[0] (found on PATH) and returns its exit status, 127 if it cannot start.
static int run_command(const std::vector<std::string>& args) {
    std::vector<char*> argv;
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    fflush(nullptr);
    const pid_t pid = ::fork();
    if (pid < 0) {
        fprintf(stderr, "bifrost-emu: fork failed: %s\n", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        ::execvp(argv[0], argv.data());
        fprintf(stderr, "bifrost-emu: cannot run %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return 1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static std::string own_executable() {
    char buf[4096];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    return n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string();
}

int run_binfmt_setup(const std::vector<std::string>& args) {
    const std::string exe = own_executable();
    const std::string script = find_setup_script(exe.substr(0, exe.rfind('/')), "binfmt.sh");
    if (script.empty()) {
        fprintf(stderr, "bifrost-emu: --binfmt needs Scripts/Setup/binfmt.sh of a checkout or an installed package\n");
        return 127;
    }
    return run_command({"bash", script, args.empty() ? "status" : args[0], exe});
}

int run_rootfs_setup(const std::vector<std::string>& args) {
    const std::string exe = own_executable();
    const size_t slash = exe.rfind('/');
    const std::string exe_dir = slash == std::string::npos ? std::string() : exe.substr(0, slash);
    std::string script = find_rootfs_installer(exe_dir);
    if (script.empty()) {
        fprintf(stderr,
                "bifrost-emu: --setup-rootfs needs the Scripts/Setup/install-rootfs.sh of a bifrost-emu checkout,\n"
                "  or an installed package; neither was found next to %s. Run that script from the checkout instead.\n",
                exe_dir.empty() ? "the executable" : exe_dir.c_str());
        return 127;
    }
    // The scripts download and build next to themselves, so a packaged (read-only) copy runs from a
    // per-user cache. Copying again on each run keeps the scripts current (-f: the last copy can be read-only too);
    // downloaded toolchains stay.
    const size_t packaged_at = script.find(kPackagedTree);
    if (packaged_at != std::string::npos) {
        const char* cache_home = getenv("XDG_CACHE_HOME");
        const char* home = getenv("HOME");
        std::string cache = cache_home && cache_home[0] == '/' ? cache_home
                          : home && home[0] == '/'             ? std::string(home) + "/.cache" : std::string();
        if (cache.empty()) {
            fprintf(stderr, "bifrost-emu: --setup-rootfs: HOME is not set, no place for the setup cache\n");
            return 1;
        }
        const std::string tree = script.substr(0, script.size() - strlen("/Scripts/Setup/install-rootfs.sh"));
        const std::string work = cache + "/bifrost/setup";
        if (run_command({"mkdir", "-p", work}) != 0 || run_command({"cp", "-af", tree + "/.", work + "/"}) != 0) {
            fprintf(stderr, "bifrost-emu: --setup-rootfs: cannot prepare %s\n", work.c_str());
            return 1;
        }
        script = work + "/Scripts/Setup/install-rootfs.sh";
    }
    std::vector<std::string> command{"bash", script};
    command.insert(command.end(), args.begin(), args.end());
    return run_command(command);
}

static MissingLibraries missing_for(const std::string& program, Emulator& emu) {
    return find_missing_libraries(program, [&](const std::string& name) { return emu.host_backs_library(name); });
}

static void print_names(const std::vector<std::string>& names) {
    for (const std::string& name : names) fprintf(stderr, "  %s\n", name.c_str());
}

// `program` as a word of a shell command.
static std::string shell_word(const std::string& program) {
    if (program.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789./_-+") == std::string::npos) return program;
    std::string quoted = "'";
    for (const char c : program) quoted += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return quoted + "'";
}

int setup_rootfs_for_program(const std::vector<std::string>& args, Emulator& emu) {
    std::string program;
    for (size_t i = 0; i < args.size(); ++i) {
        const bool value = i + 1 < args.size() && !args[i + 1].empty();
        if (args[i] == "--for" && value && program.empty()) program = args[++i];
        else if (args[i] == "--profile" && value && valid_rootfs_profile_name(args[i + 1]))
            setenv("BIFROST_ROOTFS_PROFILE", args[++i].c_str(), 1);
        else {
            fprintf(stderr, "bifrost-emu: use --setup-rootfs --for PROGRAM [--profile NAME]\n");
            return 2;
        }
    }
    if (const char* root = getenv("BIFROST_ROOT"); root && *root) {
        fprintf(stderr, "bifrost-emu: --for doesn't change the root you chose yourself (%s); add the libraries there.\n", root);
        return 2;
    }
    if (::access(program.c_str(), R_OK) != 0) {
        fprintf(stderr, "bifrost-emu: cannot open '%s': %s\n", program.c_str(), strerror(errno));
        return 2;
    }
    const MissingLibraries missing = missing_for(program, emu);
    if (!missing.dynamic) {
        fprintf(stderr, "bifrost-emu: '%s' is not an AArch64 program that loads libraries. If it's a script, name the program it starts.\n",
                program.c_str());
        return 2;
    }
    const std::string rootfs = find_default_rootfs();
    if (missing.musl && !missing.names.empty() && !rootfs.empty()) {
        fprintf(stderr, "bifrost-emu: '%s' uses musl, and the libraries this command can add are for glibc. It needs:\n", program.c_str());
        print_names(missing.names);
        return 1;
    }
    if (missing.names.empty() && !rootfs.empty()) {
        printf("Every library '%s' starts with is there already.\n", program.c_str());
        return 0;
    }
    std::vector<std::string> command;
    if (!rootfs.empty()) command = {"--into", rootfs};
    else if (const std::string profile = requested_rootfs_profile(); !profile.empty()) command = {"--profile", profile};
    if (!missing.musl)
        for (const std::string& name : missing.names) command.insert(command.end(), {"--library", name});
    const int status = run_rootfs_setup(command);
    if (status != 0) return status;
    // The new libraries can need more. A rootfs that was only just installed is looked up in the next run.
    if (!rootfs.empty()) {
        const MissingLibraries left = missing_for(program, emu);
        if (!left.names.empty()) {
            fprintf(stderr, "Still missing:\n");
            print_names(left.names);
            return 1;
        }
    }
    // It can still fail for another reason, so this promises nothing.
    const std::string profile = requested_rootfs_profile();
    printf("Try starting it again:\n  bifrost-emu %s%s\n", profile.empty() ? "" : ("--rootfs-profile " + profile + " ").c_str(),
           shell_word(program).c_str());
    return 0;
}

void report_missing_libraries(const std::string& program, Emulator& emu) {
    const MissingLibraries missing = missing_for(program, emu);
    if (missing.names.empty()) return;
    fprintf(stderr, "\nbifrost-emu: these libraries are missing:\n");
    print_names(missing.names);
    const char* root = getenv("BIFROST_ROOT");
    if (root && *root) {
        fprintf(stderr, "Add their AArch64 versions to %s.\n", root);
    } else if (missing.musl) {
        fprintf(stderr, "The program uses musl. Put musl's AArch64 versions in a folder and name it in LD_LIBRARY_PATH.\n");
    } else {
        const std::string profile = requested_rootfs_profile();
        fprintf(stderr, "To add them, run:\n  bifrost-emu --setup-rootfs %s--for %s\n",
                profile.empty() ? "" : ("--profile " + profile + " ").c_str(), shell_word(program).c_str());
    }
}

}  // namespace arm64emu
