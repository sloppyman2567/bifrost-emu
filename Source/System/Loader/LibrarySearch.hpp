// LibrarySearch.hpp — where a guest ld.so looks for libraries, and which of a program's libraries it would not find.
#pragma once
#include <functional>
#include <string>
#include <vector>

namespace arm64emu {

// LD_LIBRARY_PATH, the default directories and the rootfs's /etc/ld.so.conf, as guest paths.
std::vector<std::string> guest_library_dirs();

// Is there an AArch64 ELF at this guest path? Opened as the guest's ld.so would: confined under BIFROST_ROOT, else with the
// library directories in the rootfs in use.
bool is_guest_library(const std::string& path);

struct MissingLibraries {
    std::vector<std::string> names;  // DT_NEEDED names, in the order they are met
    bool dynamic = false;            // the program has an interpreter
    bool musl = false;               // it is musl's
};
// Follows DT_NEEDED from `program` (a guest path) through every library it finds. `host_backed` tells which names the
// emulator answers itself. What a program loads later with dlopen is not seen.
MissingLibraries find_missing_libraries(const std::string& program, const std::function<bool(const std::string&)>& host_backed);

}  // namespace arm64emu
