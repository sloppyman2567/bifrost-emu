#!/usr/bin/env python3
"""emitted_code.py — the x86-64 code that FrostJIT runs for common ARM64 code, compared with the code it ran before.

    emitted_code.py check  TOOL FILE            fails when the JIT makes other code than FILE says
    emitted_code.py update TOOL FILE ASSEMBLER  writes what it makes now into FILE

FILE (Tests/Host/emitted_code.txt) holds both the ARM64 code and the answers. People write the first part of an entry:

    == add x0, x1, #16          one instruction, or a name and then the instructions, each on a line of its own
        ldr x0, [x1]            that starts with four spaces; a comment starts with #
    given x2 = 6, [x0+8] = x1   what it starts with, if it needs more than the usual (see TOOL): registers, 64-bit words of memory

and `make emitted-code-update` fills in the rest: the instruction words, and the x86-64 code of

    new     a new block (quick start, or Lean for what quick start doesn't cover)
    hot     a hot one (Carry)
    app     a hot one in an Android app: several threads, tagged addresses, no checks before plain accesses

TOOL (Tests/Host/emitted_code.cpp) steps through the code, so a listing has the instructions that ran, in order, and the number in front
counts them. Behind it is how many of them read and write memory: the ARM64 code's own loads and stores, and the guest registers that
the JIT keeps there. Of a loop it has one pass. "bytes" is the size of all the code, with what did not run: faults, counters, the other side
of a branch. A jump that was not taken is marked "no". Left out is what changes without the JIT: padding, addresses inside the process
(HOST), where a jump out of the block goes (exit), and the C functions that the code calls.
"""
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

# Every other BIFROST_* switch is dropped. Carry would first count where a branch goes, so it is told not to follow any.
# As it is first made: "hot" would first count where a branch goes, so it is told not to follow any.
HOT = {"BIFROST_CARRY_AFTER": "0", "BIFROST_NO_CARRY_FOLLOW": "1"}
TIERS = {"new": ([], {}), "hot": ([], HOT), "app": (["app"], HOT)}  # the tool's arguments and switches; no other BIFROST_* reaches it
# The JIT uses these when the CPU has them, so the answers are for a CPU with all of them.
FEATURES = {"avx2", "bmi1", "bmi2", "fma", "f16c", "aes", "pclmulqdq", "sha_ni", "abm"}
CODE, DATA = 0x400000, 0x610000  # as in TOOL: where the code is, and x0 (x1 to x15 follow, 0x100 bytes apart)


def read(path):
    """Each entry as (title, ARM64 lines, the lines `update` writes, the comment above it, its `given` line)."""
    entries, comment = [], []
    for line in open(path).read().splitlines():
        if line.startswith("== "):
            entries.append([line[3:].strip(), [], [], comment, ""])
            comment = []
        elif line.startswith("#") or (comment and not line.strip()):
            comment.append(line)
        elif not line.strip():
            continue
        elif line.startswith("given "):
            entries[-1][4] = line.strip()
        elif line.startswith("    ") and not entries[-1][2]:
            entries[-1][1].append(line.strip())
        else:
            entries[-1][2].append(line.rstrip())
    titles = [entry[0] for entry in entries]
    twice = {title for title in titles if titles.count(title) > 1}
    if twice:
        sys.exit(f"{path}: more than one entry called {', '.join(sorted(twice))}")
    return entries


def start_values(title, given):
    """A `given` line for TOOL: "given x2 = 6, [x0+8] = x1" is "x2=6 610008=610100"."""
    def number(text):
        register = re.fullmatch(r"x(\d|1[0-5])", text)
        return DATA + int(register[1]) * 0x100 if register else int(text, 0)
    result = []
    for part in given.removeprefix("given").split(",") if given else []:
        place, value = (side.strip() for side in part.split("="))
        if memory := re.fullmatch(r"\[(x\d+)(?:\s*\+\s*(\w+))?\]", place):
            place = f"{number(memory[1]) + int(memory[2] or '0', 0):x}"
        elif not re.fullmatch(r"x\d+", place):
            sys.exit(f"{title}: can't set {place}")
        result.append(f"{place}={number(value):x}")
    return " ".join(result)


def assemble(entries, assembler):
    """Each entry's instruction words, from one assembler run."""
    source = [".arch armv8.6-a+crypto+sha3+rcpc"]
    for index, (title, arm, *_) in enumerate(entries):
        source += [f".section .text.e{index},\"ax\"", *(arm or [title])]
    with tempfile.TemporaryDirectory() as work:
        with open(f"{work}/e.s", "w") as file:
            file.write("\n".join(source) + "\n")
        done = subprocess.run([*assembler.split(), "-c", f"{work}/e.s", "-o", f"{work}/e.o"], capture_output=True, text=True)
        if done.returncode:
            lines = [line for line in done.stderr.splitlines() if "Error" in line]
            for line in lines:
                number = int(re.search(r"e\.s:(\d+)", line)[1])
                print(f"{source[number - 1]}: {line.split('Error: ')[-1]}", file=sys.stderr)
            sys.exit(done.stderr if not lines else 1)
        listing = subprocess.run([assembler.split()[0].removesuffix("gcc") + "objdump", "-d", "-z", f"{work}/e.o"],
                                 capture_output=True, text=True, check=True).stdout
    words = [[] for _ in entries]
    for line in listing.splitlines():
        if section := re.match(r"Disassembly of section \.text\.e(\d+)", line):
            current = words[int(section[1])]
        elif code := re.match(r"\s+[0-9a-f]+:\s+([0-9a-f]{8})\s", line):
            current.append(code[1])
    return words


def run(tool, tier, pieces):
    """Of every piece the tier's blocks, as (pc, code bytes), and what ran, as (block number, offset)."""
    arguments, switches = TIERS[tier]
    environment = {name: value for name, value in os.environ.items() if not name.startswith("BIFROST_")}
    environment |= {"BIFROST_PERF_MAP": "1", "BIFROST_JIT_DISK_CACHE": "0", **switches}
    output = subprocess.run([tool, *arguments], input="".join(piece + "\n" for piece in pieces), env=environment,
                            capture_output=True, text=True)
    if output.returncode:
        sys.exit(f"{tool} failed ({output.returncode}) in {tier}: {output.stderr.strip()}")
    result = []
    for line in output.stdout.splitlines():
        kind, *rest = line.split()
        if kind == "piece":
            result.append(([], []))
        elif kind == "block":
            result[-1][0].append((int(rest[0], 16), bytes.fromhex(rest[1])))
        else:
            result[-1][1].extend((int(block), int(offset, 16)) for block, offset in (step.split(":") for step in rest))
    return result


def disassemble(blocks):
    """Per block {offset: (x86-64 text, the offset it jumps to)}, from one objdump run. Padding is left out."""
    image, starts = bytearray(), []
    for _, code in blocks:
        starts.append(len(image))
        image += code + b"\xcc" * 32
    with tempfile.NamedTemporaryFile() as file:
        file.write(image)
        file.flush()
        listing = subprocess.run(["objdump", "-D", "-b", "binary", "-m", "i386:x86-64", "-M", "intel", "--no-show-raw-insn", "-w", "-z", file.name],
                                 capture_output=True, text=True, check=True, env={**os.environ, "LC_ALL": "C"}).stdout
    result, block = [{} for _ in blocks], 0
    for line in listing.splitlines():
        if found := re.match(r"\s*([0-9a-f]+):\s+(.*)", line):
            at = int(found[1], 16)
            while block + 1 < len(starts) and at >= starts[block + 1]:
                block += 1
            text = re.sub(r"\s+", " ", found[2].split("#")[0]).strip()
            if re.match(r"int3|(data16 |cs )*nop|xchg ax,ax", text):
                continue
            jump = re.match(r"(?:rex\.W )?(j\w+|call) 0x([0-9a-f]+)$", text)
            if not jump:
                text = re.sub(r"\[rip[+-]0x[0-9a-f]+\]", "[HOST]", text)
                text = re.sub(r"\b0x[5-7][0-9a-f]{11}\b", "HOST", text)  # the program, its heap and its mappings
            result[block][at - starts[block]] = (jump[1] if jump else text, int(jump[2], 16) - starts[block] if jump else None)
    return result


def a_pass(steps):
    """Where the first loop in `steps` begins and the length of one pass, or None. Between two passes nothing else may run."""
    seen = {}
    for index, step in enumerate(steps):
        if step in seen:
            begin, length = seen[step], index - seen[step]
            if steps[begin:index] == steps[index:index + length]:
                return begin, length
        seen[step] = index
    return None


# With memory as the first operand: these only write it, these only read it, and any other instruction does both.
WRITES = re.compile(r"v?mov\w*|set\w+|v?pextr\w|v?extract\w+|v?cvtps2ph|stmxcsr")
READS = re.compile(r"cmp|test|bt|v?u?comis[sd]|push|call|jmp|i?mul|i?div|ldmxcsr|prefetch\w*")


def memory_use(lines):
    """How many of the instructions read memory, and how many write it."""
    reads = writes = 0
    for line in lines:
        name, _, operands = line.removeprefix("lock ").partition(" ")
        if name in ("push", "pushf", "call"):
            writes += 1
        elif name in ("pop", "popf", "ret"):
            reads += 1
        if "[" not in operands or name == "lea":
            continue
        first = "[" in operands.split(",")[0]
        reads += not (first and WRITES.fullmatch(name))
        writes += first and not READS.fullmatch(name)
    return reads, writes


def listing_of(blocks, texts, ran):
    """((instructions that ran, memory reads, memory writes), of one pass if it is a loop; those before and after the loop, or None;
    the listing)."""
    lines = []
    ran = [(block, offset) for block, offset in ran if offset in texts[block]]
    last = len(ran) - 1
    for index, (block, offset) in enumerate(ran):
        text, target = texts[block][offset]
        if target is not None:
            inside = 0 <= target < len(blocks[block][1])
            goes_on = index < last and ran[index + 1][0] == block  # in this block: at the next instruction or at the target
            if not inside:
                text += " no" if goes_on and text not in ("jmp", "call") else " exit"
            elif not goes_on or ran[index + 1][1] != target:
                text += " no"
        lines.append(text)
    loop = a_pass(ran)
    if not loop:
        return (len(lines), *memory_use(lines)), None, lines
    begin, length = loop
    end = begin
    while ran[end:end + length] == ran[begin:begin + length]:
        end += length
    # The last pass begins like the others: only what it does otherwise counts as coming after the loop.
    body, rest = lines[begin:begin + length], lines[end:]
    while rest and rest[0] == body[len(lines) - end - len(rest)]:
        del rest[0]
    return (length, *memory_use(body)), (begin, len(rest)), [*lines[:begin], "each pass:", *body, "leaving it:", *rest]


def answers(tool, pieces):
    """Per piece {tier: ((instructions, reads, writes), the loop's (before, after) or None, bytes of code, listing)}."""
    with ThreadPoolExecutor() as pool:
        tiers = dict(zip(TIERS, pool.map(lambda tier: run(tool, tier, pieces), TIERS)))
    result = [{} for _ in pieces]
    for tier, made in tiers.items():
        texts = iter(disassemble([block for blocks, _ in made for block in blocks]))
        for index, (blocks, ran) in enumerate(made):
            count, loop, listing = listing_of(blocks, [next(texts) for _ in blocks], ran)
            result[index][tier] = (count, loop, sum(len(code) for _, code in blocks), listing)
    return result


def written(words, answer):
    """The lines of an entry that `update` writes."""
    lines, last = ["words " + " ".join(words)], None
    for tier, ((count, reads, writes), loop, size, listing) in answer.items():
        around = f" a pass, {loop[0]} before, {loop[1]} after" if loop else ""
        same = " (the same)" if listing == last else ""
        lines.append(f"{tier}: {count}{around}, {reads} reads, {writes} writes, {size} bytes{same}")
        if not same:
            lines += ["    " + line for line in listing]
        last = listing
    return lines


def counts(lines):
    """Per tier {"": instructions, "reads": ..., "writes": ...}."""
    result = {}
    for line in lines:
        if found := re.match(r"(\w+): (\d+)", line):
            result[found[1]] = {"": int(found[2]), **{name: int(number) for number, name in re.findall(r"(\d+) (reads|writes)", line)}}
    return result


def report(entries, now):
    """Names what changed, the entries that got longer first."""
    changes = []
    for (title, _, before, *_), after in zip(entries, now):
        if before == after:
            continue
        old, new = counts(before), counts(after)
        parts = [f"{tier} {name + ' ' if name else ''}{was} -> {new[tier][name]}" for tier in TIERS if tier in old
                 for name, was in old[tier].items() if was != new[tier][name]]
        change = sum(new[tier][""] - old[tier][""] for tier in TIERS if tier in old)
        changes.append((-change, title, ", ".join(parts) or ("other code, as long as before" if old else "new")))
    for _, title, text in sorted(changes):
        print(f"  {title}: {text}")
    longer, shorter = sum(change < 0 for change, *_ in changes), sum(change > 0 for change, *_ in changes)
    if changes:
        print(f"{len(changes)} of {len(entries)} entries changed: {longer} longer, {shorter} shorter")
    return changes


def main():
    if len(sys.argv) not in (4, 5) or sys.argv[1] not in ("check", "update"):
        sys.exit(__doc__)
    mode, tool, path = sys.argv[1:4]
    with open("/proc/cpuinfo") as file:
        flags = set(next((line for line in file if line.startswith("flags")), "").split())
    if missing := FEATURES - flags:
        print(f"emitted-code: skipped, the answers are for a CPU that also has {', '.join(sorted(missing))}")
        return
    entries = read(path)
    if mode == "update":
        words = assemble(entries, sys.argv[4])
    else:
        words = [lines[0].split()[1:] if lines and lines[0].startswith("words ") else [] for _, _, lines, *_ in entries]
        if new := [entry[0] for entry, code in zip(entries, words) if not code]:
            sys.exit(f"{path}: {len(new)} entries have no answers yet, the first is {new[0]}; run `make emitted-code-update`")
    pieces = [f"{' '.join(code)} {start_values(entry[0], entry[4])}" for entry, code in zip(entries, words)]
    now = [written(code, answer) for code, answer in zip(words, answers(tool, pieces))]
    changes = report(entries, now)
    if mode == "check":
        if changes:
            sys.exit("The JIT makes other code than Tests/Host/emitted_code.txt says. If that is meant, run "
                     "`make emitted-code-update` and commit the file.")
        print(f"emitted-code: {len(entries)} entries, as before")
        return
    with open(path, "w") as file:
        file.write("\n".join("\n".join([*comment, f"== {title}", *("    " + line for line in arm), *([given] if given else []), *lines]) + "\n"
                             for (title, arm, _, comment, given), lines in zip(entries, now)))
    print(f"emitted-code: wrote {len(entries)} entries")


if __name__ == "__main__":
    main()
