#!/usr/bin/env python3
"""sequence_fuzz.py — differential fuzzing of random AArch64 instruction sequences and small programs.

The JIT and the interpreter share one decoder and some semantic helpers, so `make verify` (JIT against interpreter)
cannot see a bug they share. This compares both engines with an independent reference, qemu-aarch64, on random
straight-line sequences, which is also where the JIT's register allocation, IR optimizer, peepholes and flag elision act.
With --programs a case is a small program instead: the same words inside nested loops, forward branches, early exits and leaf
calls, with loads, stores and atomics on a scratch buffer, and what --extras names:
  indirect  jump tables, calls through a pointer, calls inside a leaf and returns through any register
  faults    accesses to read-only, inaccessible and unmapped pages. The handler hashes the registers, PC, address and signal code it
            sees, then skips the instruction and changes a vector register and the flags, or opens the page and lets it run again.
            Most programs fault only in the runs that are compared, so that code which got hot without a fault meets one
  smc       code that rewrites its own instructions, with the cache maintenance Arm asks for, at once or after it got hot
  threads   (every third batch) two threads at the same shared cells: atomics, exclusives, spinlocks, Peterson's lock, messages
            with a barrier, acquire or address dependency. The outcome of a run doesn't depend on who comes first
  wild      (with faults) jumps to an address without code: misaligned, tagged, not executable or not mapped
The JIT runs each program --repeat times, enough to promote its blocks (2,048 entries), once alone and once beside an idle thread
(concurrent code is generated differently), and the first, the last and some runs between must all give the reference's result. Every
second batch turns tagged addresses on, as Android apps have them, and puts tags in its pointers: the JIT then checks each access.
Four more engines run each program less often, the first three with every run compared:
  jit-stops    plain translations (no quick start, no Carry) where one interpreter step in four returns without running its
               instruction, as when a stop request meets it (BIFROST_JIT_STOP_STEPS): the block must leave with the right state
  jit-regions  low thresholds, regions, copied loop bodies and an idle thread, with one step in eight stopped
  jit-signals  the same alone, with a signal every 100 microseconds whose handler changes the registers it may use
  jit-cache    the second of two runs that share a translation cache, so that its code comes from the disk

Instructions are random words from the three A64 encoding groups that neither access memory nor branch:
data processing (immediate), data processing (register) and scalar FP / Advanced SIMD. Register fields are biased
towards a few registers so instructions depend on each other; x28 is never named (it is the harness's base).
Half of the vector words are made from the rows of the decoder's tables, since random bits rarely make a word with many fixed ones.
Every word is first probed on its own, and only words that QEMU and Bifrost both execute enter the pool (words only
QEMU executes are listed as missing, not as mismatches). Words that the JIT leaves to an interpreter step are a group of their own ("steps"),
one word in seven with all three groups: a block can be left at such a step, and few words at random are one.
With --adb an Arm phone or board is the reference instead of QEMU, for all of this. It also repeats each program, which shows that the
programs of two threads are right on a CPU that reorders more than x86.

A case is a sequence of 1..--max-length pool words plus a random machine state: x0..x30, SP, NZCV, FPSR, FPCR (with
--fpcr: rounding mode, flush-to-zero, default NaN) and v0..v31 (integer patterns, FP16/32/64 special values).
A batch of cases is one static guest ELF (each case: load the state, run the sequence, store the state). It runs
under QEMU, the Bifrost JIT (with and without quick start) and the Bifrost interpreter, and every register is compared. A mismatch is classified
  jit       the JIT differs from QEMU (or between two runs of a program), the interpreter agrees with QEMU
  shared    both engines agree with each other and differ from QEMU
  split     JIT, interpreter and QEMU all differ
  signal    an engine raised a signal for a case the others ran (SIGALRM: it did not end)
then shrunk to the fewest instructions and simplest program that still mismatch, written to OUT/failures/*.json and summarized in
OUT/report.txt, grouped by the minimized sequence's shape. `--replay FILE` reruns one case and prints its
differences. Exit status: 0 when nothing mismatched, 1 otherwise. QEMU is a reference, not the Arm specification:
check a mismatch against the Arm pseudocode before calling it Bifrost's.
Known: with --fpcr a result that rounds up to the smallest normal number stays under flush-to-zero, where Arm gives zero ("shared").
Not covered: code that another thread changes, what a signal's handler sees of the program it interrupts (only that the program goes on
unharmed), stores that cross into a page that faults, memory orders that Arm allows and a run may or may not show, and with QEMU faults in
programs of two threads. A clean run is no proof: with the two fixes of FrostJIT 1.5.2 and 1.5.3 taken out, 3 of 480 programs failed.

Usage:
    python3 Scripts/Testing/sequence_fuzz.py [--emu PATH] [--seed N] [--batches N] [--cases N] [--max-length N]
                                             [--groups imm,reg,simd] [--fpcr] [--ignore-fpsr MASK] [--jobs N]
                                             [--programs] [--extras NAMES] [--repeat N] [--adb [SERIAL]]
    python3 Scripts/Testing/sequence_fuzz.py --replay build/sequence-fuzz/failures/0001.json
"""
import argparse
import collections
import concurrent.futures
import json
import os
import random
import re
import struct
import subprocess
import sys
import tempfile
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CROSS = ROOT / "Tools/aarch64-linux-musl-cross/bin"
PHONE = []     # adb and its serial number with --adb: an Arm device is the reference then, not QEMU

# A64 top-level encoding groups (Arm ARM, "A64 instruction set encoding", op0 = bits 28:25).
GROUPS = {
    "imm": (0x1C000000, 0x10000000),   # 100x: data processing, immediate
    "reg": (0x0E000000, 0x0A000000),   # x101: data processing, register
    "simd": (0x0E000000, 0x0E000000),  # x111: scalar FP and Advanced SIMD data processing
}
STEPS_GROUP = "steps"  # words of any of these that the JIT hands to the interpreter
# Rd, Rn, Ra/Rt2 and Rm: the only register fields in these groups.
REGISTER_SHIFTS = (0, 5, 10, 16)
BASE = 28  # holds the case's state block while the sequence runs

# struct fz_state in the guest: v[32][16], x[31], sp, nzcv, fpcr, fpsr, the seed of the scratch buffer's contents, and what the
# runner sets for a program: whether this run is compared, its scratch buffer, the shared cells, its own mailbox and the other thread's.
V_OFF, X_OFF = 0, 512
SP_OFF, NZCV_OFF, FPCR_OFF, FPSR_OFF, MEMORY_OFF = 760, 768, 776, 784, 792
LOOK_OFF, BUFFER_OFF, SHARED_OFF, OWN_OFF, OTHER_OFF = 800, 808, 816, 824, 832
STATE_SIZE = 848
SAVE_SIZE = 208    # the C caller's registers, behind a case's two states
FPSR_CUMULATIVE = 0x0800009F  # QC, IDC, IXC, UFC, OFC, DZC, IOC
IEEE_FLAGS = 0x9F  # IDC, IXC, UFC, OFC, DZC, IOC
FPCR_CHOICES = (0, 1 << 22, 2 << 22, 3 << 22, 1 << 24, 1 << 25, (1 << 24) | (1 << 25), (3 << 22) | (1 << 24))

PROGRAM_RUNS = 3000   # by the JIT: past the 2,048 entries after which it recompiles a block
HOT_RUNS = 800        # with the thresholds lowered
# For `sh -c CACHED sh EMULATOR PROGRAM ...`: runs a program twice with a translation cache of its own, beside the program, and shows the
# second run, which takes its code from there.
CACHED = ('d="$2.cache"; rm -rf "$d"; export BIFROST_JIT_DISK_CACHE=1 BIFROST_JIT_DISK_CACHE_DIR="$d" BIFROST_JIT_DISK_CACHE_DRAIN=1 '
          'BIFROST_JIT_DISK_CACHE_COMPACT_DELAY=0; "$@" > /dev/null 2>&1; "$@"; rm -rf "$d"')
MEMORY = 16384     # bytes of a program's scratch buffer; its two base registers start near the middle
GUARD = 16384      # behind it: a read-only page, one without access, an unmapped one and a plain one
# The cells two threads share, 8 bytes each, by what n runs make of them when one run adds d: "a" n * d, "w", "h" and "b" the same in
# the low 32, 16 and 8 bits, "x" d on odd runs (exclusive or), "s" the same as after one run, "0" always zero, "-" not compared.
CELLS = "aaww" "hbxx" "sss0" "0aa0" "aa-a" "a000" + "00000000" + "aa000000" "aa000000"
ADD, ADD32, ADD16, ADD8, XOR, OR, MAX, MIN, ERRORS = 0, 2, 4, 5, 6, 8, 9, 10, 11
LOCKS = (12, 15)              # each with two plain cells behind it
TURN, PETERSON = 18, 19       # Peterson's lock and its two plain cells
MAILBOXES = 32                # 8 cells for each thread: a counter, data written before it, the thread's flag in Peterson's lock
RUNNER = r"""
#define _GNU_SOURCE
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
enum { MEMORY = @MEMORY@, GUARD = @GUARD@, WORDS = (MEMORY + GUARD) / 8, PAGE = 4096, THREADS = 2, CELLS = sizeof("@CELLS@") - 1 };
enum { GUARDED = 1, ALWAYS = 2, RETRY = 4 };   /* fz_info.guard */
struct fz_state { uint8_t v[32][16]; uint64_t x[31], sp, nzcv, fpcr, fpsr, memory, look, buffer, shared, own, other, unused; };
struct fz_case { struct fz_state in, out; uint64_t save[@SAVE@ / 8]; };
struct fz_info { uint32_t guard, threads, sites, first_site; };
struct fz_site { uint32_t *at; uint32_t words[2]; };
extern struct fz_case fz_cases[];
extern void (*const fz_entries[])(struct fz_case *);
extern const struct fz_info fz_info[];
extern const struct fz_site fz_sites[];
extern const uint32_t fz_count, fz_tagged;
extern uint8_t fz_text[], fz_text_end[];
extern uint64_t fz_memory[THREADS][WORDS];
extern uint64_t fz_shared[];
struct fault { uint64_t pc, at, code, x, v; };
struct worker {
    struct fz_case *c;
    uint64_t *memory;
    uint32_t id, guard, look, running, closed, faults, hf;
    struct fault log[8];
    sigjmp_buf trap;
};
static struct worker workers[THREADS];
static struct fz_case copies[THREADS];
static __thread struct worker *self;
static uint32_t runs, current, changed, every;
static int dump = -1;
static pthread_barrier_t barrier;
static void *idle(void *unused) { for (;;) pause(); return unused; }
static uint32_t fnv(uint32_t h, const void *data, size_t size) {
    const uint8_t *p = data;
    for (size_t i = 0; i < size; ++i) h = (h ^ p[i]) * 16777619u;
    return h;
}
static uint64_t fill(uint32_t word, uint64_t seed) {  /* small values, edges and noise */
    uint64_t z = (word + 1) * 0x9e3779b97f4a7c15ull + seed * 0xd1342543de82ef95ull;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    z ^= z >> 31;
    return (z & 3) == 0 ? z >> 58 : (z & 3) == 1 ? (uint64_t)((int64_t)z >> (z >> 58)) : z;
}
static uint64_t seed_of(const struct worker *w) { return w->c->in.memory + w->id; }
static uint8_t *guard_page(const struct worker *w, uint32_t page) { return (uint8_t *)w->memory + MEMORY + page * PAGE; }
static void open_page(struct worker *w, uint32_t page) {
    if (!(w->closed & 1u << page)) return;
    w->closed &= ~(1u << page);
    if (page != 2) { mprotect(guard_page(w, page), PAGE, PROT_READ | PROT_WRITE); return; }
    mmap(guard_page(w, page), PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    for (uint32_t i = (MEMORY + page * PAGE) / 8, end = i + PAGE / 8; i < end; ++i) w->memory[i] = fill(i, seed_of(w));
}
static void open_guard(struct worker *w) { for (uint32_t page = 0; page < 3; ++page) open_page(w, page); }
static void close_guard(struct worker *w) {
    if (!(w->closed & 1)) mprotect(guard_page(w, 0), PAGE, PROT_READ);
    if (!(w->closed & 2)) mprotect(guard_page(w, 1), PAGE, PROT_NONE);
    if (!(w->closed & 4)) munmap(guard_page(w, 2), PAGE);
    w->closed = 7;
}
struct fp_context { uint32_t magic, size, fpsr, fpcr; uint8_t v[32][16]; };
static struct fp_context *fp_of(mcontext_t *m) {
    for (uint8_t *p = (uint8_t *)m->__reserved; ((uint32_t *)p)[0]; p += ((uint32_t *)p)[1])
        if (((uint32_t *)p)[0] == 0x46508001) return (struct fp_context *)p;
    return 0;
}
static void on_signal(int sig, siginfo_t *info, void *context) {
    mcontext_t *m = &((ucontext_t *)context)->uc_mcontext;
    struct worker *w = self;
    uint64_t at = (uint64_t)info->si_addr << 8 >> 8, offset = at - (uint64_t)w->memory - MEMORY;
    struct fp_context *fp = fp_of(m);
    if ((sig == SIGSEGV || sig == SIGBUS) && w->guard && w->running && offset < GUARD && fp) {
        int fetch = (m->pc << 8 >> 8) == at;
        if (w->look) {   /* everything the program could see here */
            uint64_t rest[] = {m->sp, m->pc, m->pstate & 0xf0000000, fp->fpsr & 1u << 27, offset, info->si_code, sig};
            uint32_t hx = fnv(fnv(2166136261u, m->regs, sizeof(m->regs)), rest, sizeof(rest)), hv = fnv(2166136261u, fp->v, sizeof(fp->v));
            if (w->faults < 8) w->log[w->faults] = (struct fault){m->pc, offset, info->si_code | sig << 8, hx, hv};
            ++w->faults;
            w->hf = fnv(fnv(w->hf, &hx, 4), &hv, 4);
        }
        if (fetch) m->pc = m->regs[30];
        else if (w->guard & RETRY) { open_page(w, offset / PAGE); return; }
        else m->pc += 4;
        m->pstate ^= 0x60000000;     /* what a handler changes must arrive: no program has a loop that rests on these */
        fp->v[at >> 3 & 31][at & 15] ^= 0x81;
        return;
    }
    if (fz_info[current].threads > 1) {   /* the other thread can't be stopped */
        char line[64];
        write(1, line, snprintf(line, sizeof(line), "%u %d 0 0 0 0 0 0 0 0\n", current, sig));
        _exit(3);
    }
    siglongjmp(w->trap, sig);
}
struct result { uint32_t hx, hv, hm, hf, hs; uint64_t nzcv, fpsr; };
static const char cells[] = "@CELLS@";
static uint64_t cell_start[CELLS], cell_once[CELLS];
static struct result summarize(void) {
    struct result r = {2166136261u, 2166136261u, 0, 0, 2166136261u, 0, 0};
    uint64_t h = 0;
    for (uint32_t t = 0; t < fz_info[current].threads; ++t) {
        const struct fz_state *o = &workers[t].c->out;
        r.hx = fnv(fnv(r.hx, o->x, sizeof(o->x)), &o->sp, sizeof(o->sp));
        r.hv = fnv(r.hv, o->v, sizeof(o->v));
        r.nzcv = r.nzcv << 4 ^ o->nzcv; r.fpsr |= o->fpsr;
        for (uint32_t i = 0; i < WORDS; ++i) h = (h ^ workers[t].memory[i]) * 0x100000001b3ull + (h >> 47);
        r.hf = r.hf * 31 + workers[t].hf + workers[t].faults;
    }
    r.hm = h ^ (h >> 32);
    for (uint32_t i = 0; i < CELLS; ++i) if (cells[i] != '-') r.hs = fnv(r.hs, &fz_shared[i], 8);
    return r;
}
static void print_state(uint32_t run) {
    char at[16] = "", by[8] = "";
    if (run) snprintf(at, sizeof(at), "@%u", run);
    for (uint32_t t = 0; t < fz_info[current].threads; ++t) {
        const struct worker *w = &workers[t];
        const struct fz_state *o = &w->c->out;
        if (t) snprintf(by, sizeof(by), "t%u.", t);
        for (int r = 0; r < 31; ++r) printf("%sx%d%s %016llx\n", by, r, at, (unsigned long long)o->x[r]);
        printf("%ssp%s %016llx\n%snzcv%s %016llx\n", by, at, (unsigned long long)o->sp, by, at, (unsigned long long)o->nzcv);
        printf("%sfpcr%s %016llx\n%sfpsr%s %016llx\n", by, at, (unsigned long long)o->fpcr, by, at, (unsigned long long)o->fpsr);
        for (int r = 0; r < 32; ++r) {
            printf("%sv%d%s ", by, r, at);
            for (int b = 15; b >= 0; --b) printf("%02x", o->v[r][b]);
            printf("\n");
        }
        for (uint32_t i = 0; i < WORDS; ++i)
            if (w->memory[i] != fill(i, seed_of(w))) printf("%sm%u%s %016llx\n", by, i * 8, at, (unsigned long long)w->memory[i]);
        printf("%sfaults%s %u\n", by, at, w->faults);
        for (uint32_t i = 0; i < w->faults && i < 8; ++i)
            printf("%sfault%u%s pc=%llx,guard+%llx,code=%llx,x=%08llx,v=%08llx\n", by, i, at, (unsigned long long)w->log[i].pc, (unsigned long long)w->log[i].at,
                   (unsigned long long)w->log[i].code, (unsigned long long)w->log[i].x, (unsigned long long)w->log[i].v);
    }
    for (uint32_t i = 0; i < CELLS; ++i)
        if (cells[i] != '-' && fz_info[current].threads > 1) printf("cell%u%s %016llx\n", i, at, (unsigned long long)fz_shared[i]);
}
static void check_cells(uint32_t run, uint32_t n) {  /* after n runs since they were set */
    for (uint32_t i = 0; i < CELLS; ++i) {
        uint64_t one = cell_once[i], start = cell_start[i], want = one;
        uint64_t mask = cells[i] == 'w' ? 0xffffffff : cells[i] == 'h' ? 0xffff : cells[i] == 'b' ? 0xff : ~0ull;
        if (cells[i] == '-') continue;
        if (strchr("awhb", cells[i])) want = (start & ~mask) | ((start + n * (one - start)) & mask);
        if (cells[i] == 'x' && !(n & 1)) want = start;
        if (fz_shared[i] == want) continue;
        changed = run;
        if (dump >= 0) printf("cell%u_after_%u_runs is_%llx_not_%llx\n", i, n, (unsigned long long)fz_shared[i], (unsigned long long)want);
    }
}
static void begin_look(uint32_t run, uint32_t since) {
    const struct fz_info *info = &fz_info[current];
    if (info->threads > 1) {
        if (run) check_cells(run, since);
        for (uint32_t i = 0; i < CELLS; ++i) fz_shared[i] = cell_start[i] = strchr("awhbxs", cells[i]) && i < @MAILBOXES@ ? fill(i, workers[0].c->in.memory ^ 99) : 0;
    }
    for (uint32_t i = info->first_site; i < info->first_site + info->sites; ++i) {
        memcpy(fz_sites[i].at, fz_sites[i].words, 8);
        __builtin___clear_cache((char *)fz_sites[i].at, (char *)(fz_sites[i].at + 2));
    }
}
static struct result first;
static volatile uint32_t ticks;
static void on_tick(int sig) {   /* a signal from outside: leaves nothing as it was, and the program must not notice */
    ++ticks;
    __asm__ volatile("msr nzcv, %0; msr fpcr, %1" : : "r"(0xf0000000ull), "r"(3ull << 22) : "cc");
    __asm__ volatile("@SCRAMBLE@" : : : @SCRAMBLED@);
}
static void end_look(uint32_t run) {
    struct result now = summarize();
    if (dump >= 0 && (!run || memcmp(&now, &first, sizeof(now)))) print_state(run);
    if (!run) { first = now; memcpy(cell_once, fz_shared, sizeof(cell_once)); }
    else if (memcmp(&now, &first, sizeof(now))) changed = run;
}
static void meet(void) { if (fz_info[current].threads > 1) pthread_barrier_wait(&barrier); }
static void run_case(struct worker *w) {
    uint32_t since = 0;
    for (uint32_t run = 0; run < runs; ++run) {
        int look = every || run < 2 || run + 1 == runs || run % 512 == 0;
        w->c->in.look = w->look = look;
        if (look) {
            meet();
            if (!w->id) begin_look(run, since);
            meet();
            if (changed) break;
            since = 0;
            w->faults = 0; w->hf = 2166136261u;
        }
        if (look || fz_info[current].threads > 1) {   /* two threads: every run alike, for check_cells */
            open_guard(w);
            for (uint32_t i = 0; i < WORDS; ++i) w->memory[i] = fill(i, seed_of(w));
        }
        if (w->guard && (look || w->guard & ALWAYS)) close_guard(w);
        else open_guard(w);
        w->running = 1;
        fz_entries[current](w->c);
        w->running = 0;
        ++since;
        if (!look) continue;
        open_guard(w);
        meet();
        if (!w->id) end_look(run);
        meet();
        if (changed) break;
    }
}
static void prepare(uint32_t id) {
    struct worker *w = &workers[id];
    w->id = id; w->memory = fz_memory[id]; w->guard = fz_info[current].guard; w->running = 0;
    w->c = id ? &copies[id] : &fz_cases[current];
    if (id) *w->c = fz_cases[current];
    w->c->in.buffer = (uint64_t)w->memory; w->c->in.shared = (uint64_t)fz_shared;
    w->c->in.own = (uint64_t)&fz_shared[@MAILBOXES@ + 8 * id]; w->c->in.other = (uint64_t)&fz_shared[@MAILBOXES@ + 8 * !id];
}
static void own_stack(void *stack, size_t size) {  /* a program's SP is any number */
    stack_t ss = {.ss_sp = stack, .ss_size = size, .ss_flags = 0};
    sigaltstack(&ss, 0);
}
static void *second_thread(void *unused) {
    static uint8_t alt[65536];
    own_stack(alt, sizeof(alt));
    if (fz_tagged) prctl(55, 1, 0, 0, 0);
    self = &workers[1];
    run_case(self);
    return unused;
}
int main(int argc, char **argv) {  /* [case to dump, or -1] [runs of each case] [idle thread] [compare every run] [microseconds between signals] */
    static uint8_t alt[65536];
    static const int signals[] = {SIGILL, SIGSEGV, SIGBUS, SIGALRM};
    own_stack(alt, sizeof(alt));
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_ONSTACK | SA_NODEFER | SA_SIGINFO;
    for (int i = 0; i < 4; ++i) sigaction(signals[i], &sa, 0);
    setvbuf(stdout, 0, _IOLBF, 0);  /* a case that kills the process stays visible */
    dump = argc > 1 ? atoi(argv[1]) : -1;
    runs = argc > 2 ? atoi(argv[2]) : 1;
    if (fz_tagged) prctl(55 /* PR_SET_TAGGED_ADDR_CTRL */, 1 /* PR_TAGGED_ADDR_ENABLE */, 0, 0, 0);
    pthread_t thread;
    if (argc > 3 && atoi(argv[3])) pthread_create(&thread, 0, idle, 0);
    every = argc > 4 && atoi(argv[4]);
    if (argc > 5 && atoi(argv[5])) {
        timer_t timer;
        struct sigevent event = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGUSR1};
        struct itimerspec period = {{0, atoi(argv[5]) * 1000l}, {0, atoi(argv[5]) * 1000l}};
        sa.sa_handler = on_tick;
        sa.sa_flags = SA_ONSTACK | SA_RESTART;
        sigaction(SIGUSR1, &sa, 0);
        if (timer_create(CLOCK_MONOTONIC, &event, &timer) || timer_settime(timer, 0, &period, 0)) return 2;
    }
    pthread_barrier_init(&barrier, 0, THREADS);
    self = &workers[0];
    for (current = 0; current < fz_count; ++current) {
        if (dump >= 0 && current != (uint32_t)dump) continue;
        const struct fz_info *info = &fz_info[current];
        for (uint32_t t = 0; t < info->threads; ++t) prepare(t);
        changed = 0;  /* the first run that did not repeat run 0's result, or 0 */
        if (info->sites) mprotect(fz_text, fz_text_end - fz_text, PROT_READ | PROT_WRITE | PROT_EXEC);
        int sig = sigsetjmp(self->trap, 1);
        if (sig) {
            __asm__ volatile("msr fpcr, xzr");
            open_guard(self);
            printf("%u %d 0 0 0 0 0 0 0 0\n", current, sig);
        } else {
            alarm(20);
            if (info->threads > 1) pthread_create(&thread, 0, second_thread, 0);
            run_case(self);
            if (info->threads > 1) pthread_join(thread, 0);
            alarm(0);
            if (dump >= 0) printf("changed_in_run %u\n", changed);
            else printf("%u 0 %08x %08x %llx %llx %08x %08x %08x %u\n", current, first.hx, first.hv, (unsigned long long)first.nzcv,
                        (unsigned long long)first.fpsr, first.hm, first.hf, first.hs, changed);
        }
        if (info->sites) mprotect(fz_text, fz_text_end - fz_text, PROT_READ | PROT_EXEC);
    }
    if (argc > 5) fprintf(stderr, "signals %u\n", ticks);
    return 0;
}
"""
SCRAMBLED = ["x%d" % r for r in range(1, 18)] + ["v%d" % r for r in range(32)]
for name, value in (("MEMORY", MEMORY), ("GUARD", GUARD), ("CELLS", CELLS), ("SAVE", SAVE_SIZE), ("MAILBOXES", MAILBOXES),
                    ("SCRAMBLE", "; ".join("mov %s, #-%d" % (r, i + 2) if r[0] == "x" else "movi %s.16b, #0x5a" % r for i, r in enumerate(SCRAMBLED))),
                    ("SCRAMBLED", ", ".join('"%s"' % r for r in SCRAMBLED))):
    RUNNER = RUNNER.replace("@%s@" % name, str(value))

# FP values that sit on the edges of the conversions, comparisons and NaN rules.
F16 = (0x0000, 0x8000, 0x3c00, 0xbc00, 0x7c00, 0xfc00, 0x7e00, 0x7d01, 0xfe01, 0x0001, 0x03ff, 0x7bff, 0x3555, 0x5640)
F32 = (0x00000000, 0x80000000, 0x3f800000, 0xbf800000, 0x7f800000, 0xff800000, 0x7fc00000, 0x7fa00001, 0xffc00123,
       0x00000001, 0x007fffff, 0x7f7fffff, 0x4b000001, 0x3effffff, 0x4f000000, 0xcf000000, 0x5f000000, 0x3f000000)
F64 = (0x0000000000000000, 0x8000000000000000, 0x3ff0000000000000, 0xbff0000000000000, 0x7ff0000000000000,
       0xfff0000000000000, 0x7ff8000000000000, 0x7ff4000000000001, 0xfff8000000000123, 0x0000000000000001,
       0x000fffffffffffff, 0x7fefffffffffffff, 0x4330000000000001, 0x43e0000000000000, 0xc3e0000000000000,
       0x41e0000000000000, 0x3fe0000000000000, 0x3fdfffffffffffff)
INT_EDGES = (0, 1, 0xffffffffffffffff, 0x7fffffffffffffff, 0x8000000000000000, 0x7fffffff, 0x80000000, 0xffffffff,
             0xffffffff80000000, 0x7fff, 0x8000, 0xffff, 0x7f, 0x80, 0xff, 0x100000000)


def random_x(rng, values):
    roll = rng.random()
    if roll < 0.30:
        return rng.getrandbits(64)
    if roll < 0.45:
        return rng.randrange(-256, 256) & (2 ** 64 - 1)
    if roll < 0.62:
        return rng.choice(INT_EDGES)
    if roll < 0.72:
        return 1 << rng.randrange(64)
    if roll < 0.85 and values:
        return rng.choice(values)  # the same value in two registers: equal operands, aliasing in folds
    value = rng.getrandbits(32)
    return value | (0xffffffff00000000 if value >> 31 and rng.random() < 0.5 else 0)


def random_v(rng):
    kind = rng.randrange(6)
    if kind == 0:
        return rng.getrandbits(128).to_bytes(16, "little")
    if kind == 1:
        return b"".join(struct.pack("<H", rng.choice(F16)) for _ in range(8))
    if kind == 2:
        return b"".join(struct.pack("<I", rng.choice(F32) if rng.random() < 0.8 else rng.getrandbits(32))
                        for _ in range(4))
    if kind == 3:
        return b"".join(struct.pack("<Q", rng.choice(F64) if rng.random() < 0.8 else rng.getrandbits(64))
                        for _ in range(2))
    if kind == 4:
        return b"".join(struct.pack("<Q", rng.choice(INT_EDGES)) for _ in range(2))
    return b"".join(struct.pack("<B", rng.choice((0, 1, 0x7f, 0x80, 0xff))) for _ in range(16))


def random_state(rng, fpcr):
    xs = []
    for _ in range(31):
        xs.append(random_x(rng, xs))
    return {
        "x": xs,
        "sp": random_x(rng, xs),
        "nzcv": rng.randrange(16) << 28,
        "fpcr": rng.choice(FPCR_CHOICES) if fpcr else 0,
        "fpsr": rng.getrandbits(32) & FPSR_CUMULATIVE if rng.random() < 0.3 else 0,
        "v": [random_v(rng).hex() for _ in range(32)],
    }


def pick_register(rng):
    roll = rng.random()
    if roll < 0.6:
        return rng.randrange(8)
    if roll < 0.85:
        return rng.choice([r for r in range(8, 31) if r != BASE])
    return 31


def simd_rows():
    """(mask, value) of the vector instructions the decoder's tables name, and of the SHA ones, which have no table."""
    rows = [(0xFFE08C00, 0x5E000000), (0xFFFE0C00, 0x5E280800),                           # SHA-1 and SHA-256
            (0xFFE0B000, 0xCE608000), (0xFFFFF000, 0xCEC08000),                           # SHA-512, RAX1
            (0xFF808000, 0xCE000000), (0xFFE00000, 0xCE800000)]                           # EOR3, BCAX, XAR
    for name, column in (("simd_dp.txt", 1), ("native_simd.txt", 2), ("fp_fixconv.txt", 1)):
        for line in (ROOT / "External/frostjit/Tools/CodeGen" / name).read_text().splitlines():
            fields = line.split("#")[0].split()
            if fields:
                rows.append((int(fields[column], 16), int(fields[column + 1], 16)))
    return rows


SIMD_ROWS = simd_rows()


def random_word(rng, group):
    mask, value = GROUPS[group]
    if group == "simd" and rng.random() < 0.5:    # bits at random hardly ever make an instruction with many fixed ones
        mask, value = rng.choice(SIMD_ROWS)
    word = (rng.getrandbits(32) & ~mask) | value
    for shift in REGISTER_SHIFTS:
        field = (word >> shift) & 31
        if rng.random() < 0.85 or field == BASE:
            word = (word & ~(31 << shift)) | (pick_register(rng) << shift)
    return word


# A case's code is a list of items, each a list that JSON can keep:
#   ["w", word]                              an instruction of the pool
#   ["t", text]                              assembly: a memory access, or several lines split by ";"
#   ["if", test, body, other]                `test` (up to its label) skips body, and other runs instead
#   ["loop", form, counter, count, body]     LOOPS[form]
#   ["exit", test]                           leaves the innermost loop, or returns from a leaf, when `test` holds
#   ["call", body, way back]                 bl to a leaf, which returns by one of RETURNS
#   ["save", register, body]                 in a leaf: its return address is in `register` meanwhile, so that body can call
#   ["switch", form, how, selector, target, table, bodies]   a jump through SELECT[form] to one of 2 or 4 bodies, or `how` = blr: to leaves
#   ["wild", register, text]                 `text` puts an address without code in the register, and blr goes there
#   ["site", number, word, word]             two instructions that a patch may replace, or replace by a branch over the second
#   ["patch", number, when, selector, value, address, [old, new]]   writes one of two pairs of words to that site, by the selector's lowest
#                                            bit; `when` = look: only in the runs that are compared, so that it meets code that is hot
#   ["set", register, value]                 what is left of a loop's counter when shrinking removes the loop
# {c} is the counter, {n} the count, {k} log2 of the count, {top}, {test} and {end} the labels. Each form ends whatever the body
# does, because nothing in it writes the counter.
LOOPS = {
    "subs": ("mov x{c}, #{n}; {top}:", "subs x{c}, x{c}, #1; b.ne {top}"),
    "subs32": ("mov w{c}, #{n}; {top}:", "subs w{c}, w{c}, #1; b.gt {top}"),
    "cbnz": ("mov x{c}, #{n}; {top}:", "sub x{c}, x{c}, #1; cbnz x{c}, {top}"),
    "cbnz32": ("mov w{c}, #{n}; {top}:", "sub w{c}, w{c}, #1; cbnz w{c}, {top}"),
    "up": ("mov x{c}, #0; {top}:", "add x{c}, x{c}, #1; cmp x{c}, #{n}; b.lo {top}"),
    "up32": ("mov w{c}, #0; {top}:", "add w{c}, w{c}, #1; cmp w{c}, #{n}; b.ne {top}"),
    "bit": ("mov x{c}, #0; {top}:", "add x{c}, x{c}, #1; tbz x{c}, #{k}, {top}"),
    "while": ("mov x{c}, #{n}; {top}: cbz x{c}, {end}", "sub x{c}, x{c}, #1; b {top}"),
    "for": ("mov x{c}, #0; b {test}; {top}:", "add x{c}, x{c}, #1; {test}: cmp x{c}, #{n}; b.lt {top}"),
}
RETURNS = ("ret", "ret", "br x30", "mov x{r}, x30; ret x{r}", "mov x{r}, x30; br x{r}")
# {t} becomes the address, {u} is spare, {s} selects; {table} is followed by {n} entries.
SELECT = {
    "offsets": ("and x{t}, x{s}, #{m}; adr x{u}, {table}; ldrsw x{t}, [x{u}, x{t}, lsl #2]; add x{t}, x{u}, x{t}", ".word {to} - {table}"),
    "pointers": ("and x{t}, x{s}, #{m}; adr x{u}, {table}; ldr x{t}, [x{u}, x{t}, lsl #3]", ".quad {to}"),
    "computed": ("and x{t}, x{s}, #{m}; adr x{u}, {table}; add x{t}, x{u}, x{t}, lsl #2", "b {to}"),
}
NOP, SKIP = 0xD503201F, 0x14000002     # b .+8
EXTRAS = ("indirect", "faults", "smc", "threads", "wild")
ARCH = ".arch armv8.5-a"    # for the assembler: the atomics
CONDITIONS = ("eq", "ne", "hs", "lo", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le")
SCALARS = (("ldr", "x", 8), ("ldr", "w", 4), ("ldrh", "w", 2), ("ldrb", "w", 1), ("ldrsw", "x", 4), ("ldrsh", "x", 2), ("ldrsh", "w", 2),
           ("ldrsb", "x", 1), ("ldrsb", "w", 1), ("str", "x", 8), ("str", "w", 4), ("strh", "w", 2), ("strb", "w", 1),
           ("ldr", "q", 16), ("ldr", "d", 8), ("ldr", "s", 4), ("ldr", "h", 2), ("ldr", "b", 1),
           ("str", "q", 16), ("str", "d", 8), ("str", "s", 4), ("str", "h", 2), ("str", "b", 1))
PAIRS = (("ldp", "x", 8), ("ldp", "w", 4), ("ldpsw", "x", 4), ("ldp", "d", 8), ("ldp", "q", 16), ("ldp", "s", 4),
         ("stp", "x", 8), ("stp", "w", 4), ("stp", "d", 8), ("stp", "q", 16), ("stp", "s", 4))
MAX_ITERATIONS = 128   # of a program's loops, multiplied: with STEPS this keeps every access inside the buffer
STEPS = 3              # accesses of a program that move their base, by 16 bytes at most


def random_test(rng):
    roll = rng.random()
    if roll < 0.5:
        return "b." + rng.choice(CONDITIONS)
    register = rng.choice([r for r in range(31) if r != BASE]) if rng.random() < 0.4 else rng.randrange(8)
    if roll < 0.8:
        return "%s %s%d," % (rng.choice(("cbz", "cbnz")), rng.choice("xw"), register)
    return "%s x%d, #%d," % (rng.choice(("tbz", "tbnz")), register, rng.randrange(64))


class Program:
    """One random program. bases[0] stays put and is 16-byte aligned, which atomics need; bases[1] may move."""
    def __init__(self, rng, pool, groups, max_length, extras=()):
        self.rng, self.pool, self.groups, self.extras = rng, pool, groups, extras
        self.bases = rng.sample([r for r in range(30) if r != BASE], 2)
        self.offset = 16 * rng.randrange(4)     # of bases[0], from the middle of the buffer
        self.steps = STEPS
        self.guard = None     # what a fault does, once the program has an access that can: always or only in compared runs, skipped or retried
        self.modes = rng.random() < 0.25, rng.random() < 0.35
        self.sites, self.patches = [], []
        self.items = self.block(max_length, set(self.bases), [], MAX_ITERATIONS, False)
        self.settle_patches()

    def block(self, length, fixed, counters, budget, leaf):
        """`fixed`: registers nothing here may write (bases, the counters around it, a leaf's return address)."""
        return [self.item(length, fixed, counters, budget, leaf) for _ in range(self.rng.randint(1, length))]

    def free(self, fixed, count):
        return self.rng.sample([r for r in range(30) if r != BASE and r not in fixed], count)

    def item(self, length, fixed, counters, budget, leaf):
        rng, inner = self.rng, length // 2    # each level is half as long, which also ends the nesting
        roll = rng.random() if inner else 1
        if roll < 0.14 and budget > 1 and len(counters) < 3:
            free = [r for r in range(30) if r != BASE and r not in fixed]
            counter = rng.choice([r for r in free if r < 8] or free) if rng.random() < 0.5 else rng.choice(free)
            count = min(budget, rng.choice((1, 2, 3, rng.randint(4, 40))))
            form = rng.choice(list(LOOPS))
            if form == "bit":
                count = 1 << (count.bit_length() - 1)
            fixed, counters = fixed | {counter}, counters + [counter]
            if rng.random() < 0.5:   # one block that jumps to itself: the JIT's self-loops
                body = [self.simple(fixed, counters, budget // count) for _ in range(rng.randint(1, length))]
            else:
                body = self.block(inner, fixed, counters, budget // count, leaf)
            return ["loop", form, counter, count, body]
        if roll < 0.24:
            return ["if", random_test(rng), self.block(inner, fixed, counters, budget, leaf),
                    self.block(inner, fixed, counters, budget, leaf) if rng.random() < 0.3 else []]
        if roll < 0.28 and not leaf:
            return self.call(inner, fixed, counters, budget)
        if roll < 0.31 and (counters or leaf):
            return ["exit", random_test(rng)]
        if "indirect" in self.extras and len(fixed) < 12:
            if roll < 0.35:
                return self.switch(rng.choice(("br", "br", "ret")), inner, fixed, counters, budget, leaf)
            if roll < 0.38 and not leaf:
                return self.switch("blr", inner, fixed, counters, budget, leaf)
            if roll < 0.42 and leaf and length > 3:
                save, = self.free(fixed, 1)
                inside = fixed | {save}
                return ["save", save, [self.call(inner, inside, counters, budget) if rng.random() < 0.5 else
                                       self.switch("blr", inner, inside, counters, budget, leaf)]]
        return self.simple(fixed, counters, budget)

    def call(self, inner, fixed, counters, budget):
        return ["call", self.block(inner, fixed | {30}, counters, budget, True), self.way_back(fixed | {30})]

    def way_back(self, fixed):
        return self.rng.choice(RETURNS).format(r=self.free(fixed, 1)[0]) if "indirect" in self.extras else "ret"

    def switch(self, how, inner, fixed, counters, budget, leaf):
        rng = self.rng
        target, table = self.free(fixed, 2)
        selector = rng.choice(counters) if counters and rng.random() < 0.6 else rng.randrange(8)
        if how == "blr":
            fixed, leaf = fixed | {30}, True
        bodies = [self.block(max(1, inner // 2), fixed, counters, budget, leaf) for _ in range(rng.choice((2, 4)))]
        return ["switch", rng.choice(list(SELECT)), how, selector, target, table, bodies]

    def word(self, fixed):
        while True:
            word = self.rng.choice(self.pool[self.rng.choice(self.groups)])
            if word & 31 not in fixed:    # Rd is the only register these groups write
                return word

    def simple(self, fixed, counters, budget):
        rng, times = self.rng, MAX_ITERATIONS // budget
        roll = rng.random()
        if roll < 0.3:
            roll = rng.random()
            if "faults" in self.extras and roll < 0.12 and times <= 16:
                return self.fault(fixed, counters)
            if "threads" in self.extras and roll > 0.75:
                return ["t", self.shared(fixed)]
            return ["t", self.access(fixed, counters)]
        if "smc" in self.extras and roll > 0.965:
            if rng.random() < 0.5:
                self.sites.append((["site", len(self.sites), self.word(fixed), self.word(fixed)], fixed))
                return self.sites[-1][0]
            if times <= 16:
                when = "look" if times > 4 or rng.random() < 0.5 else "always"
                self.patches.append(["patch", None, when, rng.choice(counters) if counters else rng.randrange(8), *self.free(fixed, 2), None])
                return self.patches[-1]
        return ["w", self.word(fixed)]

    def settle_patches(self):
        """Which site each patch writes, and what: known only now, since the site may come later in the program."""
        if self.patches and not self.sites:
            fixed = {*self.bases, *self.free(set(self.bases), 1)}
            self.sites.append((["site", 0, self.word(fixed), self.word(fixed)], fixed))
            self.items.append(self.sites[0][0])
        for patch in self.patches:
            site, fixed = self.rng.choice(self.sites)
            patch[1] = site[1]
            patch[-1] = [self.rng.choice(([self.word(fixed), self.word(fixed)], [self.rng.choice((SKIP, NOP)), self.word(fixed)],
                                          [self.word(fixed), site[3]], site[2:])) for _ in range(2)]

    def fault(self, fixed, counters):
        """An access to one of the guarded pages, or a jump there."""
        rng, page = self.rng, self.rng.randrange(3)
        self.guard = self.modes
        base, = self.free(fixed, 1)
        near = "add x%d, x%d, #%d, lsl #12" % (base, self.bases[0], MEMORY // 2 // 4096 + page)
        if "wild" in self.extras and 30 not in fixed and base != 30 and rng.random() < 0.15:
            return ["wild", base, "%s; add x%d, x%d, #%d" % (near, base, base, 4 * rng.randrange(900) + (2 if rng.random() < 0.2 else 0))]
        if rng.random() < 0.15:    # one register, half of it on the page before; no stores: a CPU may write that half before the fault
            name, kind, size = rng.choice([s for s in SCALARS if s[2] > 1 and s[0].startswith("ld")])
            register = rng.randrange(32) if kind not in "xw" else self.free(fixed | {base}, 1)[0]
            return ["t", "%s; sub x%d, x%d, #%d; %s %s%d, [x%d]" % (near, base, base, self.offset + rng.randrange(1, size), name, kind, register, base)]
        return ["t", "%s; add x%d, x%d, #512; %s" % (near, base, base, self.access(fixed | {base}, counters, base))]

    def shared(self, fixed):
        """What two threads do to the shared cells at once. The result of a run doesn't depend on who comes first: the registers that saw
        another thread's work are cleared, and the flags set."""
        rng = self.rng
        p, a, b, c, d = self.free(fixed, 5)
        names = {"p": p, "a": a, "b": b, "c": c, "d": d, "k": rng.randrange(1, 65536), "look": LOOK_OFF, "own": OWN_OFF, "other": OTHER_OFF,
                 "errors": 8 * ERRORS, "turn": 8 * TURN, "shared": SHARED_OFF}
        at = "ldr x{p}, [x28, #{shared}]; add x{p}, x{p}, #%d; mov x{a}, #{k}; "
        clear = "; mov x{a}, #0; mov x{b}, #0; mov x{c}, #0; mov x{d}, #0; cmp xzr, xzr"
        order, load, store = rng.choice(("", "a", "l", "al")), rng.choice(("ldxr", "ldaxr")), rng.choice(("stxr", "stlxr"))
        roll = rng.random()
        if roll < 0.35:
            cell, size, suffix = rng.choice(((ADD, "x", ""), (ADD + 1, "x", ""), (ADD32, "w", ""), (ADD32 + 1, "w", ""), (ADD16, "w", "h"), (ADD8, "w", "b")))
            text = at % (8 * cell) + rng.choice((
                "ldadd%s%s %s{a}, %s{b}, [x{p}]" % (order, suffix, size, size),
                "stadd%s %s{a}, [x{p}]" % (suffix, size),
                "1: %s%s %s{b}, [x{p}]; add %s{b}, %s{b}, %s{a}; %s%s w{c}, %s{b}, [x{p}]; cbnz w{c}, 1b" % (
                    load, suffix, size, size, size, size, store, suffix, size),
                "1: ldr%s %s{b}, [x{p}]; add %s{c}, %s{b}, %s{a}; mov %s{d}, %s{b}; cas%s%s %s{d}, %s{c}, [x{p}]; cmp %s{d}, %s{b}; b.ne 1b" % (
                    suffix, size, size, size, size, size, size, order, suffix, size, size, size, size)))
        elif roll < 0.45:
            cell, name = rng.choice(((XOR, "ldeor"), (XOR + 1, "ldeor"), (OR, "ldset"), (MAX, "ldsmax"), (MIN, "ldumin")))
            text = at % (8 * cell) + "%s%s x{a}, x{b}, [x{p}]" % (name, order)
        elif roll < 0.65:
            take = rng.choice(("mov w{c}, #1; 1: swpa w{c}, w{d}, [x{p}]; cbz w{d}, 2f; yield; b 1b; 2:",
                               "mov w{c}, #1; 1: ldaxr w{d}, [x{p}]; cbnz w{d}, 1b; stxr w{d}, w{c}, [x{p}]; cbnz w{d}, 1b",
                               "mov w{c}, #1; 1: mov w{d}, wzr; casa w{d}, w{c}, [x{p}]; cbnz w{d}, 1b"))
            text = at % (8 * rng.choice(LOCKS)) + take + "; " + self.plain_sum(8) + "; " + rng.choice(
                ("stlr wzr, [x{p}]", "dmb ish; str wzr, [x{p}]", "swpl wzr, w{d}, [x{p}]"))
        elif roll < 0.80:    # Peterson's lock: broken as soon as a load passes an earlier store, or the turn the flag
            enter = rng.choice(("str x{b}, [x{a}, #16]; dmb ishst; str x{b}, [x{p}, #{turn}]; dmb ish; 1: ldr x{c}, [x{b}, #16]; cbz x{c}, 2f; ldr x{c}, [x{p}, #{turn}]",
                                "add x{c}, x{a}, #16; stlr x{b}, [x{c}]; add x{c}, x{p}, #{turn}; swpal x{b}, x{d}, [x{c}]; dmb ish; 1: ldr x{c}, [x{b}, #16]; "
                                "cbz x{c}, 2f; ldr x{c}, [x{p}, #{turn}]"))
            text = ("ldr x{p}, [x28, #{shared}]; ldr x{a}, [x28, #{own}]; ldr x{b}, [x28, #{other}]; " + enter + "; cmp x{c}, x{b}; b.eq 1b; 2: "
                    + rng.choice(("dmb ish", "dmb ishld")) + "; add x{p}, x{p}, #%d; mov x{a}, #{k}; " % (8 * PETERSON) + self.plain_sum(0)
                    + "; ldr x{a}, [x28, #{own}]; add x{a}, x{a}, #16; stlr xzr, [x{a}]")
        elif roll < 0.9:     # one thread's message: the data, then the counter that says it is there
            text = "ldr x{p}, [x28, #{own}]; ldr x{a}, [x{p}]; add x{a}, x{a}, #1; str x{a}, [x{p}, #8]; " + rng.choice(
                ("stlr x{a}, [x{p}]", "dmb ishst; str x{a}, [x{p}]", "dmb ish; str x{a}, [x{p}]"))
        else:                # and the other's look at it, which must not find data older than the counter it read before
            text = "ldr x{p}, [x28, #{other}]; " + rng.choice((
                "ldar x{a}, [x{p}]; ldr x{b}, [x{p}, #8]", "ldapr x{a}, [x{p}]; ldr x{b}, [x{p}, #8]",
                "ldr x{a}, [x{p}]; dmb ishld; ldr x{b}, [x{p}, #8]", "ldr x{a}, [x{p}]; eor x{c}, x{a}, x{a}; add x{c}, x{c}, #8; ldr x{b}, [x{p}, x{c}]",
                "ldr x{a}, [x{p}]; ldr x{b}, [x{p}]")) + (
                "; cmp x{b}, x{a}; cset x{c}, lo; ldr x{d}, [x28, #{shared}]; add x{d}, x{d}, #{errors}; ldadd x{c}, x{b}, [x{d}]")
        return (text + clear).format(**names)

    def plain_sum(self, offset):
        """Two cells that only a lock keeps right: b, c and d are free, a is what to add."""
        return self.rng.choice((
            "ldp x{b}, x{c}, [x{p}, #%d]; add x{b}, x{b}, #1; add x{c}, x{c}, x{a}; stp x{b}, x{c}, [x{p}, #%d]" % (offset, offset),
            "ldr x{b}, [x{p}, #%d]; add x{b}, x{b}, x{a}; str x{b}, [x{p}, #%d]" % (offset, offset),
            "ldr x{b}, [x{p}, #%d]; ldr x{c}, [x{p}, #%d]; sub x{b}, x{b}, x{a}; add x{c}, x{c}, #3; str x{c}, [x{p}, #%d]; str x{b}, [x{p}, #%d]" % (
                offset, offset + 8, offset + 8, offset)))

    def access(self, fixed, counters, guarded=None):
        """Any load, store or atomic; with `guarded`, through that register. The handler may skip that one, so it can't be half of a loop."""
        rng = self.rng
        a, b, c, d = rng.sample([r for r in range(31) if r != BASE and r not in fixed], 4)
        still, moving = self.bases if guarded is None else (guarded, guarded)
        base = rng.choice((still, moving))
        roll = rng.random()
        if roll < 0.10:    # atomics, alone or as the usual retry loop
            size = rng.choice("xw")
            a, b, c, d = ("%s%d" % (size, r) for r in (a, b, c, d))
            order = rng.choice(("", "a", "l", "al"))
            if rng.random() < 0.5 and guarded is None:
                load, store = rng.choice((("ldxr", "stxr"), ("ldaxr", "stlxr")))
                if rng.random() < 0.3:
                    return "1: %s %s, %s, [x%d]; add %s, %s, #1; %s w%s, %s, %s, [x%d]; cbnz w%s, 1b" % (
                        load[:-1] + "p", a, b, still, d, a, store[:-1] + "p", c[1:], *rng.sample((d, b), 2), still, c[1:])
                change = rng.choice(("add {b}, {a}, #1", "orr {b}, {a}, #4", "and {b}, {a}, #0xff", "eor {b}, {a}, {a}, lsl #3", "mov {b}, {d}"))
                # The new value must not depend on the status register: a real CPU may fail the store and go round again.
                return "1: %s %s, [x%d]; %s; %s w%s, %s, [x%d]; cbnz w%s, 1b" % (
                    load, a, still, change.format(a=a, b=b, d=d), store, c[1:], b, still, c[1:])
            name = rng.choice(("ldadd", "ldclr", "ldset", "ldeor", "ldsmax", "ldumin", "swp", "cas"))
            return "%s%s %s, %s, [x%d]" % (name, order, a, b, still)
        if roll < 0.14:
            name = rng.choice(("ldar", "stlr"))
            return "%s %s%d, [x%d]" % (name, rng.choice("xw"), a, still)
        if roll < 0.24:    # structures, whole or one lane
            count = rng.randint(1, 4)
            first, shape_ = rng.randrange(32), rng.choice(("16b", "8b", "8h", "4h", "4s", "2s", "2d"))
            if rng.random() < 0.3:
                size, lanes = rng.choice((("b", 16), ("h", 8), ("s", 4), ("d", 2)))
                return "%s1 {v%d.%s}[%d], [x%d]" % (rng.choice(("ld", "st")), first, size, rng.randrange(lanes), base)
            if rng.random() < 0.2:
                return "ld1r {v%d.%s}, [x%d]" % (first, shape_, base)
            registers = ", ".join("v%d.%s" % ((first + i) % 32, shape_) for i in range(count))
            return "%s%d {%s}, [x%d]" % (rng.choice(("ld", "st")), rng.choice((1, count)), registers, base)
        pair = roll < 0.42
        name, kind, size = rng.choice(PAIRS if pair else SCALARS)
        if kind in "xw":
            target = "%s%d" % (kind, a if rng.random() < 0.95 or name.startswith("ld") else 31)
            target = target.replace("31", "zr") + (", %s%d" % (kind, b) if pair else "")
        else:
            first = rng.randrange(32)
            target = "%s%d" % (kind, first) + (", %s%d" % (kind, (first + rng.randint(1, 31)) % 32) if pair else "")
        roll = rng.random()
        if roll < 0.15 and self.steps:
            self.steps -= 1
            step = rng.choice([s for s in range(-16, 17) if s % (size if pair else 1) == 0])
            return "%s %s, " % (name, target) + rng.choice(("[x%d, #%d]!", "[x%d], #%d")) % (moving, step)
        if pair:
            return "%s %s, [x%d, #%d]" % (name, target, base, size * rng.randint(-16, 16))
        if roll < 0.45 and counters:
            shift = rng.choice((0, size.bit_length() - 1))
            index = rng.choice(("x%d, lsl", "w%d, uxtw", "w%d, sxtw")) % rng.choice(counters)
            return "%s %s, [x%d, %s #%d]" % (name, target, base, index, shift)
        if roll < 0.65:
            return "%s %s, [x%d, #%d]" % (name.replace("ldr", "ldur").replace("str", "stur"), target, base, rng.randint(-256, 255))
        return "%s %s, [x%d, #%d]" % (name, target, base, size * rng.randrange(32))


def walk(items):
    """Every item, with those inside others."""
    for item in items:
        yield item
        for part in item[1:]:
            if isinstance(part, list) and part and isinstance(part[0], list) and item[0] != "patch":
                yield from walk([i for body in part for i in body] if item[0] == "switch" else part)


def code_lines(items, prefix):
    """The assembly of a case's items: its body, and the leaves to put after it."""
    leaves, count = [], 0

    def emit(items, leave):
        nonlocal count
        lines = []
        for item in items:
            count += 1
            here = "%s_%d" % (prefix, count)
            if item[0] == "w":
                lines.append(".inst 0x%08x" % item[1])
            elif item[0] == "t":
                lines += item[1].split("; ")
            elif item[0] == "set":
                lines.append("mov x%d, #%d" % (item[1], item[2]))
            elif item[0] == "exit":
                lines.append("%s %s" % (item[1], leave))
            elif item[0] == "if":
                lines += ["%s %s_no" % (item[1], here)] + emit(item[2], leave) + (["b %s_on" % here] if item[3] else [])
                lines += ["%s_no:" % here] + emit(item[3], leave) + (["%s_on:" % here] if item[3] else [])
            elif item[0] == "loop":
                names = {"c": item[2], "n": item[3], "k": item[3].bit_length() - 1, "top": here + "_top", "test": here + "_test", "end": here + "_end"}
                head, tail = (part.format(**names).split("; ") for part in LOOPS[item[1]])
                lines += head + emit(item[4], names["end"]) + tail + [names["end"] + ":"]
            elif item[0] == "call":
                lines.append("bl %s_leaf" % here)
                add_leaf(here, item[1], item[2] if len(item) > 2 else "ret")
            elif item[0] == "save":
                lines += ["mov x%d, x30" % item[1]] + emit(item[2], leave) + ["mov x30, x%d" % item[1]]
            elif item[0] == "wild":
                lines += item[2].split("; ") + ["blr x%d" % item[1]]
            elif item[0] == "site":
                lines += ["%s_site%d: .inst 0x%08x" % (prefix, item[1], item[2]), ".inst 0x%08x" % item[3]]
            elif item[0] == "patch":
                lines += patch(here, *item[1:]) if item[1] in sites else []
            else:
                form, how, selector, target, table, bodies = item[1:]
                names = {"s": selector, "t": target, "u": table, "m": len(bodies) - 1, "table": here + "_table"}
                head, entry = SELECT[form]
                lines += head.format(**names).split("; ") + ["%s x%d" % (how, target)]
                if how == "blr":
                    lines.append("b %s_on" % here)
                lines += [".p2align 2", "%s_table:" % here] + [entry.format(to="%s_%d%s" % (here, i, "_leaf" if how == "blr" else ""), **names) for i in range(len(bodies))]
                for i, body in enumerate(bodies):
                    if how == "blr":
                        add_leaf("%s_%d" % (here, i), body, "ret")
                    else:
                        lines += ["%s_%d:" % (here, i)] + emit(body, leave) + ["b %s_on" % here]
                lines.append("%s_on:" % here)
        return lines

    def add_leaf(name, body, way_back):
        leaf = emit(body, name + "_ret")
        leaves.extend(["%s_leaf:" % name] + leaf + ["%s_ret:" % name] + way_back.split("; "))

    def patch(here, number, when, selector, value, address, pairs):
        def constant(register, pair):
            number = pair[0] | pair[1] << 32
            return ["mov%s x%d, #%d, lsl #%d" % ("k" if at else "z", register, number >> at & 0xffff, at) for at in (0, 16, 32, 48)]
        lines = ["ldr x%d, [x28, #%d]" % (address, LOOK_OFF), "cbz x%d, %s_on" % (address, here)] if when == "look" else []
        lines += ["tbnz x%d, #0, %s_odd" % (selector, here)] + constant(value, pairs[0]) + ["b %s_do" % here, "%s_odd:" % here] + constant(value, pairs[1])
        return lines + ["%s_do: adr x%d, %s_site%d" % (here, address, prefix, number), "str x%d, [x%d]" % (value, address), "dc cvau, x%d" % address,
                        "add x%d, x%d, #4" % (address, address), "dc cvau, x%d" % address, "dsb ish", "ic ivau, x%d" % address,
                        "sub x%d, x%d, #4" % (address, address), "ic ivau, x%d" % address, "dsb ish", "isb", "%s_on:" % here]

    sites = {item[1] for item in walk(items) if item[0] == "site"}
    body = emit(items, None)
    return body, leaves


def simpler(items, inside=False):
    """Smaller variants of `items`: half of them gone, a quarter and so on, one item gone, a structure replaced by its body, a
    shorter loop."""
    def loose(body):   # a body moved out of its loop or leaf has nothing to exit from, unless this is `inside` another
        def part(i):
            return ["if", i[1], loose(i[2]), loose(i[3])] if i[0] == "if" else i[:6] + [[loose(b) for b in i[6]]] if i[0] == "switch" and i[2] != "blr" else i
        return body if inside else [part(i) for i in body if i[0] != "exit"]
    size = len(items) // 2
    while size > 1:
        for at in range(0, len(items), size):
            yield items[:at] + items[at + size:]
        size //= 2
    for at, item in enumerate(items):
        before, after = items[:at], items[at + 1:]
        yield before + after
        if item[0] == "if":
            yield before + item[2] + after
            if item[3]:
                yield before + item[3] + after
                yield before + [["if", item[1], item[2], []]] + after
            for part in (2, 3):
                for body in simpler(item[part], inside):
                    yield before + [item[:part] + [body] + item[part + 1:]] + after
        elif item[0] == "loop":
            yield before + [["set", item[2], item[3]]] + loose(item[4]) + after
            for count in sorted({1, item[3] // 2} - {0, item[3]}):
                yield before + [item[:3] + [count, item[4]]] + after
            for body in simpler(item[4], True):
                yield before + [item[:4] + [body]] + after
        elif item[0] == "call":
            yield before + loose(item[1]) + after
            if item[2:] not in ([], ["ret"]):
                yield before + [["call", item[1], "ret"]] + after
            for body in simpler(item[1], True):
                yield before + [["call", body] + item[2:]] + after
        elif item[0] == "save":
            for body in simpler(item[2], inside):
                yield before + [["save", item[1], body]] + after
        elif item[0] == "switch":
            bodies = item[6]
            for body in bodies:
                yield before + (loose(body) if item[2] == "blr" else body) + after
            if len(bodies) == 4:
                yield before + [item[:6] + [bodies[:2]]] + after
            for i, body in enumerate(bodies):
                for smaller in simpler(body, inside or item[2] == "blr"):
                    yield before + [item[:6] + [bodies[:i] + [smaller] + bodies[i + 1:]]] + after
        elif item[0] == "patch" and item[2] == "look":
            yield before + [item[:2] + ["always"] + item[3:]] + after


def state_bytes(state):
    data = bytearray(STATE_SIZE)
    for r, hexed in enumerate(state["v"]):
        data[V_OFF + 16 * r:V_OFF + 16 * r + 16] = bytes.fromhex(hexed)
    for r, value in enumerate(state["x"]):
        struct.pack_into("<Q", data, X_OFF + 8 * r, value)
    for offset, key in ((SP_OFF, "sp"), (NZCV_OFF, "nzcv"), (FPCR_OFF, "fpcr"), (FPSR_OFF, "fpsr")):
        struct.pack_into("<Q", data, offset, state[key])
    struct.pack_into("<Q", data, MEMORY_OFF, state.get("memory", 0))
    return bytes(data)


def case_asm(index, items, state):
    """One case: save the C caller's registers, load the state from x28 = the case, run the items, store the state."""
    body, leaves = code_lines(items, "fz_%d" % index)
    lines = [".p2align 2", "fz_case_%d:" % index, "add x16, x0, #%d" % (2 * STATE_SIZE)]
    for i, (a, b) in enumerate(((19, 20), (21, 22), (23, 24), (25, 26), (27, 28), (29, 30))):
        lines.append("stp x%d, x%d, [x16, #%d]" % (a, b, 16 * i))
    lines += ["mov x17, sp", "str x17, [x16, #96]"]
    for i, (a, b) in enumerate(((8, 9), (10, 11), (12, 13), (14, 15))):
        lines.append("stp d%d, d%d, [x16, #%d]" % (a, b, 112 + 16 * i))
    lines.append("mov x%d, x0" % BASE)
    lines += ["ldr x0, [x28, #%d]" % FPCR_OFF, "msr fpcr, x0", "ldr x0, [x28, #%d]" % FPSR_OFF, "msr fpsr, x0",
              "ldr x0, [x28, #%d]" % NZCV_OFF, "msr nzcv, x0", "ldr x0, [x28, #%d]" % SP_OFF, "mov sp, x0"]
    lines += ["ldr q%d, [x28, #%d]" % (r, V_OFF + 16 * r) for r in range(32)]
    lines += ["ldr x%d, [x28, #%d]" % (r, X_OFF + 8 * r) for r in range(31) if r != BASE]
    for register, offset, tag in state.get("bases", ()):   # the top byte is a tag that loads and stores ignore
        lines += ["ldr x%d, [x28, #%d]" % (register, BUFFER_OFF),
                  "add x%d, x%d, #%d, lsl #12" % (register, register, MEMORY // 2 // 4096),
                  "add x%d, x%d, #%d" % (register, register, offset), "movk x%d, #%d, lsl #48" % (register, tag << 8)]
    lines += body
    lines.append("add x28, x28, #%d" % STATE_SIZE)
    lines += ["str x%d, [x28, #%d]" % (r, X_OFF + 8 * r) for r in range(31) if r != BASE]
    lines += ["mov x0, sp", "str x0, [x28, #%d]" % SP_OFF, "mrs x0, nzcv", "str x0, [x28, #%d]" % NZCV_OFF,
              "mrs x0, fpcr", "str x0, [x28, #%d]" % FPCR_OFF, "mrs x0, fpsr", "str x0, [x28, #%d]" % FPSR_OFF]
    lines += ["str q%d, [x28, #%d]" % (r, V_OFF + 16 * r) for r in range(32)]
    lines += ["str xzr, [x28, #%d]" % (X_OFF + 8 * BASE), "b fz_epilogue"]
    return lines + leaves


EPILOGUE = ["fz_epilogue:", "add x16, x28, #%d" % STATE_SIZE, "ldr x17, [x16, #96]", "mov sp, x17"] + \
    ["ldp x%d, x%d, [x16, #%d]" % (a, b, 16 * i)
     for i, (a, b) in enumerate(((19, 20), (21, 22), (23, 24), (25, 26), (27, 28), (29, 30)))] + \
    ["ldp d%d, d%d, [x16, #%d]" % (a, b, 112 + 16 * i) for i, (a, b) in enumerate(((8, 9), (10, 11), (12, 13), (14, 15)))] + \
    ["msr fpcr, xzr", "ret"]


def build(directory, cases):
    """cases: [(items, state)]. Returns the guest ELF."""
    directory.mkdir(parents=True, exist_ok=True)
    asm = [ARCH, ".text", ".p2align 12", ".globl fz_text", "fz_text:"]
    info, sites = [], []
    for i, (items, state) in enumerate(cases):
        asm += case_asm(i, items, state)
        guard = state.get("guard")
        found = [item for item in walk(items) if item[0] == "site"]
        info.append(".word %d, %d, %d, %d" % (1 + 2 * guard[0] + 4 * guard[1] if guard else 0, state.get("threads", 1), len(found), len(sites)))
        sites += [".quad fz_%d_site%d; .word %d, %d" % (i, *item[1:]) for item in found]
    asm += EPILOGUE + [".p2align 12", ".globl fz_text_end", "fz_text_end:"]
    asm += [".data", ".p2align 3", ".globl fz_entries", "fz_entries:"]
    asm += [".quad fz_case_%d" % i for i in range(len(cases))]
    asm += [".globl fz_info", "fz_info:"] + info + [".p2align 3", ".globl fz_sites", "fz_sites:"] + sites
    asm += [".globl fz_count", ".p2align 2", "fz_count: .word %d" % len(cases),
            ".globl fz_tagged", "fz_tagged: .word %d" % any(state.get("tagged") for _, state in cases)]
    (directory / "cases.bin").write_bytes(b"".join(state_bytes(state) + bytes(STATE_SIZE + SAVE_SIZE) for _, state in cases))
    asm += [".data", ".p2align 4", ".globl fz_cases", "fz_cases:", '.incbin "%s"' % (directory / "cases.bin")]
    asm += [".bss", ".globl fz_memory", ".p2align 12", "fz_memory: .space %d" % (2 * (MEMORY + GUARD)),
            ".globl fz_shared", "fz_shared: .space 4096"]
    (directory / "cases.S").write_text("\n".join(asm) + "\n")
    (directory / "runner.c").write_text(RUNNER)
    exe = directory / "cases.elf"
    # Not position-independent: every engine then runs the code at the same addresses (ADR, ADRP results).
    subprocess.run([str(CROSS / "aarch64-linux-musl-gcc"), "-static", "-no-pie", "-O2", "-o", str(exe),
                    str(directory / "runner.c"), str(directory / "cases.S")], check=True)
    return exe


def engines(emu, repeat):
    """{name: (command, runner arguments after the case)}, the reference first. QEMU and the interpreter gain nothing from repeating a case."""
    # Pointer authentication off: QEMU picks random keys per process, so its results would never repeat. SVE off: with it QEMU's signal
    # return takes the vector registers from the SVE record, where Linux takes them from the fpsimd one (Documentation/arch/arm64/sve.rst).
    found = {"reference": (PHONE if PHONE else ["qemu-aarch64", "-cpu", "max,pauth=off,sve=off,sme=off"], [str(repeat if PHONE else 1), "0"]), "jit": ([str(emu)], [str(repeat), "0"]),
             "interp": ([str(emu), "--no-jit"], ["1", "0"]),
             # Without quick start new code goes through the IR and its passes, which a case run once wouldn't reach.
             "jit-lean": (["env", "BIFROST_QUICK_START=0", str(emu)], [str(repeat), "0"])}
    if repeat > 1:
        found["jit-mt"] = ([str(emu)], [str(repeat), "1"])
        # These run less often and compare every run. Stops: in plain translations, in regions beside another thread, and with signals.
        hot = ["env", "BIFROST_CARRY_AFTER=32", "BIFROST_REGION_AFTER=128", "BIFROST_LOOP_COPY_AFTER=0"]
        found["jit-stops"] = (["env", "BIFROST_QUICK_START=0", "BIFROST_CARRY=0", "BIFROST_JIT_STOP_STEPS=4", str(emu)], [str(HOT_RUNS), "0", "1"])
        found["jit-regions"] = (hot + ["BIFROST_REGIONS=1", "BIFROST_JIT_STOP_STEPS=8", str(emu)], [str(HOT_RUNS), "1", "1"])
        found["jit-signals"] = (hot + ["BIFROST_REGIONS=1", "BIFROST_JIT_STOP_STEPS=8", str(emu)], [str(HOT_RUNS), "0", "1", "100"])
        found["jit-cache"] = (["sh", "-c", CACHED, "sh", str(emu)], ["64", "0"])
    return found


def run(engine, exe, timeout, case=None):
    """Per-case results {index: (signal, hx, hv, nzcv, fpsr, hm, hf, hs, run)}; a case missing from the map killed the process."""
    command, arguments = engine
    command = command + [str(exe), str(-1 if case is None else case)] + arguments
    if engine[0] is PHONE:
        there = "/data/local/tmp/sequence-fuzz-" + uuid.uuid4().hex
        subprocess.run(PHONE + ["push", str(exe), there], capture_output=True, check=True, timeout=timeout)
        command = PHONE + ["exec-out", "timeout %d %s; rm -f %s" % (timeout, " ".join([there] + command[len(PHONE) + 1:]), there)]
    try:
        done = subprocess.run(command, capture_output=True, text=True, timeout=timeout)
        out = done.stdout
    except subprocess.TimeoutExpired as expired:
        out = expired.stdout.decode(errors="replace") if isinstance(expired.stdout, bytes) else (expired.stdout or "")
    if case is not None:
        return out
    results = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 10 and parts[0].isdigit():
            results[int(parts[0])] = (int(parts[1]), parts[2], parts[3], int(parts[4], 16), int(parts[5], 16), *parts[6:9], int(parts[9]))
    return results


def outcome(result, ignore_fpsr):
    if result is None:
        return ("died",)
    sig, hx, hv, nzcv, fpsr, hm, hf, hs, changed = result
    if sig:
        return ("signal", sig)
    return (hx, hv, nzcv, fpsr & ~ignore_fpsr, hm, hf, hs, bool(changed))


def classify(results, index, ignore_fpsr):
    found = {name: outcome(result.get(index), ignore_fpsr) for name, result in results.items()}
    if len(set(found.values())) == 1:
        return None
    if any(o[0] in ("signal", "died") for o in found.values()):
        return "signal"
    if found["interp"] == found["reference"]:
        return "jit"
    if all(found[name] == found["interp"] for name in found if name.startswith("jit")):
        return "shared"
    return "split"


def run_all(emu, exe, timeout, repeat=1, names=None):
    commands = engines(emu, repeat)
    names = names or tuple(commands)
    with concurrent.futures.ThreadPoolExecutor(len(names)) as pool:
        futures = {name: pool.submit(run, commands[name], exe, timeout) for name in names}
        return {name: future.result() for name, future in futures.items()}


def survivors(results, count):
    """Cases before the first one an engine's process did not get past (a crash or hang ends the run there)."""
    first = count
    for result in results.values():
        missing = [i for i in range(count) if i not in result]
        if missing:
            first = min(first, missing[0])
    return first


def probe(emu, directory, candidates, rng, timeout):
    """Words QEMU and Bifrost both execute, and words only QEMU executes."""
    cases = [([["w", w]], random_state(rng, False)) for w in candidates]
    exe = build(directory, cases)
    results = run_all(emu, exe, timeout, names=("reference", "jit"))
    valid, missing = [], []
    for index, word in enumerate(candidates):
        q, b = results["reference"].get(index), results["jit"].get(index)
        if q is None or b is None or q[0]:
            continue
        (missing if b[0] else valid).append(word)
    return valid, missing


def stepped(emu, exe, words, timeout):
    """Those of `words` that the JIT leaves to an interpreter step, by its own profile of a run of them."""
    profile = exe.parent / "steps.txt"
    profile.unlink(missing_ok=True)
    run((["env", "BIFROST_QUICK_START=0", "BIFROST_FALLBACK_PROFILE=%s" % profile, str(emu)], ["1", "0"]), exe, timeout)
    rows = [line.split("\t") for line in profile.read_text().splitlines()[1:]] if profile.exists() else []
    return sorted({int(row[3], 16) for row in rows} & set(words))


def build_pool(emu, out, groups, size, rng, timeout):
    """Words by group, and those of all groups that step the interpreter as a group of their own: a block can be left at such a step."""
    pool, missing, steps = {}, [], []
    for group in groups:
        found = []
        attempt = 0
        while len(found) < size and attempt < 40:
            candidates = [random_word(rng, group) for _ in range(4000)]
            valid, lost = probe(emu, out / "probe" / group, candidates, rng, timeout)
            found += valid
            missing += lost
            steps += stepped(emu, out / "probe" / group / "cases.elf", valid, timeout)
            attempt += 1
        pool[group] = found[:size]
    pool[STEPS_GROUP] = steps
    return pool, missing


def make_case(rng, pool, groups, max_length, fpcr, programs, tagged, extras=()):
    state = random_state(rng, fpcr)
    if not programs:
        return [["w", rng.choice(pool[rng.choice(groups)])] for _ in range(rng.randint(1, max_length))], state
    program = Program(rng, pool, groups, max_length, extras)
    state["tagged"], state["memory"] = tagged, rng.getrandbits(32)
    tags = (0, 0xb4, 0xff) if tagged else (0,)
    state["threads"] = 2 if "threads" in extras else 1
    state["guard"] = program.guard and (program.guard[0] or state["threads"] > 1, program.guard[1])
    state["bases"] = [(program.bases[0], program.offset, rng.choice(tags)),
                      (program.bases[1], rng.choice((0, 8, rng.randrange(64))), rng.choice(tags))]
    return program.items, state


def differences(args, directory, items, state):
    """Per-register values, and changed memory, that differ between the engines for one case."""
    exe = build(directory, [(items, state)])
    dumps = {}
    for name, engine in engines(args.emu, args.repeat).items():
        dumps[name] = dict(line.split() for line in run(engine, exe, args.timeout, case=0).splitlines() if len(line.split()) == 2)
        for key in [key for key in dumps[name] if "@" in key]:    # a later run that changed: only what it changed
            if dumps[name][key] == dumps[name].get(key.split("@")[0]):
                del dumps[name][key]
    keys = sorted(set().union(*dumps.values()), key=lambda k: ("@" in k, k[0], int(re.sub(r"\D.*", "", k[1:]) or 99), k))
    return [(k, {name: dumps[name].get(k, "-") for name in dumps}) for k in keys
            if len({dumps[name].get(k) for name in dumps}) > 1]


def shrink(args, directory, items, state, kind):
    """Take the first simpler variant that still has the same kind of mismatch, until none has (one build per round)."""
    while True:
        variants = [v for v in simpler(items) if v][:400]
        if not variants:
            return items
        results = run_all(args.emu, build(directory, [(v, state) for v in variants]), args.timeout, args.repeat)
        found = next((v for i, v in enumerate(variants) if classify(results, i, args.ignore_fpsr) == kind), None)
        if found is None:
            return items
        items = found


def disassemble(items):
    """The code of a case as objdump shows it: one text per instruction, branches by the address they go to."""
    with tempfile.TemporaryDirectory() as temporary:
        source, obj = Path(temporary) / "w.S", Path(temporary) / "w.o"
        body, leaves = code_lines(items, ".L")
        source.write_text("\n".join([ARCH, ".text"] + body + (["ret"] if leaves else []) + leaves) + "\n")
        subprocess.run([str(CROSS / "aarch64-linux-musl-as"), "-o", str(obj), str(source)], check=True)
        text = subprocess.run([str(CROSS / "aarch64-linux-musl-objdump"), "-dr", "--no-show-raw-insn", str(obj)],
                              capture_output=True, text=True, check=True).stdout
    names = []
    for line in text.splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+([a-z].*)", line)
        if m:
            names.append((m.group(1), re.sub(r"\s*<.*>", "", m.group(2).split("//")[0]).strip()))
    return names


def shape(name):
    """Mnemonic and operand arrangement, without register numbers or immediates."""
    name = re.sub(r"\b[vqdshbxw](\d+|zr)\b", lambda m: m.group(0)[0], name)
    name = re.sub(r"#0x[0-9a-f]+|#-?[0-9.e+]+", "#imm", name)
    name = re.sub(r"^((?:b|bl|b\.\w+|cbn?z|tbn?z)\b.*?)[0-9a-f]+$", r"\1label", name)
    return re.sub(r"\[\d+\]", "[i]", name)


def report_failure(args, number, kind, items, state, origin):
    failures = args.out / "failures"
    failures.mkdir(parents=True, exist_ok=True)
    path = failures / ("%04d.json" % number)
    path.write_text(json.dumps({"kind": kind, "origin": origin, "items": items, "state": state}, indent=1) + "\n")
    lines = ["== %s #%d (%s) %s" % (kind, number, origin, path.relative_to(ROOT) if path.is_relative_to(ROOT) else path)]
    lines += ["   %4s  %s" % name for name in disassemble(items)]
    lines.append("   fpcr=%x nzcv=%x fpsr=%x" % (state["fpcr"], state["nzcv"], state["fpsr"]))
    lines += difference_lines(differences(args, args.out / "diff", items, state))
    return lines


def difference_lines(found):
    return ["   %-5s " % key + "  ".join("%s=%s" % pair for pair in values.items()) for key, values in found]


def replay(args):
    record = json.loads(Path(args.replay).read_text())
    items = record.get("items") or [["w", int(w, 16)] for w in record["words"]]
    if "bases" in record["state"]:
        args.repeat = args.repeat or PROGRAM_RUNS
    args.repeat = args.repeat or 1
    for name in disassemble(items):
        print("%4s  %s" % name)
    found = differences(args, args.out / "replay", items, record["state"])
    print("\n".join(difference_lines(found)))
    print("no differences" if not found else "%d values differ" % len(found))
    return 1 if found else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--emu", type=Path, default=ROOT / "bifrost-emu")
    ap.add_argument("--out", type=Path, default=ROOT / "build/sequence-fuzz")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--batches", type=int, default=10)
    ap.add_argument("--cases", type=int, default=400, help="cases per batch (one guest ELF)")
    ap.add_argument("--max-length", type=int, default=12)
    ap.add_argument("--groups", default="imm,reg,simd")
    ap.add_argument("--pool", type=int, default=3000, help="probed words per group")
    ap.add_argument("--fpcr", action="store_true", help="randomize FPCR rounding mode, FZ and DN")
    # Bifrost keeps FPSR.QC but does not raise the IEEE cumulative exception flags (IOC, DZC, OFC, UFC, IXC, IDC), so by
    # default they are left out; --ignore-fpsr 0 compares them too.
    ap.add_argument("--ignore-fpsr", type=lambda s: int(s, 0), default=IEEE_FLAGS,
                    help="FPSR bits left out of the comparison (default: the IEEE exception flags)")
    ap.add_argument("--programs", action="store_true", help="loops, branches, calls and memory instead of straight lines")
    ap.add_argument("--extras", default=",".join(EXTRAS),
                    help="what --programs has besides loops, calls and plain memory (default: %s; wild needs faults)" % ", ".join(EXTRAS))
    ap.add_argument("--repeat", type=int, default=0,
                    help="times the JIT runs each case (default: 1, with --programs %d)" % PROGRAM_RUNS)
    ap.add_argument("--max-reports", type=int, default=3, help="reported failures per minimized shape")
    ap.add_argument("--max-shrinks", type=int, default=40, help="mismatches to shrink and report; the rest are only counted")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 8),
                    help="batches at once; each runs all its engines at once")
    ap.add_argument("--timeout", type=int, default=120)
    ap.add_argument("--adb", nargs="?", const="", metavar="SERIAL", help="compare with an Arm phone or board on adb instead of QEMU")
    ap.add_argument("--replay", type=Path)
    args = ap.parse_args()
    if args.adb is not None:
        PHONE.extend(["adb"] + (["-s", args.adb] if args.adb else []))
    if args.replay:
        return replay(args)
    args.repeat = args.repeat or (PROGRAM_RUNS if args.programs else 1)
    extras = [e for e in args.extras.split(",") if e]
    if set(extras) - set(EXTRAS) or "wild" in extras and "faults" not in extras:
        ap.error("--extras knows " + ", ".join(EXTRAS) + "; wild needs faults")
    groups = [g for g in args.groups.split(",") if g]
    rng = random.Random(args.seed)
    args.out.mkdir(parents=True, exist_ok=True)
    pool, missing = build_pool(args.emu, args.out, groups, args.pool, rng, args.timeout)
    print("pool: " + ", ".join("%s %d words" % (g, len(pool[g])) for g in groups) + "; %d of the probed words step, %d only QEMU runs"
          % (len(pool[STEPS_GROUP]), len(missing)), flush=True)
    groups = [g for g in groups if pool[g]]
    if pool[STEPS_GROUP]:
        groups = 2 * groups + [STEPS_GROUP]

    def batch(number):
        local = random.Random("%d/%d" % (args.seed, number))
        # Once a batch had two threads the JIT keeps to its concurrent code, so those programs have batches of their own. They patch nothing:
        # changing code that another thread runs takes more than the cache maintenance here.
        shared = "threads" in extras and number % 3 == 2
        use = [e for e in extras if e != ("smc" if shared else "threads")]
        cases = []
        for index in range(args.cases):
            # Opening and closing the guarded pages at every run makes a program of two threads slow, so only a third of them have faults, and
            # none with QEMU as the reference: it (11.2) froze in such a batch that a phone runs.
            skip = ("faults", "wild") if shared and (index % 3 or not PHONE) else ()
            cases.append(make_case(local, pool, groups, args.max_length, args.fpcr, args.programs, number % 2 == 1, [e for e in use if e not in skip]))
        exe = build(args.out / ("batch-%d" % number), cases)
        results = run_all(args.emu, exe, args.timeout, args.repeat)
        last = survivors(results, len(cases))
        found = []
        for index, (items, state) in enumerate(cases[:last + 1] if last < len(cases) else cases):
            kind = "signal" if index == last else classify(results, index, args.ignore_fpsr)
            if kind:
                found.append((kind, items, state, "seed %d batch %d case %d" % (args.seed, number, index)))
        return number, found, len(cases) - min(len(cases), last + 1)

    counts = collections.Counter()
    shapes = collections.defaultdict(list)
    report = []
    total = 0
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as executor:
        for number, found, skipped in executor.map(batch, range(args.batches)):
            total += args.cases - skipped
            print("batch %d: %d of %d cases mismatched%s" % (number, len(found), args.cases,
                  ", %d not run after a process died" % skipped if skipped else ""), flush=True)
            for kind, items, state, origin in found:
                counts[kind] += 1
                if sum(counts.values()) > args.max_shrinks:
                    continue
                items = shrink(args, args.out / "shrink", items, state, kind)
                key = (kind, " ; ".join(shape(name) for _, name in disassemble(items)))
                shapes[key].append(origin)
                if len(shapes[key]) <= args.max_reports:
                    report += report_failure(args, sum(len(v) for v in shapes.values()), kind, items, state, origin)
    head = ["sequence fuzz: seed %d, %d cases, max length %d, groups %s%s" %
            (args.seed, total, args.max_length, ",".join(dict.fromkeys(groups)), (", random FPCR" if args.fpcr else "") +
             (", programs run %d times by the JIT, with %s" % (args.repeat, ", ".join(extras) or "no extras") if args.programs else "")),
            "pool: " + ", ".join("%s %d" % (g, len(pool[g])) for g in dict.fromkeys(groups)),
            "mismatches: " + (", ".join("%s %d" % kv for kv in sorted(counts.items())) or "none"), ""]
    head += ["%5d  %-6s %s" % (len(v), k[0], k[1]) for k, v in sorted(shapes.items(), key=lambda kv: -len(kv[1]))]
    if missing:
        names = collections.Counter(shape(n) for _, n in disassemble([["w", w] for w in sorted(set(missing))[:4000]]))
        head += ["", "probed words QEMU runs and Bifrost refuses (SIGILL), by shape:"]
        head += ["%5d  %s" % (n, s) for s, n in names.most_common(40)]
    text = "\n".join(head + [""] + report) + "\n"
    (args.out / "report.txt").write_text(text)
    print(text if len(text) < 12000 else text[:12000] + "\n... (see %s)" % (args.out / "report.txt"))
    return 1 if counts else 0


if __name__ == "__main__":
    sys.exit(main())
