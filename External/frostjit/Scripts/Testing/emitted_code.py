#!/usr/bin/env python3
"""emitted_code.py — the x86-64 code that FrostJIT makes of common ARM64 code, compared with the code it made before.

    emitted_code.py check  TOOL FILE            fails when the JIT makes other code than FILE says
    emitted_code.py update TOOL FILE ASSEMBLER  writes what it makes now into FILE

FILE (Tests/Host/emitted_code.txt) holds both the ARM64 code and the answers. People write the first part of an entry:

    == add x0, x1, #16          one instruction, or a name and then the instructions, each on a line of its own
        ldr x0, [x1]            that starts with four spaces; a comment starts with #

and `make emitted-code-update` fills in the rest: the instruction words, the code that a new block gets (quick start, or Lean for
what quick start doesn't cover) and the code that a hot one gets (Carry). TOOL is Tests/Host/emitted_code.cpp.

A listing is the block's main path, up to the first jump that always leaves the block. The number after "new" or "hot" counts its
instructions; "cold" is the size in bytes of what comes after it: faults, counters, the other side of a branch. Left out is what
changes without the JIT: padding, addresses inside the process (HOST) and where a jump out of the block goes (exit). Each block is
as it is first made: not linked to others yet, no counts of branches taken, one thread.
"""
import os
import re
import subprocess
import sys
import tempfile

# Every other BIFROST_* switch is dropped. Carry would first count where a branch goes, so it is told not to follow any.
TIERS = {"new": {}, "hot": {"BIFROST_CARRY_AFTER": "0", "BIFROST_NO_CARRY_FOLLOW": "1"}}
# The JIT uses these when the CPU has them, so the answers are for a CPU with all of them.
FEATURES = {"avx2", "bmi1", "bmi2", "fma", "f16c", "aes", "pclmulqdq", "sha_ni", "abm"}
CODE = 0x400000


def read(path):
    """Each entry as (title, ARM64 lines, the lines `update` writes, the comment above it)."""
    entries, comment = [], []
    for line in open(path).read().splitlines():
        if line.startswith("== "):
            entries.append((line[3:].strip(), [], [], comment))
            comment = []
        elif line.startswith("#") or (comment and not line.strip()):
            comment.append(line)
        elif not line.strip():
            continue
        elif line.startswith("    ") and not entries[-1][2]:
            entries[-1][1].append(line.strip())
        else:
            entries[-1][2].append(line.rstrip())
    titles = [entry[0] for entry in entries]
    twice = {title for title in titles if titles.count(title) > 1}
    if twice:
        sys.exit(f"{path}: more than one entry called {', '.join(sorted(twice))}")
    return entries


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


def blocks_of(tool, tier, words):
    """[(pc, code bytes)] of every entry, for new or hot blocks."""
    environment = {name: value for name, value in os.environ.items() if not name.startswith("BIFROST_")}
    environment |= {"BIFROST_PERF_MAP": "1", "BIFROST_JIT_DISK_CACHE": "0", **TIERS[tier]}
    output = subprocess.run([tool], input="".join(" ".join(entry) + "\n" for entry in words), env=environment,
                            capture_output=True, text=True)
    if output.returncode:
        sys.exit(f"{tool} failed ({output.returncode}) in {tier}: {output.stderr.strip()}")
    result = []
    for line in output.stdout.splitlines():
        first, second = line.split()
        if first == "piece":
            result.append([])
        else:
            # A loop may run long enough to be translated again: that one depends on time, and "hot" shows it.
            if int(first, 16) not in [pc for pc, _ in result[-1]]:
                result[-1].append((int(first, 16), bytes.fromhex(second)))
    return result


def disassemble(blocks):
    """The x86-64 text of each block, as [(offset, text)], from one objdump run."""
    image, starts = bytearray(), []
    for _, code in blocks:
        starts.append(len(image))
        image += code + b"\xcc" * 32
    with tempfile.NamedTemporaryFile() as file:
        file.write(image)
        file.flush()
        listing = subprocess.run(["objdump", "-D", "-b", "binary", "-m", "i386:x86-64", "-M", "intel", "--no-show-raw-insn", "-w", "-z", file.name],
                                 capture_output=True, text=True, check=True, env={**os.environ, "LC_ALL": "C"}).stdout
    result, block = [[] for _ in blocks], 0
    for line in listing.splitlines():
        if found := re.match(r"\s*([0-9a-f]+):\s+(.*)", line):
            at = int(found[1], 16)
            while block + 1 < len(starts) and at >= starts[block + 1]:
                block += 1
            if at < starts[block] + len(blocks[block][1]):
                result[block].append((at - starts[block], re.sub(r"\s+", " ", found[2].split("#")[0]).strip()))
    return [main_path(pc, code, start, text) for (pc, code), start, text in zip(blocks, starts, result)]


def main_path(pc, code, start, text):
    """The block's code up to the first jump that always leaves it, without what changes from run to run, and the bytes after it.
    A jump that always goes on further down in the block takes the path there."""
    lines, targets, end, reaches = [], set(), len(code), 0
    for index, (offset, line) in enumerate(text):
        following = text[index + 1][0] if index + 1 < len(text) else len(code)
        if re.match(r"int3|(data16 |cs )*nop|xchg ax,ax", line):
            continue
        leaves = line == "ret" or line.startswith("jmp QWORD")
        if jump := re.match(r"(?:rex\.W )?(j\w+|call) 0x([0-9a-f]+)$", line):
            to = int(jump[2], 16) - start
            inside = 0 <= to < len(code)
            line = (jump[1], to) if inside else f"{jump[1]} exit"
            # Quick start leaves through a call, with the block's pc behind it as data.
            leaves = not inside and (jump[1] == "jmp" or pc.to_bytes(8, "little") in code[following:following + 12])
            if inside:
                targets.add(to)
                if jump[1] == "jmp":
                    reaches = max(reaches, to)
        else:
            line = re.sub(r"\[rip[+-]0x[0-9a-f]+\]", "[HOST]", line)
            line = re.sub(r"\b0x[5-7][0-9a-f]{11}\b", "HOST", line)  # the program, its heap and its mappings
        lines.append((offset, line))
        if leaves and offset >= reaches:
            end = following
            break
    names = {offset: f"L{number}" for number, offset in enumerate(sorted(to for to in targets if to < end), 1)}
    listing, waiting = [], sorted(names)
    for offset, line in lines:
        while waiting and waiting[0] <= offset:
            listing.append(names[waiting.pop(0)] + ":")
        listing.append(line if isinstance(line, str) else f"{line[0]} {names.get(line[1], 'cold')}")
    return listing, len(code) - end


def answers(tool, words):
    """Per entry {tier: (instructions on the main path, bytes of cold code, listing)}."""
    result = [{} for _ in words]
    for tier in TIERS:
        made = blocks_of(tool, tier, words)
        for index, blocks in enumerate(made):
            if not blocks:
                sys.exit(f"entry {index} was not translated in {tier}")
        texts = iter(disassemble([block for blocks in made for block in blocks]))
        for index, blocks in enumerate(made):
            listing, count, cold = [], 0, 0
            for number, (pc, _) in enumerate(blocks):
                path, rest = next(texts)
                count, cold = count + sum(not line.endswith(":") for line in path), cold + rest
                if number:
                    listing.append(f"block at +{pc - CODE:#x}:")
                listing += path
            result[index][tier] = (count, cold, listing)
    return result


def written(words, answer):
    """The lines of an entry that `update` writes."""
    lines, last = ["words " + " ".join(words)], None
    for tier, (count, cold, listing) in answer.items():
        same = " (the same)" if listing == last else ""
        lines.append(f"{tier}: {count}, cold {cold}{same}")
        if not same:
            lines += ["    " + line for line in listing]
        last = listing
    return lines


def counts(lines):
    return {found[1]: int(found[2]) for line in lines if (found := re.match(r"(new|hot): (\d+)", line))}


def report(entries, now):
    """Names what changed, the entries that got longer first."""
    changes = []
    for (title, _, before, _), after in zip(entries, now):
        if before == after:
            continue
        old, new = counts(before), counts(after)
        parts = [f"{tier} {old[tier]} -> {new[tier]}" for tier in TIERS if tier in old and old[tier] != new[tier]]
        change = sum(new[tier] - old[tier] for tier in TIERS if tier in old)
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
        words = [lines[0].split()[1:] if lines and lines[0].startswith("words ") else [] for _, _, lines, _ in entries]
        if new := [entry[0] for entry, code in zip(entries, words) if not code]:
            sys.exit(f"{path}: {len(new)} entries have no answers yet, the first is {new[0]}; run `make emitted-code-update`")
    now = [written(code, answer) for code, answer in zip(words, answers(tool, words))]
    changes = report(entries, now)
    if mode == "check":
        if changes:
            sys.exit("The JIT makes other code than Tests/Host/emitted_code.txt says. If that is meant, run "
                     "`make emitted-code-update` and commit the file.")
        print(f"emitted-code: {len(entries)} entries, as before")
        return
    with open(path, "w") as file:
        file.write("\n".join("\n".join([*comment, f"== {title}", *("    " + line for line in arm), *lines]) + "\n"
                             for (title, arm, _, comment), lines in zip(entries, now)))
    print(f"emitted-code: wrote {len(entries)} entries")


if __name__ == "__main__":
    main()
