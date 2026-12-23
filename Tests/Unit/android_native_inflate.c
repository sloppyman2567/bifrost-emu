// android_native_inflate.c — Android's libz.so with and without the host-native inflate() (Source/System/Core/Inflate/).
//
// Usage: android_native_inflate.elf LIBZ [SEED [ROUNDS]], or LIBZ bench for speeds. A static program that maps LIBZ itself, so it
// needs no Android runtime. The library compresses the data, then inflates it in pieces of random size. Everything a caller can
// see after each call goes into a hash: the result, z_stream's fields, the message, the output and the bytes behind it, and what
// inflateMark, inflateSyncPoint and inflateGetDictionary report. Scripts/Android/test_android_native_inflate.sh compares the hashes of the two implementations.
#include <elf.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    const uint8_t* next_in; unsigned avail_in; unsigned long total_in;
    uint8_t* next_out; unsigned avail_out; unsigned long total_out;
    const char* msg; void* state;
    void* (*zalloc)(void*, unsigned, unsigned); void (*zfree)(void*, void*); void* opaque;
    int data_type; unsigned long adler, reserved;
} Stream;
enum { NO_FLUSH, PARTIAL, SYNC, FULL, FINISH, BLOCK, TREES };

// ── the library ──────────────────────────────────────────────────────────
static int (*deflateInit2_)(Stream*, int, int, int, int, int, const char*, int);
static int (*deflate)(Stream*, int);
static int (*deflateEnd)(Stream*);
static int (*deflateSetDictionary)(Stream*, const uint8_t*, unsigned);
static int (*inflateInit2_)(Stream*, int, const char*, int);
static int (*inflate)(Stream*, int);
static int (*inflateEnd)(Stream*);
static int (*inflateReset)(Stream*);
static int (*inflateReset2)(Stream*, int);
static int (*inflateCopy)(Stream*, Stream*);
static int (*inflateSync)(Stream*);
static int (*inflateSyncPoint)(Stream*);
static long (*inflateMark)(Stream*);
static int (*inflatePrime)(Stream*, int, int);
static int (*inflateSetDictionary)(Stream*, const uint8_t*, unsigned);
static int (*inflateGetDictionary)(Stream*, uint8_t*, unsigned*);
static const struct { const char* name; void* at; } wanted[] = {
#define F(f) {#f, &f}
    F(deflateInit2_), F(deflate), F(deflateEnd), F(deflateSetDictionary), F(inflateInit2_), F(inflate), F(inflateEnd), F(inflateReset),
    F(inflateReset2), F(inflateCopy), F(inflateSync), F(inflateSyncPoint), F(inflateMark), F(inflatePrime), F(inflateSetDictionary),
    F(inflateGetDictionary)};
#undef F

static void nothing(void) {}
static int once(int* control, void (*f)(void)) { if (!*control) { *control = 2; f(); } return 0; }
static void* import(const char* n) {
#define I(f) if (!strcmp(n, #f)) return (void*)f;
    I(malloc) I(free) I(memcpy) I(memset) I(memmove) I(memchr) I(strlen) I(getauxval)
#undef I
    return !strcmp(n, "pthread_once") ? (void*)once : (void*)nothing;
}
static int load(const char* path) {
    const int fd = open(path, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) return 0;
    const uint8_t* file = mmap(0, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    const Elf64_Ehdr* eh = (const void*)file;
    const Elf64_Phdr* ph = (const void*)(file + eh->e_phoff);
    uint8_t* base = mmap(0, 4 << 20, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    const Elf64_Dyn* dyn = 0;
    for (int i = 0; i < eh->e_phnum; ++i) {
        const Elf64_Phdr* p = ph + i;
        const uint64_t lead = p->p_vaddr & 4095, end = (p->p_vaddr + p->p_memsz + 4095) & ~4095ull;
        if (p->p_type == PT_DYNAMIC) dyn = (const void*)(base + p->p_vaddr);
        if (p->p_type != PT_LOAD) continue;
        const int prot = PROT_READ | (p->p_flags & PF_W ? PROT_WRITE : 0) | (p->p_flags & PF_X ? PROT_EXEC : 0);
        if (p->p_flags & PF_W) {
            mprotect(base + p->p_vaddr - lead, end - (p->p_vaddr - lead), prot);
            memcpy(base + p->p_vaddr, file + p->p_offset, p->p_filesz);
        } else if (mmap(base + p->p_vaddr - lead, p->p_filesz + lead, prot, MAP_PRIVATE | MAP_FIXED, fd, p->p_offset - lead) == MAP_FAILED) {
            return 0;
        }
    }
    const Elf64_Sym* sym = 0; const char* str = 0; const Elf64_Rela* rela[2] = {0}; size_t count[2] = {0}, relr_n = 0; const uint64_t* relr = 0;
    for (; dyn->d_tag; ++dyn) {
        const void* p = base + dyn->d_un.d_ptr; const size_t n = dyn->d_un.d_val;
        switch (dyn->d_tag) {
            case DT_SYMTAB: sym = p; break;
            case DT_STRTAB: str = p; break;
            case DT_RELA: rela[0] = p; break;
            case DT_RELASZ: count[0] = n / sizeof(Elf64_Rela); break;
            case DT_JMPREL: rela[1] = p; break;
            case DT_PLTRELSZ: count[1] = n / sizeof(Elf64_Rela); break;
            case 36: relr = p; break;       // DT_RELR
            case 35: relr_n = n / 8; break; // DT_RELRSZ
        }
    }
    uint64_t* where = 0;
    for (size_t i = 0; i < relr_n; ++i) {
        if (!(relr[i] & 1)) { where = (uint64_t*)(base + relr[i]); *where++ += (uint64_t)base; continue; }
        for (int k = 0; k < 63; ++k) if (relr[i] >> (k + 1) & 1) where[k] += (uint64_t)base;
        where += 63;
    }
    for (int t = 0; t < 2; ++t)
        for (size_t i = 0; i < count[t]; ++i) {
            const Elf64_Rela* r = rela[t] + i; const Elf64_Sym* s = sym + ELF64_R_SYM(r->r_info);
            const uint64_t value = ELF64_R_TYPE(r->r_info) == R_AARCH64_RELATIVE ? (uint64_t)base
                                   : s->st_shndx ? (uint64_t)base + s->st_value : (uint64_t)import(str + s->st_name);
            *(uint64_t*)(base + r->r_offset) = value + r->r_addend;
        }
    const Elf64_Shdr* sh = (const void*)(file + eh->e_shoff); size_t found = 0;
    for (int i = 0; i < eh->e_shnum; ++i)
        for (size_t k = 0; sh[i].sh_type == SHT_DYNSYM && k < sh[i].sh_size / sizeof *sym; ++k)
            for (size_t w = 0; w < sizeof wanted / sizeof *wanted; ++w)
                if (sym[k].st_shndx && !strcmp(str + sym[k].st_name, wanted[w].name)) { *(void**)wanted[w].at = base + sym[k].st_value; ++found; }
    return found == sizeof wanted / sizeof *wanted;
}

// ── data ─────────────────────────────────────────────────────────────────
static uint64_t seed = 88172645463325252ull;
static unsigned rnd(unsigned n) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return (unsigned)(seed >> 16) % n; }
static uint64_t h; static long calls; static int failures;
static void mix(const void* p, size_t n) { const uint8_t* b = p; while (n--) h = (h ^ *b++) * 1099511628211ull; }
static void mix_number(uint64_t v) { h = (h ^ v) * 1099511628211ull; h ^= h >> 29; }

enum { MOST = 700000, GUARD = 64 };
static uint8_t plain[MOST], packed[MOST * 2], output[MOST + 4096], dictionary[30000];
static unsigned dictionary_size;
static void make(unsigned n, int kind) {
    for (unsigned i = 0; i < n;) {
        const unsigned pick = kind < 4 ? (unsigned)kind : rnd(4); unsigned len = 1 + rnd(kind < 4 ? 4000 : 300);
        if (len > n - i) len = n - i;
        if (pick == 0) for (unsigned k = 0; k < len; ++k) plain[i++] = rnd(256);                  // noise
        else if (pick == 1) for (unsigned k = 0; k < len; ++k) plain[i++] = "etaoin shrdlu\n<>"[rnd(16) & rnd(16)];  // text
        else if (pick == 2) { const unsigned period = 1 + rnd(40); for (unsigned k = 0; k < len; ++k, ++i) plain[i] = i >= period ? plain[i - period] : rnd(256); }
        else { const unsigned back = 1 + rnd(i < 32768 ? i + 1 : 32768); for (unsigned k = 0; k < len; ++k, ++i) plain[i] = i >= back ? plain[i - back] : (uint8_t)i; }
    }
}
// Allocations as the library asks for them: how many and how large is part of what is compared.
static void* counted_alloc(void* opaque, unsigned items, unsigned size) { ++*(long*)opaque; mix_number((uint64_t)items * size); return calloc(items, size); }
static void counted_free(void* opaque, void* p) { --*(long*)opaque; free(p); }
static void* no_window(void* opaque, unsigned items, unsigned size) { return items == 1 ? counted_alloc(opaque, items, size) : 0; }

static unsigned pack(unsigned n, int bits, int use_dictionary) {
    Stream s; memset(&s, 0, sizeof s);
    if (deflateInit2_(&s, rnd(10), 8, bits, 1 + rnd(9), rnd(5), "1.3.0", sizeof s)) return 0;
    if (use_dictionary) deflateSetDictionary(&s, dictionary, dictionary_size);
    s.next_in = plain; s.next_out = packed; s.avail_out = sizeof packed;
    const int pieces = rnd(3) ? 1 : 1 + rnd(12);
    for (int i = 0; i < pieces; ++i) {
        const unsigned left = (unsigned)(plain + n - s.next_in), last = i + 1 == pieces;
        s.avail_in = last ? left : rnd(left + 1);
        deflate(&s, last ? FINISH : (int)rnd(4));
    }
    const unsigned size = (unsigned)s.total_out;
    deflateEnd(&s);
    return size;
}

// ── one stream, in pieces ────────────────────────────────────────────────
static int step(Stream* s, unsigned in, unsigned out, int flush) {
    uint8_t before[GUARD]; uint8_t* const from = s->next_out; const unsigned all_in = s->avail_in, all_out = s->avail_out;
    if (in < all_in) s->avail_in = in; else in = all_in;
    if (out < all_out) s->avail_out = out; else out = all_out;
    memcpy(before, from + out, GUARD);
    const int r = inflate(s, flush);
    ++calls;
    mix_number(r); mix_number(s->avail_in); mix_number(s->avail_out); mix_number(s->total_in); mix_number(s->total_out);
    mix_number(s->adler); mix_number(s->data_type); mix_number(inflateSyncPoint(s));
    if (r >= 0 || r == -5) mix_number(inflateMark(s));  // on a failed stream it depends on which loop met the bad code
    if (s->msg) mix(s->msg, strlen(s->msg));
    const unsigned made = out - s->avail_out, behind = out - made < GUARD ? out - made : GUARD;
    mix(from, made + behind);  // what it produced and the start of what it left alone
    if (memcmp(before, from + out, GUARD)) { ++failures; puts("FAIL wrote past avail_out"); }
    s->avail_in += all_in - in; s->avail_out += all_out - out;
    return r;
}
static int tiny;  // whether pieces of a few bytes are worth the time for this stream
static unsigned piece(int style) { return style == 0 ? 1 + rnd(tiny ? 3 : 90) : style == 1 ? 1 + rnd(700) : style == 2 ? 1 + rnd(40000) : ~0u; }

static void unpack(unsigned size, unsigned n, int bits, int valid, int use_dictionary) {
    static uint8_t history[32768]; static uint8_t copy_output[MOST + 4096];
    long live = 0; Stream s; memset(&s, 0, sizeof s);
    if (rnd(2)) { s.zalloc = rnd(12) ? counted_alloc : no_window; s.zfree = counted_free; s.opaque = &live; }
    if (inflateInit2_(&s, rnd(4) ? bits : bits < 0 ? -15 : 15 + 32, "1.3.0", sizeof s)) return;
    if (!rnd(8)) { s.next_in = packed; s.avail_in = size; s.next_out = output; s.avail_out = 1000; step(&s, ~0u, ~0u, SYNC); inflateReset(&s); }
    memset(output, 0xa5, sizeof output);
    s.next_in = packed; s.avail_in = size; s.next_out = output; s.avail_out = sizeof output - GUARD;
    if (use_dictionary && bits < 0) mix_number(inflateSetDictionary(&s, dictionary, dictionary_size));
    if (bits < 0 && size > 8 && !rnd(4))  // the first bytes as bits, up to four of them
        for (int left = 1 + rnd(4); left > 0; left -= 2) {
            const int two = left > 1;
            mix_number(inflatePrime(&s, two ? 16 : 8, two ? s.next_in[0] | s.next_in[1] << 8 : s.next_in[0]));
            s.next_in += 1 + two; s.avail_in -= 1 + two;
        }
    const int in_style = rnd(4), out_style = rnd(5), flush_style = rnd(6); int r = 0;
    for (int i = 0; i < 400000; ++i) {
        const int flush = flush_style < 3 ? SYNC : flush_style == 3 ? NO_FLUSH : flush_style == 4 ? FINISH : (int)rnd(7);
        const unsigned out = out_style == 4 ? 65536 : piece(out_style);
        const unsigned long in_before = s.total_in, out_before = s.total_out;
        r = step(&s, piece(in_style), out, flush);
        if (r == 2) {  // Z_NEED_DICT
            r = inflateSetDictionary(&s, dictionary, use_dictionary ? dictionary_size : 100); mix_number(r);
            if (r) break;
            continue;
        }
        if (r != 0 && r != -5) break;
        if (r == -5 && s.total_in == in_before && s.total_out == out_before && (!s.avail_in || !s.avail_out)) break;
        if (!rnd(60)) { unsigned got = 0; inflateGetDictionary(&s, history, &got); mix_number(got); mix(history, got); }
        if (!rnd(200) && s.total_out < MOST) {  // a copy goes its own way
            Stream c;
            if (!inflateCopy(&c, &s)) {
                c.next_out = copy_output; c.avail_out = sizeof copy_output - GUARD;
                for (int k = 0; k < 3; ++k) step(&c, piece(2), piece(2), SYNC);
                inflateEnd(&c);
            }
        }
    }
    if (valid && (r != 1 || s.total_out != n || memcmp(output, plain, n))) {
        if (s.zalloc != no_window) { ++failures; printf("FAIL valid stream: result %d, %lu of %u bytes (%s)\n", r, s.total_out, n, s.msg ? s.msg : ""); }
    }
    if (r == -3 && rnd(2)) { mix_number(inflateSync(&s)); step(&s, ~0u, 5000, SYNC); }
    mix_number(inflateEnd(&s)); mix_number(live);
}

// ── the places where the native path has a rule of its own ───────────────
static void begin(Stream* s, const uint8_t* in, unsigned size, uint8_t* out, unsigned room) {
    memset(s, 0, sizeof *s);
    inflateInit2_(s, -15, "1.3.0", sizeof *s);
    s->next_in = in; s->avail_in = size; s->next_out = out; s->avail_out = room;
}
static void edges(void) {
    enum { IN = 65536, OUT = 262144 };  // the slices in which it goes through large buffers
    static uint8_t other[MOST + 4096]; Stream s, c;
    make(MOST, 1);
    const unsigned size = pack(MOST, -15, 0);
    // The output is full, or the input used up, exactly where a slice ends.
    for (int k = 0; k < 2; ++k) {
        begin(&s, packed, size, output, MOST + 4096 - GUARD);
        step(&s, 500, ~0u, SYNC);
        inflateCopy(&c, &s); c.next_out = other;
        step(&c, k ? ~0u : IN, k ? OUT : ~0u, SYNC);
        step(&s, k ? (unsigned)(c.total_in - s.total_in) : ~0u, k ? ~0u : (unsigned)(c.total_out - s.total_out), SYNC);
        step(&s, ~0u, ~0u, SYNC);
        inflateEnd(&s); inflateEnd(&c);
    }
    // Z_BLOCK: a block ends exactly where a slice ends. Stored blocks: 5 bytes and the data.
    unsigned at = 0;
    for (unsigned n = 1000; at < 4 * IN; n = at == 1005 ? IN - 5 : 1000) {
        const uint8_t head[] = {0, n, n >> 8, ~n, ~n >> 8};
        memcpy(packed + at, head, 5); memcpy(packed + at + 5, plain, n); at += 5 + n;
    }
    begin(&s, packed, at, output, MOST);
    step(&s, 1005, ~0u, SYNC);
    for (int k = 0; k < 4; ++k) step(&s, ~0u, ~0u, BLOCK);
    inflateEnd(&s);
    // 32 bits given ahead of which the first block, empty with fixed codes, takes 10: two bytes go back to the input.
    memset(packed, 0, 64); packed[0] = 2;
    begin(&s, packed + 4, 60, output, 1000);
    inflatePrime(&s, 16, 2); inflatePrime(&s, 16, 0);
    step(&s, ~0u, ~0u, BLOCK); mix_number(s.next_in - packed);
    inflateEnd(&s);
    // In place: the output runs into input that is not read yet.
    for (unsigned ahead = 0; ahead < 480; ahead += 20) {
        make(3000, 1);
        const unsigned n = pack(3000, -15, 0);
        memmove(output + ahead, packed, n);
        begin(&s, output + ahead, n, output, 8000);
        step(&s, ~0u, ~0u, SYNC); inflateEnd(&s);
    }
}

static void bench(void) {
    const unsigned n = MOST; Stream s; make(n, 4); const unsigned size = pack(n, -15, 0);
    static const unsigned sizes[] = {16, 64, 256, 1024, 4096, 65536, MOST};
    for (size_t k = 0; k < sizeof sizes / sizeof *sizes; ++k) {
        struct timespec a, b; long count = 0; double best = 1e18;
        for (int r = 0; r < 7; ++r) {
            count = 0; memset(&s, 0, sizeof s); inflateInit2_(&s, -15, "1.3.0", sizeof s); s.next_in = packed; s.avail_in = size; s.next_out = output;
            clock_gettime(CLOCK_MONOTONIC, &a);
            for (int e = 0; !e; ++count) { s.avail_out = sizes[k]; e = inflate(&s, SYNC); }
            clock_gettime(CLOCK_MONOTONIC, &b); inflateEnd(&s);
            const double t = (b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec); if (t < best) best = t;
        }
        printf("%7u bytes a call: %8.0f ns a call, %5.0f MB/s\n", sizes[k], best / count, n * 1e3 / best);
    }
}

int main(int argc, char** argv) {
    if (argc < 2 || !load(argv[1])) { puts("cannot load the library"); return 2; }
    if (argc > 2 && !strcmp(argv[2], "bench")) { bench(); return 0; }
    if (argc > 2) seed ^= strtoull(argv[2], 0, 0) * 0x9e3779b97f4a7c15ull;
    for (unsigned i = 0; i < sizeof dictionary; ++i) dictionary[i] = "etaoin shrdlu\n<>"[rnd(16)];
    h = 1469598103934665603ull;
    edges();
    printf("edges: %016llx\n", (unsigned long long)h);
    static const int formats[] = {-15, 15, 31, -9, -12, 10, 25};  // raw, zlib and gzip, with full and small windows
    const int rounds = argc > 3 ? atoi(argv[3]) : 7 * 40;
    for (int round = 0; round < rounds; ++round) {
        const int bits = formats[round % 7], use_dictionary = bits < 16 && !rnd(5);
        const unsigned n = round % 40 == 39 ? MOST : rnd(rnd(3) ? 3000 : 120000);
        dictionary_size = rnd(2) ? sizeof dictionary : 250;
        tiny = n < 5000;
        make(n, rnd(6));
        if (use_dictionary && n > 2000) memcpy(plain + rnd(200), dictionary, 200);
        const unsigned size = pack(n, bits, use_dictionary);
        h = 1469598103934665603ull;
        for (int k = 0; k < 3; ++k) unpack(size, n, bits, 1, use_dictionary);
        for (int k = 0; k < 6 && size; ++k) {  // damaged or cut short
            const unsigned at = rnd(rnd(2) ? size : size < 80 ? size : 80); const uint8_t old = packed[at];
            packed[at] ^= 1u << rnd(8);
            unpack(rnd(4) ? size : 1 + rnd(size), n, bits, 0, use_dictionary);
            packed[at] = old;
        }
        printf("round %d: %016llx\n", round, (unsigned long long)h);
    }
    printf("android_native_inflate: %ld calls, %s\n", calls, failures ? "FAILED" : "ALL PASS");
    return failures != 0;
}
