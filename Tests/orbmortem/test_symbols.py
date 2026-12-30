#!/usr/bin/env python3
"""
Check the function and source line tables that orbmortem builds from an image.

The reference is what the toolchain says about the same image; 'nm -n -S' output for the
functions, and addr2line for the source line of every instruction address. Both are stored
alongside the image so that the toolchain is not needed to run the test, only to make
new reference files (--make-lines).

  Functions : every function symbol with a size must be in the table with the same extent,
              the table must be in order, and no two entries may overlap.
  Lines     : the table must be in order with no overlaps, each line must lie within one
              function (or none), and every address inside a function must be attributed
              to the same file and line as the toolchain attributes it to.
"""

import argparse
import bisect
import gzip
import os
import subprocess
import sys


def read_sym(filename, only=None):
    funcs = {}

    with open(filename) as f:
        for line in f:
            p = line.split()

            if len(p) == 4 and p[2] in 'Tt' and not p[3].startswith('$') and (only is None or p[3] in only):
                funcs[p[3]] = (int(p[0], 16) & ~1, int(p[1], 16))

    return funcs


def function_names(elf, readelf):
    """Names of the symbols that are functions, as opposed to data that happens to be in with the code"""
    r = subprocess.run([readelf, '-sW', elf], capture_output=True, text=True, check=True)
    return {p[7] for p in (l.split() for l in r.stdout.split('\n')) if len(p) == 8 and p[3] == 'FUNC'}


def make_lines(elf, sym, out, addr2line, readelf):
    addrs = []
    funcs = read_sym(sym, function_names(elf, readelf))

    for name, (addr, size) in sorted(funcs.items(), key=lambda x: x[1]):
        addrs += range(addr, addr + size, 2)

    r = subprocess.run([addr2line, '-a', '-e', elf] + ['0x%x' % a for a in addrs], capture_output=True, text=True, check=True)
    lines = r.stdout.split('\n')

    with gzip.open(out, 'wt') as f:
        for name, (addr, size) in sorted(funcs.items(), key=lambda x: x[1]):
            f.write('F %s %08x %x\n' % (name, addr, size))

        for i in range(0, len(lines) - 1, 2):
            where = lines[i + 1].split(' ')[0]
            name, _, line = where.rpartition(':')
            f.write('%s %s %s\n' % (lines[i][2:], os.path.basename(name), line))

    print('%d addresses written to %s' % (len(addrs), out))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--elf', required=True)
    ap.add_argument('--sym', required=True)
    ap.add_argument('--lines', required=True)
    ap.add_argument('--disclass')
    ap.add_argument('--make-lines', action='store_true', help='Write the lines file, using addr2line, instead of testing')
    ap.add_argument('--addr2line', default='arm-none-eabi-addr2line')
    ap.add_argument('--readelf', default='arm-none-eabi-readelf')
    ap.add_argument('--max-report', type=int, default=20)
    args = ap.parse_args()

    if args.make_lines:
        make_lines(args.elf, args.sym, args.lines, args.addr2line, args.readelf)
        return 0

    r = subprocess.run([args.disclass, 'sym', args.elf], capture_output=True, text=True)

    if r.returncode:
        print('disclass failed: %s' % r.stderr)
        return 1

    funcs = []
    lines = []
    errors = []

    for line in r.stdout.split('\n'):
        p = line.split()

        if not p:
            continue

        if p[0] == 'F':
            # F <low> <high> <where it was found> <file> <line> <name>
            funcs.append((int(p[1], 16), int(p[2], 16), p[6]))
        elif p[0] == 'L':
            lines.append((int(p[1], 16), int(p[2], 16), os.path.basename(p[3]), int(p[4]), p[5]))
        elif p[0] == 'X':
            errors.append('Lookup inconsistency: %s' % line)

    # ---- Functions
    for a, b in zip(funcs, funcs[1:]):
        if b[0] <= a[1]:
            errors.append('Functions %s and %s overlap or are out of order' % (a[2], b[2]))

    have = {f[2]: f for f in funcs}
    want = {}

    with gzip.open(args.lines, 'rt') as f:
        for ref in f:
            p = ref.split()

            if p[0] == 'F':
                want[p[1]] = (int(p[2], 16), int(p[3], 16))

    for name, (addr, size) in sorted(want.items(), key=lambda x: x[1]):
        if size == 0:
            continue

        f = have.get(name)

        if f is None:
            errors.append('Function %s (%08x) is not in the table' % (name, addr))
        elif (f[0], f[1]) != (addr, addr + size - 1):
            errors.append('Function %s is %08x-%08x, should be %08x-%08x' % (name, f[0], f[1], addr, addr + size - 1))

    # ---- Lines
    for a, b in zip(lines, lines[1:]):
        if b[0] <= a[1]:
            errors.append('Lines at %08x and %08x overlap or are out of order' % (a[0], b[0]))

    for lo, hi, _, _, fn in lines:
        if hi < lo:
            errors.append('Line at %08x ends before it starts' % lo)

        # (A line can run on past the end of its function; literal pools belong to nothing else)
        inside = [f for f in funcs if f[0] <= lo <= f[1]]

        if (inside[0][2] if inside else '-') != fn:
            errors.append('Line at %08x is attributed to %s, should be %s' % (lo, fn, inside[0][2] if inside else 'nothing'))

    starts = [l[0] for l in lines]
    checked = 0

    with gzip.open(args.lines, 'rt') as f:
        for ref in f:
            if ref.startswith('F '):
                continue

            addr, name, line = ref.split()
            addr = int(addr, 16)

            if name == '??' or not line.isdigit() or int(line) == 0:
                continue

            i = bisect.bisect_right(starts, addr) - 1
            got = lines[i] if i >= 0 and lines[i][0] <= addr <= lines[i][1] else None
            checked += 1

            if got is None:
                errors.append('%08x has no line, should be %s:%s' % (addr, name, line))
            elif (got[2], got[3]) != (name, int(line)):
                errors.append('%08x is %s:%d, should be %s:%s' % (addr, got[2], got[3], name, line))

    for e in errors[:args.max_report]:
        print('  ' + e)

    print('%d functions, %d lines, %d addresses checked against the toolchain, %d errors' %
          (len(funcs), len(lines), checked, len(errors)))
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
