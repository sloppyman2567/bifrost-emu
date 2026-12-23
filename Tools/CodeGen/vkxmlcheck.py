#!/usr/bin/env python3
"""vkxmlcheck.py — audit the hand-written VK rows of thunk_dp.txt against the Khronos registry.

  1. A row outside the generated block belongs to a command with a hand arm (vkmarshalgen.HAND_ARMS), and every such
     command has one. A row for any other command would bypass its generated plan.
  2. Its ARGS column has a pointer exactly where vk.xml has one. A shifted column once handed host drivers raw guest
     addresses (vkCmdUpdateBuffer).

Exit code 0 = clean, 2 = errors found.

Usage: python3 Tools/CodeGen/vkxmlcheck.py [spec] [vk.xml]
"""
import sys
import os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vkmarshalgen as vm
from vkcoverage import BEGIN_MARK, END_MARK, SPEC_DEFAULT, argument_letters


def main():
    spec_path = sys.argv[1] if len(sys.argv) > 1 else SPEC_DEFAULT
    r = vm.Registry(sys.argv[2] if len(sys.argv) > 2 else vm.XML_DEFAULT)
    errors, seen, generated = [], set(), False
    with open(spec_path) as fh:
        for lineno, line in enumerate(fh, 1):
            if line.startswith(BEGIN_MARK):
                generated = True
            elif line.startswith(END_MARK):
                generated = False
            toks = line.split('#', 1)[0].split()
            if generated or len(toks) < 6 or toks[1] != 'VK':
                continue
            name, args = toks[0], toks[2]
            where = f'{spec_path}:{lineno}: {name}'
            if name not in vm.HAND_ARMS:
                errors.append(f'{where}: a hand-written row for a command without a hand arm')
                continue
            if name in seen:
                errors.append(f'{where}: a second row')
            seen.add(name)
            want = argument_letters(r.commands[name])
            if args != want:
                errors.append(f'{where}: ARGS {args}, vk.xml says {want}')
    for name in sorted(set(vm.HAND_ARMS) - seen):
        errors.append(f'{name}: has a hand arm but no row')
    for e in errors:
        print('ERROR ' + e)
    print(f'vkxmlcheck: {len(seen)} hand-written rows, {len(errors)} errors')
    return 2 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
