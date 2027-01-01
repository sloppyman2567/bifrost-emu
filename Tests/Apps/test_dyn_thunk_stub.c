/* test_dyn_thunk_stub.c — a guest ld.so loads a thunked library.
 *
 * With --guest-ld, dlopen("libGL.so.1") goes through the rootfs's own ld.so,
 * which finds no such file; the emulator answers with an in-memory stub whose
 * functions branch to the GL thunk trampolines. Headless: without a context
 * the host's GL does nothing and answers 0.
 *
 * Build: aarch64-linux-gnu-gcc -O2 -o test_dyn_thunk_stub.elf test_dyn_thunk_stub.c -ldl
 *   (must be built with the glibc toolchain, dynamically linked)
 * Run:   ./bifrost-emu --guest-ld --rootfs rootfs test_dyn_thunk_stub.elf
 * Pass:  exit 0. Exit 77 = skip when the libGL thunk is unavailable.
 */
#include <dlfcn.h>
#include <stdio.h>

#define GL_BLEND 0x0BE2

static int failures;
#define CHECK(cond, what) do { \
    if (!(cond)) { printf("FAIL: %s\n", what); failures++; } \
} while (0)

int main(void) {
    void *gl = dlopen("libGL.so.1", RTLD_NOW);
    if (!gl) {
        printf("test_dyn_thunk_stub: SKIP (%s)\n", dlerror());
        return 77;
    }
    void (*glEnable_)(unsigned) = (void (*)(unsigned))dlsym(gl, "glEnable");
    unsigned (*glIsEnabled_)(unsigned) = (unsigned (*)(unsigned))dlsym(gl, "glIsEnabled");
    unsigned (*glGetError_)(void) = (unsigned (*)(void))dlsym(gl, "glGetError");
    CHECK(glEnable_ && glIsEnabled_ && glGetError_, "dlsym of GL entry points");
    if (glEnable_ && glIsEnabled_ && glGetError_) {
        glEnable_(GL_BLEND);
        /* A branch that went nowhere would leave the argument as the answer. */
        CHECK((glIsEnabled_(GL_BLEND) & 0xff) == 0, "glIsEnabled without a context");
        CHECK(glGetError_() == 0, "glGetError without a context");
    }
    CHECK(dlsym(gl, "glNotARealFunction") == NULL, "unknown symbol stays unresolved");
    /* Only thunked libraries are synthesized. */
    CHECK(dlopen("libnotthunked-xyz.so.9", RTLD_NOW) == NULL, "ordinary missing library still fails");
    printf(failures ? "test_dyn_thunk_stub: FAIL\n" : "test_dyn_thunk_stub: ALL PASS\n");
    return failures ? 1 : 0;
}
