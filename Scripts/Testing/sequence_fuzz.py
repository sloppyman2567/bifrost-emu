#!/usr/bin/env python3
"""sequence_fuzz.py — differential fuzzing of random AArch64 instruction sequences and small programs.

The JIT and the interpreter share one decoder and some semantic helpers, so `make verify` (JIT against interpreter)
cannot see a bug they share. This compares both engines with an independent reference, qemu-aarch64, on random
straight-line sequences, which is also where the JIT's register allocation, IR optimizer, peepholes and flag elision act.
With --programs a case is a small program instead: the same words inside nested loops, forward branches, early exits and leaf
calls, with loads, stores and atomics on a scratch buffer. The JIT runs each program --repeat times, enough to promote its
blocks (2,048 entries), once alone and once beside an idle thread (concurrent code is generated differently), and the first,
the last and some runs between must all give QEMU's result. Every second batch turns tagged addresses on, as Android apps have
them, and puts tags in its pointers: the JIT then checks each access.

Instructions are random words from the three A64 encoding groups that neither access memory nor branch:
data processing (immediate), data processing (register) and scalar FP / Advanced SIMD. Register fields are biased
towards a few registers so instructions depend on each other; x28 is never named (it is the harness's base).
Every word is first probed on its own, and only words that QEMU and Bifrost both execute enter the pool (words only
QEMU executes are listed as missing, not as mismatches).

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
Not covered: accesses that fault, code that changes itself, indirect branches, and guest threads that share memory.

Usage:
    python3 Scripts/Testing/sequence_fuzz.py [--emu PATH] [--seed N] [--batches N] [--cases N] [--max-length N]
                                             [--groups imm,reg,simd] [--fpcr] [--ignore-fpsr MASK] [--jobs N]
                                             [--programs] [--repeat N]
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
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CROSS = ROOT / "Tools/aarch64-linux-musl-cross/bin"

# A64 top-level encoding groups (Arm ARM, "A64 instruction set encoding", op0 = bits 28:25).
GROUPS = {
    "imm": (0x1C000000, 0x10000000),   # 100x: data processing, immediate
    "reg": (0x0E000000, 0x0A000000),   # x101: data processing, register
    "simd": (0x0E000000, 0x0E000000),  # x111: scalar FP and Advanced SIMD data processing
}
# Rd, Rn, Ra/Rt2 and Rm: the only register fields in these groups.
REGISTER_SHIFTS = (0, 5, 10, 16)
BASE = 28  # holds the case's state block while the sequence runs

# struct fz_state in the guest: v[32][16], x[31], sp, nzcv, fpcr, fpsr, the seed of the scratch buffer's contents.
V_OFF, X_OFF = 0, 512
SP_OFF, NZCV_OFF, FPCR_OFF, FPSR_OFF, MEMORY_OFF = 760, 768, 776, 784, 792
STATE_SIZE = 800
FPSR_CUMULATIVE = 0x0800009F  # QC, IDC, IXC, UFC, OFC, DZC, IOC
IEEE_FLAGS = 0x9F  # IDC, IXC, UFC, OFC, DZC, IOC
FPCR_CHOICES = (0, 1 << 22, 2 << 22, 3 << 22, 1 << 24, 1 << 25, (1 << 24) | (1 << 25), (3 << 22) | (1 << 24))

PROGRAM_RUNS = 3000   # by the JIT: past the 2,048 entries after which it recompiles a block
MEMORY = 16384     # bytes of a program's scratch buffer; its two base registers start near the middle
RUNNER = r"""
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>
struct fz_state { uint8_t v[32][16]; uint64_t x[31], sp, nzcv, fpcr, fpsr, memory; };
struct fz_case { struct fz_state in, out; };
extern struct fz_case fz_cases[];
extern void (*const fz_entries[])(struct fz_case *);
extern const uint32_t fz_count, fz_tagged;
extern uint64_t fz_memory[MEMORY / 8];
static sigjmp_buf trap;
static void on_signal(int sig) { siglongjmp(trap, sig); }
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
struct result { uint32_t hx, hv, hm; uint64_t nzcv, fpsr; };
static struct result summarize(const struct fz_state *o) {
    struct result r = {fnv(2166136261u, o->x, sizeof(o->x)), fnv(2166136261u, o->v, sizeof(o->v)), 0, o->nzcv, o->fpsr};
    r.hx = fnv(r.hx, &o->sp, sizeof(o->sp));
    uint64_t h = 0;
    for (uint32_t i = 0; i < MEMORY / 8; ++i) h = (h ^ fz_memory[i]) * 0x100000001b3ull + (h >> 47);
    r.hm = h ^ (h >> 32);
    return r;
}
static void print_state(const struct fz_state *o, uint32_t run, uint64_t seed) {
    char at[16] = "";
    if (run) snprintf(at, sizeof(at), "@%u", run);
    for (int r = 0; r < 31; ++r) printf("x%d%s %016llx\n", r, at, (unsigned long long)o->x[r]);
    printf("sp%s %016llx\nnzcv%s %016llx\n", at, (unsigned long long)o->sp, at, (unsigned long long)o->nzcv);
    printf("fpcr%s %016llx\nfpsr%s %016llx\n", at, (unsigned long long)o->fpcr, at, (unsigned long long)o->fpsr);
    for (int r = 0; r < 32; ++r) {
        printf("v%d%s ", r, at);
        for (int b = 15; b >= 0; --b) printf("%02x", o->v[r][b]);
        printf("\n");
    }
    for (uint32_t w = 0; w < MEMORY / 8; ++w)
        if (fz_memory[w] != fill(w, seed)) printf("m%u%s %016llx\n", w * 8, at, (unsigned long long)fz_memory[w]);
}
int main(int argc, char **argv) {  /* [case to dump, or -1] [runs of each case] [idle thread] */
    static uint8_t alt[65536];
    stack_t ss = {.ss_sp = alt, .ss_size = sizeof(alt), .ss_flags = 0};
    sigaltstack(&ss, 0);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sa.sa_flags = SA_ONSTACK | SA_NODEFER;
    sigaction(SIGILL, &sa, 0);
    sigaction(SIGSEGV, &sa, 0);
    sigaction(SIGBUS, &sa, 0);
    sigaction(SIGALRM, &sa, 0);
    setvbuf(stdout, 0, _IOLBF, 0);  /* a case that kills the process stays visible */
    int dump = argc > 1 ? atoi(argv[1]) : -1;
    uint32_t runs = argc > 2 ? atoi(argv[2]) : 1;
    if (fz_tagged) prctl(55 /* PR_SET_TAGGED_ADDR_CTRL */, 1 /* PR_TAGGED_ADDR_ENABLE */, 0, 0, 0);
    pthread_t thread;
    if (argc > 3 && atoi(argv[3])) pthread_create(&thread, 0, idle, 0);
    for (volatile uint32_t i = 0; i < fz_count; ++i) {
        if (dump >= 0 && i != (uint32_t)dump) continue;
        struct fz_case *c = &fz_cases[i];
        int sig = sigsetjmp(trap, 1);
        if (sig) {
            __asm__ volatile("msr fpcr, xzr");
            printf("%u %d 0 0 0 0 0 0\n", i, sig);
            continue;
        }
        alarm(20);
        struct result first = {0}, now;
        uint32_t changed = 0;  /* the first run that did not repeat run 0's result, or 0 */
        for (uint32_t run = 0; run < runs && !changed; ++run) {
            int look = run < 2 || run + 1 == runs || run % 512 == 0;
            if (look) for (uint32_t w = 0; w < MEMORY / 8; ++w) fz_memory[w] = fill(w, c->in.memory);
            fz_entries[i](c);
            if (!look) continue;
            now = summarize(&c->out);
            if (dump >= 0 && (!run || memcmp(&now, &first, sizeof(now)))) print_state(&c->out, run, c->in.memory);
            if (!run) first = now;
            else if (memcmp(&now, &first, sizeof(now))) changed = run;
        }
        alarm(0);
        if (dump >= 0) printf("changed_in_run %u\n", changed);
        else printf("%u 0 %08x %08x %llx %llx %08x %u\n", i, first.hx, first.hv, (unsigned long long)first.nzcv,
               (unsigned long long)first.fpsr, first.hm, changed);
    }
    return 0;
}
""".replace("MEMORY", str(MEMORY))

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


def random_word(rng, group):
    mask, value = GROUPS[group]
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
#   ["call", body]                           bl to a leaf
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
    def __init__(self, rng, pool, groups, max_length):
        self.rng, self.pool, self.groups = rng, pool, groups
        self.bases = rng.sample([r for r in range(30) if r != BASE], 2)
        self.steps = STEPS
        self.items = self.block(max_length, set(self.bases), [], MAX_ITERATIONS, False)

    def block(self, length, fixed, counters, budget, leaf):
        """`fixed`: registers nothing here may write (bases, the counters around it, a leaf's return address)."""
        return [self.item(length, fixed, counters, budget, leaf) for _ in range(self.rng.randint(1, length))]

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
                body = [self.simple(fixed, counters) for _ in range(rng.randint(1, length))]
            else:
                body = self.block(inner, fixed, counters, budget // count, leaf)
            return ["loop", form, counter, count, body]
        if roll < 0.24:
            return ["if", random_test(rng), self.block(inner, fixed, counters, budget, leaf),
                    self.block(inner, fixed, counters, budget, leaf) if rng.random() < 0.3 else []]
        if roll < 0.28 and not leaf:
            return ["call", self.block(inner, fixed | {30}, counters, budget, True)]
        if roll < 0.31 and (counters or leaf):
            return ["exit", random_test(rng)]
        return self.simple(fixed, counters)

    def simple(self, fixed, counters):
        if self.rng.random() < 0.3:
            return ["t", self.access(fixed, counters)]
        while True:
            word = self.rng.choice(self.pool[self.rng.choice(self.groups)])
            if word & 31 not in fixed:    # Rd is the only register these groups write
                return ["w", word]

    def access(self, fixed, counters):
        rng = self.rng
        a, b, c, d = rng.sample([r for r in range(31) if r != BASE and r not in fixed], 4)
        still, moving = self.bases
        base = rng.choice(self.bases)
        roll = rng.random()
        if roll < 0.10:    # atomics, alone or as the usual retry loop
            size = rng.choice("xw")
            a, b, c, d = ("%s%d" % (size, r) for r in (a, b, c, d))
            order = rng.choice(("", "a", "l", "al"))
            if rng.random() < 0.5:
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
            else:
                lines.append("bl %s_leaf" % here)
                leaf = emit(item[1], here + "_ret")
                leaves.extend(["%s_leaf:" % here] + leaf + ["%s_ret: ret" % here])
        return lines

    body = emit(items, None)
    return body, leaves


def simpler(items, inside=False):
    """Smaller variants of `items`: half of them gone, a quarter and so on, one item gone, a structure replaced by its body, a
    shorter loop."""
    def loose(body):   # a body moved out of its loop or leaf has nothing to exit from, unless this is `inside` another
        return body if inside else [["if", i[1], loose(i[2]), loose(i[3])] if i[0] == "if" else i for i in body if i[0] != "exit"]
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
            for body in simpler(item[1], True):
                yield before + [["call", body]] + after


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
    lines = [".p2align 2", "fz_case_%d:" % index,
             "adrp x16, fz_save", "add x16, x16, :lo12:fz_save"]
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
        lines += ["adrp x%d, fz_memory" % register, "add x%d, x%d, :lo12:fz_memory" % (register, register),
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


EPILOGUE = ["fz_epilogue:", "adrp x16, fz_save", "add x16, x16, :lo12:fz_save", "ldr x17, [x16, #96]", "mov sp, x17"] + \
    ["ldp x%d, x%d, [x16, #%d]" % (a, b, 16 * i)
     for i, (a, b) in enumerate(((19, 20), (21, 22), (23, 24), (25, 26), (27, 28), (29, 30)))] + \
    ["ldp d%d, d%d, [x16, #%d]" % (a, b, 112 + 16 * i) for i, (a, b) in enumerate(((8, 9), (10, 11), (12, 13), (14, 15)))] + \
    ["msr fpcr, xzr", "ret"]


def build(directory, cases):
    """cases: [(items, state)]. Returns the guest ELF."""
    directory.mkdir(parents=True, exist_ok=True)
    asm = [ARCH, ".text"]
    for i, (items, state) in enumerate(cases):
        asm += case_asm(i, items, state)
    asm += EPILOGUE
    asm += [".data", ".p2align 3", ".globl fz_entries", "fz_entries:"]
    asm += [".quad fz_case_%d" % i for i in range(len(cases))]
    asm += [".globl fz_count", ".p2align 2", "fz_count: .word %d" % len(cases),
            ".globl fz_tagged", "fz_tagged: .word %d" % any(state.get("tagged") for _, state in cases)]
    (directory / "cases.bin").write_bytes(b"".join(state_bytes(state) + bytes(STATE_SIZE) for _, state in cases))
    asm += [".data", ".p2align 4", ".globl fz_cases", "fz_cases:", '.incbin "%s"' % (directory / "cases.bin")]
    asm += [".bss", ".p2align 4", "fz_save: .space 192", ".globl fz_memory", ".p2align 12", "fz_memory: .space %d" % MEMORY]
    (directory / "cases.S").write_text("\n".join(asm) + "\n")
    (directory / "runner.c").write_text(RUNNER)
    exe = directory / "cases.elf"
    # Not position-independent: every engine then runs the code at the same addresses (ADR, ADRP results).
    subprocess.run([str(CROSS / "aarch64-linux-musl-gcc"), "-static", "-no-pie", "-O2", "-o", str(exe),
                    str(directory / "runner.c"), str(directory / "cases.S")], check=True)
    return exe


def engines(emu, repeat):
    """{name: (command, runner arguments after the case)}. Only the JIT gains from repeating a case."""
    # Pointer authentication off: QEMU picks random keys per process, so its results would never repeat.
    found = {"qemu": (["qemu-aarch64", "-cpu", "max,pauth=off"], ["1", "0"]), "jit": ([str(emu)], [str(repeat), "0"]),
             "interp": ([str(emu), "--no-jit"], ["1", "0"]),
             # Without quick start new code goes through the IR and its passes, which a case run once wouldn't reach.
             "jit-lean": (["env", "BIFROST_QUICK_START=0", str(emu)], [str(repeat), "0"])}
    if repeat > 1:
        found["jit-mt"] = ([str(emu)], [str(repeat), "1"])
    return found


def run(engine, exe, timeout, case=None):
    """Per-case results {index: (signal, hx, hv, nzcv, fpsr, hm, run)}; a case missing from the map killed the process."""
    command, arguments = engine
    try:
        done = subprocess.run(command + [str(exe), str(-1 if case is None else case)] + arguments, capture_output=True,
                              text=True, timeout=timeout)
        out = done.stdout
    except subprocess.TimeoutExpired as expired:
        out = expired.stdout.decode(errors="replace") if isinstance(expired.stdout, bytes) else (expired.stdout or "")
    if case is not None:
        return out
    results = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 8 and parts[0].isdigit():
            results[int(parts[0])] = (int(parts[1]), parts[2], parts[3], int(parts[4], 16), int(parts[5], 16), parts[6], int(parts[7]))
    return results


def outcome(result, ignore_fpsr):
    if result is None:
        return ("died",)
    sig, hx, hv, nzcv, fpsr, hm, changed = result
    if sig:
        return ("signal", sig)
    return (hx, hv, nzcv, fpsr & ~ignore_fpsr, hm, bool(changed))


def classify(results, index, ignore_fpsr):
    found = {name: outcome(result.get(index), ignore_fpsr) for name, result in results.items()}
    if len(set(found.values())) == 1:
        return None
    if any(o[0] in ("signal", "died") for o in found.values()):
        return "signal"
    if found["interp"] == found["qemu"]:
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
    results = run_all(emu, exe, timeout, names=("qemu", "jit"))
    valid, missing = [], []
    for index, word in enumerate(candidates):
        q, b = results["qemu"].get(index), results["jit"].get(index)
        if q is None or b is None or q[0]:
            continue
        (missing if b[0] else valid).append(word)
    return valid, missing


def build_pool(emu, out, groups, size, rng, timeout):
    pool, missing = {}, []
    for group in groups:
        found = []
        attempt = 0
        while len(found) < size and attempt < 40:
            candidates = [random_word(rng, group) for _ in range(4000)]
            valid, lost = probe(emu, out / "probe" / group, candidates, rng, timeout)
            found += valid
            missing += lost
            attempt += 1
        pool[group] = found[:size]
    return pool, missing


def make_case(rng, pool, groups, max_length, fpcr, programs, tagged):
    state = random_state(rng, fpcr)
    if not programs:
        return [["w", rng.choice(pool[rng.choice(groups)])] for _ in range(rng.randint(1, max_length))], state
    program = Program(rng, pool, groups, max_length)
    state["tagged"], state["memory"] = tagged, rng.getrandbits(32)
    tags = (0, 0xb4, 0xff) if tagged else (0,)
    state["bases"] = [(program.bases[0], 16 * rng.randrange(4), rng.choice(tags)),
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
    ap.add_argument("--repeat", type=int, default=0,
                    help="times the JIT runs each case (default: 1, with --programs %d)" % PROGRAM_RUNS)
    ap.add_argument("--max-reports", type=int, default=3, help="reported failures per minimized shape")
    ap.add_argument("--max-shrinks", type=int, default=40, help="mismatches to shrink and report; the rest are only counted")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 4))
    ap.add_argument("--timeout", type=int, default=120)
    ap.add_argument("--replay", type=Path)
    args = ap.parse_args()
    if args.replay:
        return replay(args)
    args.repeat = args.repeat or (PROGRAM_RUNS if args.programs else 1)
    groups = [g for g in args.groups.split(",") if g]
    rng = random.Random(args.seed)
    args.out.mkdir(parents=True, exist_ok=True)
    pool, missing = build_pool(args.emu, args.out, groups, args.pool, rng, args.timeout)
    print("pool: " + ", ".join("%s %d words" % (g, len(pool[g])) for g in groups) + "; %d probed words only QEMU runs"
          % len(missing), flush=True)
    groups = [g for g in groups if pool[g]]

    def batch(number):
        local = random.Random("%d/%d" % (args.seed, number))
        cases = [make_case(local, pool, groups, args.max_length, args.fpcr, args.programs, number % 2 == 1) for _ in range(args.cases)]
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
            (args.seed, total, args.max_length, ",".join(groups), (", random FPCR" if args.fpcr else "") +
             (", programs run %d times by the JIT" % args.repeat if args.programs else "")),
            "pool: " + ", ".join("%s %d" % (g, len(pool[g])) for g in groups),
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
