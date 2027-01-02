// Built three times by Scripts/Testing/test_text_relocations.sh: a library whose code holds the address of its own
// variable (a relocation in a read-only segment, DT_TEXTREL), linked in and opened at run time, and the program.
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#if defined(FUNCTION)
#define TEXT(x) #x
#define NAME(x) TEXT(x)
static int value __attribute__((used)) = VALUE;
__asm__(".text\n.global " NAME(FUNCTION) "\n.type " NAME(FUNCTION) ", %function\n" NAME(FUNCTION) ":\n"
        "ldr x0, 1f\nldr w0, [x0]\nret\n.balign 8\n1: .xword value\n");
#else
int linked_value(void);
// Counts the mappings that are writable and executable, and says whether `code` is in one that is read+execute.
static int check_maps(const void* code) {
    FILE* maps = fopen("/proc/self/maps", "r");
    char line[512];
    int both = 0, found = 0;
    while (maps && fgets(line, sizeof(line), maps)) {
        unsigned long long start, end;
        char prot[5];
        if (sscanf(line, "%llx-%llx %4s", &start, &end, prot) != 3) continue;
        if (prot[1] == 'w' && prot[2] == 'x') both++;
        if ((uintptr_t)code >= start && (uintptr_t)code < end) found = !strncmp(prot, "r-x", 3);
    }
    if (maps) fclose(maps);
    return both == 0 && found;
}
int main(int argc, char** argv) {
    void* handle = argc > 1 ? dlopen(argv[1], RTLD_NOW) : NULL;
    if (!handle) { printf("dlopen: %s\n", dlerror()); return 1; }
    int (*opened_value)(void) = (int (*)(void))dlsym(handle, "opened_value");
    if (!opened_value) return 1;
    printf("linked=%d opened=%d\n", linked_value(), opened_value());
    printf("maps=%s\n", check_maps((const void*)linked_value) && check_maps((const void*)opened_value) ? "ok" : "bad");
    return 0;
}
#endif
