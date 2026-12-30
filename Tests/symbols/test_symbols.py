#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
Check the symbol module that orbtop, orbstat and orbprofile use, one instruction at a time.

    test_symbols.py --symlook <symlook> --images <dir> --addresses <dir> --data <dir> [--make]

Every instruction of every test image is looked up, and so is every other address in its code, some that are
nowhere near it and the ones that stand for an interrupt. Two things are checked. The file, function and line
of each instruction have to be the ones that the binutils gave when the lists of addresses were made (those
are the lists that the orbtop tests use). Then the whole of what came back, which includes what sort of
instruction it is and where it branches to, has to be the same as the expected output in the data directory.
"""

import argparse
import gzip
import os
import subprocess
import sys

IMAGES = (
    ('flowtest',      'flowtest.elf'),
    ('flowtest_f427', 'flowtest_f427.elf'),
    ('mixed',         'loader/mixed.elf'),
    ('nodebug',       'loader/nodebug.elf'),
    ('zero',          'loader/zero.elf'),
)

# Functions that the binutils are wrong about (see the orbtop tests)
DISTRUST = {'zero': ('at_zero',)}

STRANGERS = (0x00000004, 0x10000000, 0x5ffffffe, 0xe000e010, 0xffffff7e, 0xffffff80, 0xfffffff9, 0xfffffffd)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--symlook', required=True)
    ap.add_argument('--images', required=True)
    ap.add_argument('--addresses', required=True)
    ap.add_argument('--data', required=True)
    ap.add_argument('--make', action='store_true')
    args = ap.parse_args()
    errors = 0

    for name, elffile in IMAGES:
        where = {}
        others = []

        with open(os.path.join(args.addresses, name + '.addr')) as f:
            for line in f:
                p = line.rstrip('\n').split('\t')

                if p[0] == 'I':
                    where[int(p[1], 16)] = (p[2], p[4], p[3])
                elif p[0] == 'B':
                    others.append(int(p[1], 16))

        asked = sorted(where) + others + list(STRANGERS)
        got = {}

        for mode in ('demangle', 'plain'):
            r = subprocess.run([args.symlook, os.path.join(args.images, elffile), mode], input=''.join('%08x\n' % a for a in asked),
                               capture_output=True, text=True, timeout=60)

            if r.returncode:
                print('%s: symlook failed: %s' % (name, r.stderr.strip()))
                errors += 1

            got[mode] = r.stdout

        checked = set()

        for line in got['demangle'].split('\n'):
            p = line.split('\t')

            if len(p) > 3 and p[0] != 'C' and int(p[0], 16) in where:
                want = where[int(p[0], 16)]
                checked.add(p[0])

                if want[1] in DISTRUST.get(name, ()):
                    want, p = want[:2], p[:3]

                if tuple(p[1:1 + len(want)]) != want:
                    errors += 1
                    print('%s: %s is %s and the binutils make it %s' % (name, p[0], '::'.join(p[1:4]), '::'.join(want)))

        if len(checked) != len(where):
            errors += 1
            print('%s: %d of %d instructions were found' % (name, len(checked), len(where)))

        text = '--- demangled\n%s--- plain\n%s' % (got['demangle'], got['plain'])
        goldfile = os.path.join(args.data, name + '.expected.gz')

        if args.make:
            with gzip.GzipFile(goldfile, 'wb', mtime=0) as f:
                f.write(text.encode())
        else:
            with gzip.open(goldfile, 'rt') as f:
                want = f.read().split('\n')

            wrong = [(a, b) for a, b in zip(want, text.split('\n')) if a != b]

            if wrong or len(want) != len(text.split('\n')):
                errors += 1
                print('%s: %d lines are not what was expected' % (name, len(wrong)))

                for a, b in wrong[:10]:
                    print('    expected %s\n    got      %s' % (a.replace('\t', ' '), b.replace('\t', ' ')))

        print('%s: %d instructions and %d other addresses' % (name, len(where), len(asked) - len(where)))

    print('%d errors' % errors)
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
