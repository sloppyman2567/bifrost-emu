// Bionic's sincosf, which FrostJIT emits itself for ordinary angles (External/frostjit/Source/FrostJIT/CodeGen/Native/NativeSinCos.cpp).
// Freestanding, like android_bionic_mutex.c. It prints a hash of the results for each power of two of the angle, so that the script can
// compare them between the native path, the guest's code and the interpreter: Scripts/Android/test_android_native_sincosf.sh. Arguments:
// the step between the angles tried (1: all of them), or `bench` for the time of a call.
typedef unsigned u32;
typedef unsigned long u64;
typedef struct { long sec, nsec; } timespec_t;
typedef struct { int flags; void* handler; u64 mask; void* restorer; } sigaction_t;
extern int printf(const char*, ...);
extern int strcmp(const char*, const char*);
extern int atoi(const char*);
extern void* mmap(void*, u64, int, int, int, long);
extern int clock_gettime(int, timespec_t*);
extern int sigaction(int, const sigaction_t*, sigaction_t*);
extern int sigsetjmp(long*, int);
extern void siglongjmp(long*, int) __attribute__((noreturn));
extern void sincosf(float, float*, float*);

static int failures;
#define CHECK(ok) do { if (!(ok)) { printf("FAIL line %d: %s\n", __LINE__, #ok); ++failures; } } while (0)
static float from_bits(u32 bits) { union { u32 u; float f; } v = {bits}; return v.f; }
static u32 to_bits(float value) { union { float f; u32 u; } v = {value}; return v.u; }
static void set_fpcr(u64 value) { __asm__ volatile("msr fpcr, %0" : : "r"(value)); }

static u64 hash_range(u32 from, u64 count, u32 step) {
    u64 hash = 0xcbf29ce484222325;
    for (u64 i = 0; i < count; i += step) {
        float s, c;
        sincosf(from_bits(from + (u32)i), &s, &c);
        hash = (hash ^ to_bits(s)) * 0x100000001b3;
        hash = (hash ^ to_bits(c)) * 0x100000001b3;
    }
    return hash;
}

static long jump[64];
static volatile u64 fault_address;
static void on_fault(int signal, void* info, void* context) {
    (void)signal; (void)context;
    fault_address = *(u64*)((char*)info + 16);
    siglongjmp(jump, 1);
}
static int faults_at(float x, float* s, float* c, u64 where) {
    fault_address = 0;
    if (sigsetjmp(jump, 1) == 0) { sincosf(x, s, c); return 0; }
    return fault_address == where;
}

static void bench(void) {
    static float angles[1024];
    static const float limits[] = {0.7f, 6.3f, 100.0f};
    for (int r = 0; r < 3; ++r) {
        u32 seed = 12345;
        for (int i = 0; i < 1024; ++i) {
            seed = seed * 1664525 + 1013904223;
            angles[i] = limits[r] * ((float)(seed >> 8) / 8388608.0f - 1);
        }
        double best = 1e18;
        float sum = 0;
        for (int run = 0; run < 30; ++run) {
            timespec_t a, b;
            clock_gettime(1, &a);
            for (int k = 0; k < 100; ++k)
                for (int i = 0; i < 1024; ++i) { float s, c; sincosf(angles[i], &s, &c); sum += s + c; }
            clock_gettime(1, &b);
            const double ns = (b.sec - a.sec) * 1e9 + (b.nsec - a.nsec);
            if (ns < best) best = ns;
        }
        printf("|x| < %d.%d: %d.%02d ns a call (%d)\n", (int)limits[r], (int)(limits[r] * 10) % 10, (int)(best / 102400), (int)(best / 1024) % 100, (int)sum & 1);
    }
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "bench") == 0) { bench(); return 0; }
    const u32 step = argc > 1 ? (u32)atoi(argv[1]) : 4099;
    // Every power of two, zero and the subnormals first, infinity and NaN last; the negative angles after the positive.
    for (u32 sign = 0; sign < 2; ++sign)
        for (u32 exponent = 0; exponent < 256; ++exponent) {
            const int native = exponent >= 115 && exponent <= 133;
            printf("%s%3u %016lx\n", sign ? "-" : "+", exponent, hash_range(sign << 31 | exponent << 23, 1 << 23, native ? step : 65537));
        }
    // The other rounding modes (RMode, bits 22-23), flushing to zero (24) and the default NaN (25).
    for (u32 mode = 1; mode < 16; ++mode) {
        set_fpcr((u64)mode << 22);
        const u64 hash = hash_range(0x3f000000, 6 << 23, 65537);
        set_fpcr(0);
        printf("fpcr %2u %016lx\n", mode, hash);
    }
    // The edges of what is native, as bits.
    static const u32 edges[] = {0x397fffff, 0x39800000, 0x3f3fffff, 0x3f400000, 0x3f490fda, 0x3f490fdb, 0x3fc90fdb, 0x40490fdb, 0x42efffff, 0x42f00000};
    for (u32 i = 0; i < sizeof edges / sizeof *edges; ++i) {
        float s, c;
        sincosf(from_bits(edges[i]), &s, &c);
        printf("%08x: %08x %08x\n", edges[i], to_bits(s), to_bits(c));
    }
    // Both results in one place: the cosine's is written last. An address may carry a tag, and need not be aligned.
    for (int quadrant = 0; quadrant < 4; ++quadrant) {
        char room[16];
        float s, c, one;
        const float x = 0.3f + 1.5707964f * (float)quadrant;
        sincosf(x, &s, &c);
        sincosf(x, &one, &one);
        printf("one place %d: %08x\n", quadrant, to_bits(one));
        CHECK(to_bits(one) == to_bits(s) || to_bits(one) == to_bits(c));
        float* const odd_s = (float*)(room + 1);
        float* const odd_c = (float*)(room + 7);
        sincosf(x, (float*)((u64)odd_s | 0xb4ul << 56), odd_c);
        u32 a, b;
        __builtin_memcpy(&a, room + 1, 4); __builtin_memcpy(&b, room + 7, 4);
        CHECK(a == to_bits(s) && b == to_bits(c));
    }
    // A bad address faults where the guest's own store would, for either result and in a quadrant of each kind.
    sigaction_t action = {4, (void*)on_fault, 0, 0};  // SA_SIGINFO
    CHECK(sigaction(11, &action, 0) == 0);
    char* const pages = mmap(0, 32768, 3, 0x22, -1, 0);
    float* const closed = mmap(pages + 16384, 16384, 0, 0x32, -1, 0);
    for (int quadrant = 0; quadrant < 2; ++quadrant) {
        const float x = 0.3f + 1.5707964f * (float)quadrant;
        float s, c, good = 0;
        sincosf(x, &s, &c);
        CHECK(faults_at(x, closed, &good, (u64)closed));
        CHECK(faults_at(x, &good, closed + 5, (u64)(closed + 5)));
        CHECK(faults_at(x, (float*)8, &good, 8));
        sincosf(x, &good, &c);
        CHECK(to_bits(good) == to_bits(s));
    }
    printf("android_bionic_sincosf: %s\n", failures ? "FAIL" : "ALL PASS");
    return failures != 0;
}
