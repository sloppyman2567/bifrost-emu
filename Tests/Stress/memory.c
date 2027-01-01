// memory: map, unmap, protect, move, discard and resize pages of one area and of a file behind it, and touch them in between.
// A bad access must give the signal, code and address Linux gives.
#define _GNU_SOURCE
#include "stress.h"
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { PAGE = 4096, PAGES = 48, FILE_PAGES = 12 };
static char *area;
static int file, still, sink;  // `still` is only mapped privately: whether such a page follows a change of its file is nobody's promise
static int piece[PAGES], pieces;  // pages with one number are one mapping; moving several at once depends on the kernel's age
// Not Linux's, known and left alone: MADV_DONTFORK is accepted without hiding the pages from a child. So no step does it.
static int not_kept[PAGES];  // no MREMAP_DONTUNMAP: only private anonymous memory had it before 5.13
static sigjmp_buf back;
static volatile int fault_signal, fault_code;
static volatile uintptr_t fault_at;

static void on_fault(int signal, siginfo_t *info, void *context) {
    (void)context;
    fault_signal = signal; fault_code = info->si_code; fault_at = (uintptr_t)info->si_addr;
    siglongjmp(back, 1);
}
static void say_fault(void) {
    const uintptr_t base = (uintptr_t)area;
    say(" sig%d/%d", fault_signal, fault_code);
    if (fault_at >= base && fault_at < base + PAGES * PAGE) say("@%lx", (unsigned long)(fault_at - base));
    else say("@%lx?", (unsigned long)fault_at < 65536 ? (unsigned long)fault_at : 0xfffful);
}
static long load(const volatile char *at, int size) {  // -1 after a fault
    if (sigsetjmp(back, 1)) return -1;
    switch (size) {
    case 1: return *(const volatile uint8_t *)at;
    case 2: return *(const volatile uint16_t *)at;
    case 4: return *(const volatile uint32_t *)at & 0x7fffffff;
    default: return (long)(*(const volatile uint64_t *)at & 0x7fffffffffffffff);
    }
}
static int store(volatile char *at, int size, uint64_t value) {
    if (sigsetjmp(back, 1)) return -1;
    switch (size) {
    case 1: *(volatile uint8_t *)at = (uint8_t)value; break;
    case 2: *(volatile uint16_t *)at = (uint16_t)value; break;
    case 4: *(volatile uint32_t *)at = (uint32_t)value; break;
    default: *(volatile uint64_t *)at = value;
    }
    return 0;
}

static void new_piece(int page, int pages, int mapped) {
    ++pieces;
    for (int i = page; i < page + pages; ++i) { piece[i] = mapped ? pieces : 0; not_kept[i] = 0; }
}
static void split_piece(int page, int pages) {  // a changed middle leaves three
    for (int part = 0, at = page; part < 2; ++part, at = page + pages)
        for (int i = at, was = at < PAGES ? piece[at] : 0, fresh = ++pieces; i < PAGES && was && piece[i] == was; ++i) piece[i] = fresh;
}

static void begin(void) {
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO};
    sigaction(SIGSEGV, &action, NULL);
    sigaction(SIGBUS, &action, NULL);
    area = mmap(NULL, PAGES * PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    NEED(area != MAP_FAILED);
    file = memfd_create("stress", 0);
    sink = memfd_create("sink", 0);
    still = memfd_create("still", 0);
    NEED(still >= 0 && !ftruncate(still, FILE_PAGES * PAGE));
    NEED(file >= 0 && !ftruncate(file, FILE_PAGES * PAGE));
    new_piece(0, PAGES, 1);
    for (int i = 0; i < FILE_PAGES * PAGE; i += 64) NEED(pwrite(file, &i, sizeof(i), i) == sizeof(i) && pwrite(still, &i, sizeof(i), i) == sizeof(i));
}

static int random_protection(void) {
    static const int values[] = {PROT_READ | PROT_WRITE, PROT_READ | PROT_WRITE, PROT_READ | PROT_WRITE, PROT_READ, PROT_NONE,
                                 PROT_READ | PROT_EXEC, PROT_READ | PROT_WRITE | PROT_EXEC};
    return values[pick(COUNT(values))];
}

// What the area looks like from /proc/self/maps, one letter a page: '.' for none, r/w/x sums, upper case when shared.
static void say_maps(void) {
    char text[PAGES + 1];
    memset(text, '.', PAGES);
    text[PAGES] = 0;
    FILE *maps = fopen("/proc/self/maps", "r");
    NEED(maps);
    char row[512];
    while (fgets(row, sizeof(row), maps)) {
        unsigned long from, to;
        char mode[5];
        if (sscanf(row, "%lx-%lx %4s", &from, &to, mode) != 3) continue;
        for (unsigned long at = from; at < to && at < (unsigned long)area + PAGES * PAGE; at += PAGE) {
            if (at < (unsigned long)area) { at = (unsigned long)area - PAGE; continue; }
            const int value = (mode[0] == 'r') | (mode[1] == 'w') << 1 | (mode[2] == 'x') << 2;
            text[(at - (unsigned long)area) / PAGE] = (char)((mode[3] == 's' ? 'A' : 'a') + value);
        }
    }
    fclose(maps);
    say(" %s", text);
}
static void say_contents(void) {
    uint32_t hash = 0;
    for (int page = 0; page < PAGES; ++page)
        for (int at = 0; at < PAGE; at += 512) {
            const long value = load(area + page * PAGE + at, 8);
            hash = hash * 31 + (value < 0 ? (uint32_t)(fault_signal * 7 + fault_code) : checksum(&value, sizeof(value)));
        }
    say(" contents %08x", hash);
}

static void say_mapping(const void *got, const void *wanted) {
    if (got == MAP_FAILED) say(" !%d", errno); else say("%s", got == wanted ? " ok" : " elsewhere");
}

static void step(void) {
    const int page = (int)pick(PAGES), count = 1 + (int)pick(chance(70) ? 4 : PAGES - page);
    const int pages = count > PAGES - page ? PAGES - page : count;
    char *at = area + page * PAGE;
    const size_t size = (size_t)pages * PAGE;
    switch (pick(20)) {
    case 0: case 1: {
        const int mode = random_protection(), shared = chance(30);
        say(" anon %d+%d prot%d %s", page, pages, mode, shared ? "shared" : "private");
        void *got = mmap(at, size, mode, MAP_FIXED | MAP_ANONYMOUS | (shared ? MAP_SHARED : MAP_PRIVATE), -1, 0);
        say_mapping(got, at);
        new_piece(page, pages, got == at);
        for (int i = page; i < page + pages; ++i) not_kept[i] = shared;
        break;
    }
    case 2: case 3: {
        const int mode = random_protection(), shared = chance(60), from = (int)pick(FILE_PAGES);
        say(" file %d+%d from%d prot%d %s", page, pages, from, mode, shared ? "shared" : "private");
        void *got = mmap(at, size, mode, MAP_FIXED | (shared ? MAP_SHARED : MAP_PRIVATE), shared ? file : still, from * PAGE);
        say_mapping(got, at);
        new_piece(page, pages, got == at);
        for (int i = page; i < page + pages; ++i) not_kept[i] = 1;
        break;
    }
    case 4:
        say(" noreplace %d+%d", page, pages);
        void *got = mmap(at, size, PROT_READ | PROT_WRITE, MAP_FIXED_NOREPLACE | MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        say_mapping(got, at);
        if (got == at) new_piece(page, pages, 1);
        break;
    case 5: say(" unmap %d+%d", page, pages); say_result(munmap(at, size)); split_piece(page, pages); new_piece(page, pages, 0); break;
    case 6: case 7: {
        const int mode = random_protection();
        say(" protect %d+%d prot%d", page, pages, mode);
        say_result(mprotect(at, size, mode));
        split_piece(page, pages);
        break;
    }
    case 8: {  // in place, or to a fixed place in the area
        const int to_pages = 1 + (int)pick(4), to = (int)pick(PAGES - to_pages + 1);
        const int fixed = chance(70), stay = fixed && to_pages == pages && chance(30) && !not_kept[page];
        int whole = piece[page] != 0;
        for (int i = page; i < page + pages; ++i) whole &= piece[i] == piece[page];
        if (!whole || (!fixed && page + to_pages > PAGES)) { say(" remap skipped"); break; }
        say(" remap %d+%d to %d+%d %s%s", page, pages, fixed ? to : page, to_pages, fixed ? "fixed" : "inplace", stay ? " keep" : "");
        void *moved = fixed ? mremap(at, size, (size_t)to_pages * PAGE, MREMAP_MAYMOVE | MREMAP_FIXED | (stay ? MREMAP_DONTUNMAP : 0),
                                     area + to * PAGE)
                            : mremap(at, size, (size_t)to_pages * PAGE, 0);
        say_mapping(moved, fixed ? area + to * PAGE : at);
        if (moved == MAP_FAILED) break;
        const int was_not_kept = not_kept[page];
        split_piece(page, pages);
        if (!stay) new_piece(page, pages, 0);
        new_piece(fixed ? to : page, to_pages, 1);
        for (int i = fixed ? to : page; was_not_kept && i < (fixed ? to : page) + to_pages; ++i) not_kept[i] = 1;
        break;
    }
    case 9: {
        static const int advice[] = {MADV_DONTNEED, MADV_DONTNEED, MADV_WILLNEED, MADV_REMOVE, MADV_NORMAL};
        const int which = (int)pick(COUNT(advice));
        say(" advise %d+%d %d", page, pages, which);
        say_result(madvise(at, size, advice[which]));
        break;
    }
    case 10: {
        const int to = (int)pick(FILE_PAGES * 4 + 1) * PAGE / 4;
        say(" truncate %d", to);
        say_result(ftruncate(chance(50) ? file : still, to));
        break;
    }
    case 11: say(" sync %d+%d", page, pages); say_result(msync(at, size, chance(50) ? MS_SYNC : MS_ASYNC)); break;
    case 12: {  // a system call whose buffer may be bad: full, part or an error
        const size_t from = pick(PAGE), length = 1 + pick(3 * PAGE);
        const int reads = chance(50);
        if (page * PAGE + from + length > PAGES * PAGE) { say(" buffer skipped"); break; }
        say(" %s %d.%zu+%zu", reads ? "pread" : "pwrite", page, from, length);
        const int null = open("/dev/zero", O_RDWR);
        const long done = reads ? pread(null, at + from, length, 0) : pwrite(sink, at + from, length, 0);
        if (done < 0) say(" !%d", errno); else say("%s", done == (long)length ? " all" : " part");
        close(null);
        break;
    }
    case 13: {  // what a child sees, and that its writes stay its own
        say(" fork");
        const pid_t child = fork();
        if (!child) {
            uint32_t hash = 0;
            for (int i = 0; i < PAGES; ++i) {
                const long value = load(area + i * PAGE, 1);
                hash = hash * 31 + (uint32_t)(value < 0 ? 1000 + fault_signal : value);
                store(area + i * PAGE, 1, 0x5a);
            }
            _exit((int)(hash % 251));
        }
        int status = -1;
        NEED(child > 0 && waitpid(child, &status, 0) == child);
        say(" status %x", status);
        break;
    }
    case 14: say_maps(); break;
    default: {  // most steps touch memory; some accesses cross a page
        const int width = 1 << pick(4);
        size_t offset = chance(20) ? (size_t)PAGE - 1 - pick(8) : pick(PAGE);
        if (!chance(25)) offset &= ~(size_t)(width - 1);
        if (page * PAGE + offset + (size_t)width > PAGES * PAGE) offset = 0;
        if (chance(50)) {
            const long value = load(at + offset, width);
            say(" load%d %d.%zu", width, page, offset);
            if (value < 0) say_fault(); else say(" =%lx", value);
        } else {
            const uint64_t high = pick(1u << 31), value = high << 32 | pick(1u << 31);
            const int bad = store(at + offset, width, value);
            say(" store%d %d.%zu", width, page, offset);
            if (bad) say_fault(); else say(" ok");
        }
    }
    }
}
static void end(void) { say_maps(); say_contents(); }
const struct pattern memory_pattern = {"memory", begin, step, end};
