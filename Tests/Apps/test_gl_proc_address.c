/* test_gl_proc_address.c - eglGetProcAddress for functions the host's driver lacks (Scripts/Testing/test_gl_proc_address.sh).
 *
 * Built for AArch64, the guest: prints yes or no for each name in its arguments. Built for the host, a library to preload,
 * whose eglGetProcAddress has none of the names in BIFROST_TEST_MISSING.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef void* (*GetProc)(const char*);

#ifdef __aarch64__
int main(int argc, char** argv) {
    void* egl = (void*)syscall(0x1002, "libEGL.so", 2L); /* the emulator's dlopen and dlsym */
    long get_proc = egl ? syscall(0x1003, egl, "eglGetProcAddress") : syscall(0x100D, "libEGL.so", "eglGetProcAddress");
    if (get_proc == 0 || get_proc == -1) return 77; /* 0x100D: what Android's adapter library asks instead */
    GetProc get = (GetProc)get_proc;
    for (int i = 1; i < argc; i++) printf("%s %s\n", argv[i], get(argv[i]) ? "yes" : "no");
    return 0;
}
#else
#include <dlfcn.h>
void* eglGetProcAddress(const char* name) {
    const char* missing = getenv("BIFROST_TEST_MISSING");
    const size_t n = strlen(name);
    for (const char* at = missing; at && (at = strstr(at, name)); at += n)
        if ((at == missing || at[-1] == ' ') && (at[n] == ' ' || !at[n])) return NULL;
    GetProc next = (GetProc)dlsym(RTLD_NEXT, "eglGetProcAddress");
    return next ? next(name) : NULL;
}
#endif
