// Built four times by Scripts/Testing/test_missing_symbol.sh: the library the program is linked against, the same
// library as "installed" (two functions gone), a plugin opened at run time, and the program.
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#if defined(BUILD_LIBRARY)
int present(void) { return 1; }
#ifdef BUILD_FULL
int gone(void) { return 2; }
int gone_too(void) { return 3; }
int gone_weak(void) { return 4; }
#endif
#elif defined(BUILD_PLUGIN)
int gone(void);
int plugin_run(void) { return gone(); }
#else
int present(void);
int gone(void);
int gone_too(void);
int gone_weak(void) __attribute__((weak));
static int (*volatile pointer)(void) = gone_too;  // a data relocation, not a PLT slot
int main(int argc, char** argv) {
    const char* mode = argc > 1 ? argv[1] : "idle";
    printf("present=%d weak=%s\n", present(), gone_weak ? "set" : "null");
    fflush(stdout);
    if (!strcmp(mode, "call")) return gone();
    if (!strcmp(mode, "pointer")) return pointer();
    if (!strcmp(mode, "plugin") && argc > 2) {
        void* handle = dlopen(argv[2], RTLD_LAZY);
        if (!handle) { printf("dlopen: %s\n", dlerror()); return 1; }
        int (*run)(void) = (int (*)(void))dlsym(handle, "plugin_run");
        return run ? run() : 1;
    }
    puts("idle: done");
    return 0;
}
#endif
