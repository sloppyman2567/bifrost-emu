// RootfsSetup.hpp — `bifrost-emu --setup-rootfs` builds and installs the guest rootfs, `--binfmt` registers the emulator with Linux.
#pragma once
#include <string>
#include <vector>

namespace arm64emu {

class Emulator;

// Installer script next to the executable (a checkout or build tree) or in an installed package's
// <prefix>/share/bifrost/setup, or "" when there is none. `exe_dir` is the executable's directory.
std::string find_rootfs_installer(const std::string& exe_dir);

// Runs Scripts/Setup/install-rootfs.sh with `args` (--system, --prefix DIR, --full,
// --no-fetch, --uninstall, ...) and returns its exit status, or 127 when the installer
// is not available. The script does the work; this only locates it.
int run_rootfs_setup(const std::vector<std::string>& args);

// `--binfmt on|off|status`: whether Linux starts ARM64 programs with this emulator by itself. Runs Scripts/Setup/binfmt.sh.
int run_binfmt_setup(const std::vector<std::string>& args);

// `--setup-rootfs --for PROGRAM [--profile NAME]`: adds the libraries PROGRAM needs and the rootfs in use lacks. `args` are the
// ones after --setup-rootfs. Uses BIFROST_ROOTFS_PROFILE, so call it once the config is applied.
int setup_rootfs_for_program(const std::vector<std::string>& args, Emulator& emu);

// After `program` ended with ld.so's status for a missing library: names all that are missing and the command that adds them.
void report_missing_libraries(const std::string& program, Emulator& emu);

}  // namespace arm64emu
