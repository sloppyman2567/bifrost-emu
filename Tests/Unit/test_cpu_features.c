// A program can ask about CPU features in three ways: AT_HWCAP, /proc/cpuinfo and ID_AA64ISAR0_EL1. All three must agree, and an
// instruction that is announced must run.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
static const struct { const char* name; unsigned hwcap_bit, id_shift, id_least; } kFeatures[] = {
    {"aes", 3, 4, 1}, {"pmull", 4, 4, 2}, {"sha1", 5, 8, 1}, {"sha2", 6, 12, 1}, {"crc32", 7, 16, 1}, {"atomics", 8, 20, 2}};

int main(void) {
    const unsigned long hwcap = getauxval(AT_HWCAP);
    uint64_t id;
    __asm__("mrs %0, ID_AA64ISAR0_EL1" : "=r"(id));
    char line[256] = "";
    FILE* file = fopen("/proc/cpuinfo", "r");
    while (file && fgets(line, sizeof(line), file) && strncmp(line, "Features", 8)) {}
    if (file) fclose(file);
    line[strcspn(line, "\n")] = 0;
    strcat(line, " ");
    int failures = 0;
    for (unsigned i = 0; i < sizeof(kFeatures) / sizeof(kFeatures[0]); ++i) {
        char word[16];
        snprintf(word, sizeof(word), " %s ", kFeatures[i].name);
        const int in_hwcap = (hwcap >> kFeatures[i].hwcap_bit) & 1, in_file = strstr(line, word) != NULL;
        const int in_id = ((id >> kFeatures[i].id_shift) & 15) >= kFeatures[i].id_least;
        if (in_hwcap == in_file && in_hwcap == in_id) continue;
        printf("FAIL: %s: AT_HWCAP %d, /proc/cpuinfo %d, ID register %d\n", kFeatures[i].name, in_hwcap, in_file, in_id);
        ++failures;
    }
    if (hwcap & (1 << 6))
        __asm__(".arch armv8-a+crypto\n sha256h q0, q1, v2.4s\n sha256su0 v0.4s, v1.4s" ::: "v0");
    if (hwcap & (1 << 3)) __asm__(".arch armv8-a+crypto\n aese v0.16b, v1.16b" ::: "v0");
    if (!failures) puts("test_cpu_features: ALL PASS");
    return failures != 0;
}
