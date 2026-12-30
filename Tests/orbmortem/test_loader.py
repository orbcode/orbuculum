#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
Check what the loader makes of images that are awkward in one way or another.

test_symbols.py checks the function and line tables for an ordinary image. This one is for the rest;
code with no debug information, C++, functions that are in more than one place, code at address
zero, and an image that changes after it has been read. The images are built by target/loader/Makefile
and are kept, with what the toolchain says is in them, in data/loader. The toolchain is only needed to
make those (--make), not to run the test.

The reference for an image (.ref) has a line for every function in its symbol table, and a line for
every address in those functions;

  S <address> <size> <binding> <name> <demangled name>      (separated by tabs)
  A <address> <file> <line>                                 (?? and 0 where the toolchain has none)

Checked for every image, with names as they come and again with them demangled;

  Tables    : Functions and lines are each in order with no overlaps, every address finds the function
              it is in, and every line is attributed to the function it is in.
  Functions : Every function in the symbol table is found, with the extent that the symbol table gives
              it, with the right name, and from the debug information if there is some for it.
  Lines     : Every address is attributed to the file and line that the toolchain attributes it to.

...and then what each image is there to show, which is in the functions below.
"""

import argparse
import bisect
import os
import re
import shutil
import subprocess
import sys
import tempfile


# ---- Making the reference

def make_ref(elf, ref, readelf, addr2line, cxxfilt):
    header = subprocess.run([readelf, '-h', elf], capture_output=True, text=True, check=True).stdout
    arm = bool(re.search(r'Machine:\s+ARM', header))
    r = subprocess.run([readelf, '-sW', elf], capture_output=True, text=True, check=True)
    syms = []

    for line in r.stdout.split('\n'):
        p = line.split()

        if len(p) == 8 and p[3] == 'FUNC' and p[6] != 'UND':
            # Bit 0 of the address of a Thumb function is not part of the address
            syms.append((int(p[1], 16) & (~1 if arm else ~0), int(p[2], 0), p[4], p[7]))

    syms.sort()
    names = subprocess.run([cxxfilt], input='\n'.join(s[3] for s in syms), capture_output=True, text=True, check=True).stdout.split('\n')
    addrs = sorted({a for addr, size, _, _ in syms for a in range(addr, addr + size, 2 if arm else 1)})
    r = subprocess.run([addr2line, '-a', '-e', elf] + ['0x%x' % a for a in addrs], capture_output=True, text=True, check=True)
    lines = r.stdout.split('\n')

    with open(ref, 'w') as f:
        for (addr, size, bind, name), demangled in zip(syms, names):
            f.write('S\t%08x\t%x\t%s\t%s\t%s\n' % (addr, size, bind, name, demangled))

        for i in range(0, len(lines) - 1, 2):
            where = lines[i + 1].split(' ')[0]
            name, _, line = where.rpartition(':')
            f.write('A\t%s\t%s\t%s\n' % (lines[i][2:].rjust(8, '0')[-8:], os.path.basename(name), line if line.isdigit() else '0'))

    print('%d functions and %d addresses written to %s' % (len(syms), len(addrs), ref))


def read_ref(ref):
    syms = []
    addrs = {}

    with open(ref) as f:
        for line in f:
            p = line.rstrip('\n').split('\t')

            if p[0] == 'S':
                syms.append({'addr': int(p[1], 16), 'size': int(p[2], 16), 'bind': p[3], 'name': p[4], 'demangled': p[5]})
            elif p[0] == 'A':
                addrs[int(p[1], 16)] = (p[2], int(p[3]))

    return syms, addrs


# ---- What the loader says

class Loaded:
    def __init__(self, disclass, elf, *options):
        r = subprocess.run([disclass, 'sym', elf] + list(options), capture_output=True, text=True)
        self.ok = r.returncode == 0
        self.stderr = r.stderr
        self.funcs = []
        self.lines = []
        self.faults = []
        self.can_demangle = False

        for line in r.stdout.split('\n'):
            p = line.split(' ', 6)

            if p[0] == 'C':
                self.can_demangle = 'demangle=1' in p
            elif p[0] == 'F':
                self.funcs.append({'low': int(p[1], 16), 'high': int(p[2], 16), 'debug': p[3] == 'D', 'file': p[4],
                                   'line': int(p[5]), 'name': p[6]})
            elif p[0] == 'L':
                p = line.split(' ', 5)
                self.lines.append({'low': int(p[1], 16), 'high': int(p[2], 16), 'file': p[3], 'line': int(p[4]), 'function': p[5]})
            elif p[0] == 'X':
                self.faults.append('Lookup inconsistency: %s' % line)

    def named(self, name):
        return [f for f in self.funcs if f['name'] == name]

    def at(self, addr):
        return next((f for f in self.funcs if f['low'] == addr), None)


def unclone(name):
    """A part of a function that the compiler has split off is still that function"""
    return re.sub(r' \[clone [^\]]*\]$', '', name)


def check_common(got, syms, addrs, demangled, errors, distrust=None):
    errors += got.faults

    # ---- Tables
    for a, b in zip(got.funcs, got.funcs[1:]):
        if b['low'] <= a['high']:
            errors.append('Functions %s and %s overlap or are out of order' % (a['name'], b['name']))

    for a, b in zip(got.lines, got.lines[1:]):
        if b['low'] <= a['high']:
            errors.append('Lines at %08x and %08x overlap or are out of order' % (a['low'], b['low']))

    for l in got.lines:
        inside = next((f['name'] for f in got.funcs if f['low'] <= l['low'] <= f['high']), '-')

        if inside != l['function']:
            errors.append('Line at %08x is attributed to %s, should be %s' % (l['low'], l['function'], inside))

    # ---- Functions
    here = {}

    for s in syms:
        here.setdefault(s['addr'], []).append(s)

    for addr, aliases in sorted(here.items()):
        f = got.at(addr)
        sized = [s for s in aliases if s['size']]
        debug = addrs.get(addr, ('??', 0))[1] != 0

        if f is None:
            errors.append('Function %s (%08x) is not in the table' % (aliases[0]['name'], addr))
            continue

        if sized and f['high'] not in [addr + s['size'] - 1 for s in sized]:
            errors.append('Function %s is %08x-%08x, should end at %08x' % (f['name'], f['low'], f['high'], addr + sized[0]['size'] - 1))

        if sized and f['debug'] != debug:
            errors.append('Function %s was found in the %s, should be the %s' % (
                f['name'], 'debug information' if f['debug'] else 'symbol table', 'debug information' if debug else 'symbol table'))

        if demangled:
            if f['name'] not in [unclone(s['demangled']) for s in aliases]:
                errors.append('Function at %08x is called %s, should be %s' % (addr, f['name'], unclone(aliases[0]['demangled'])))
        elif f['debug']:
            # The name in the debug information is the name as it is written in the source, with nothing around it.
            # (The arguments of a template are spelt differently there, so those are left out of it.)
            if not any(re.search(r'(^|[^\w])' + re.escape(f['name'].split('<')[0]) + r'($|[^\w])', s['demangled']) for s in aliases):
                errors.append('Function at %08x is called %s, which is no part of %s' % (addr, f['name'], aliases[0]['demangled']))
        elif f['name'] not in [s['name'] for s in aliases]:
            errors.append('Function at %08x is called %s, should be %s' % (addr, f['name'], aliases[0]['name']))

    # ---- Lines
    starts = [l['low'] for l in got.lines]
    checked = 0

    for addr, (name, line) in sorted(addrs.items()):
        if not line or (distrust and distrust(addr)):
            continue

        i = bisect.bisect_right(starts, addr) - 1
        l = got.lines[i] if i >= 0 and got.lines[i]['low'] <= addr <= got.lines[i]['high'] else None
        checked += 1

        if l is None:
            errors.append('%08x has no line, should be %s:%d' % (addr, name, line))
        elif (os.path.basename(l['file']), l['line']) != (name, line):
            errors.append('%08x is %s:%d, should be %s:%d' % (addr, l['file'], l['line'], name, line))

    return checked


# ---- What each image is there to show

def check_mixed(disclass, elf, got, syms, errors):
    """C++ with debug information, linked with C and assembly that have none"""
    sym = {s['name']: s for s in syms}

    if got.can_demangle:
        files = sorted(os.path.basename(f['file']) for f in got.named('helper(int)'))

        if files != ['more.cpp', 'shapes.cpp']:
            errors.append('helper(int) is in two files and each has its own, found in %s' % files)

        # A function that is written in a header belongs to the header, whatever was compiled to get it
        for name in ('geometry::Shape::perimeter(int) const', 'int geometry::larger<int>(int, int)', 'long geometry::larger<long>(long, long)'):
            if [os.path.basename(f['file']) for f in got.named(name)] != ['shapes.h']:
                errors.append('%s should be found once, in shapes.h' % name)

        # A mangled name that is only in the symbol table gets demangled all the same
        if [f['debug'] for f in got.named('hidden::work(int)')] != [False]:
            errors.append('hidden::work(int) should be found once, in the symbol table')

    # A function with no size goes on until the next one starts
    f = got.at(sym['bare_unsized']['addr'])

    if f and f['high'] != sym['bare_alias']['addr'] - 1:
        errors.append('bare_unsized ends at %08x, should run up to bare_alias at %08x' % (f['high'], sym['bare_alias']['addr']))

    # ...and a label is not a function
    if got.named('not_a_function'):
        errors.append('not_a_function is a label, and has been taken for a function')

    # Of two names for the one place, the strong one is the one to use
    if not got.named('bare_alias') or got.named('bare_weak'):
        errors.append('bare_alias and bare_weak are the same place, which should be called bare_alias')

    # Material is stripped from the front of filenames only for show
    stripped = Loaded(disclass, elf, 'delete=./', *(['demangle'] if got.can_demangle else []))
    want = [dict(f, file=f['file'][2:] if f['file'].startswith('./') else f['file']) for f in got.funcs]

    if stripped.funcs != want or not any(f['file'].startswith('./') for f in got.funcs):
        errors.append('delete=./ should take ./ off the front of every filename and change nothing else')

    odd = Loaded(disclass, elf, 'delete=./shapes.c', *(['demangle'] if got.can_demangle else []))

    if not any(f['file'] == 'pp' for f in odd.funcs) or not any(f['file'] == './more.cpp' for f in odd.funcs):
        errors.append('delete=./shapes.c should leave pp of ./shapes.cpp, and ./more.cpp alone')


def check_nodebug(disclass, elf, got, syms, errors):
    """The same with all of the debug information taken out"""
    if got.lines:
        errors.append('%d lines found in an image that has no debug information' % len(got.lines))

    if any(f['debug'] for f in got.funcs):
        errors.append('Functions found in debug information that is not there')

    if len(got.funcs) != len({s['addr'] for s in syms}):
        errors.append('%d functions found, the symbol table has %d' % (len(got.funcs), len({s['addr'] for s in syms})))


def check_zero(disclass, elf, got, syms, errors):
    """Code from address zero up, and a function that the linker threw away"""
    f = got.at(0)

    if f is None or f['name'] != 'at_zero' or not f['debug']:
        errors.append('at_zero should be found at address zero, from the debug information')

    if got.named('discarded'):
        errors.append('discarded was thrown away by the linker, and has been found all the same')

    # The lines for at_zero are the ones that it is written on, and not the ones that discarded was
    size = next((s['size'] for s in syms if s['name'] == 'at_zero' and s['addr'] == 0), 0)
    lines = sorted({l['line'] for l in got.lines if l['low'] < size})

    if not size or not lines or lines[0] < AT_ZERO_LINES[0] or lines[-1] > AT_ZERO_LINES[1] or \
            any(l['low'] < size and l['function'] != 'at_zero' for l in got.lines):
        errors.append('at_zero is on lines %d to %d of zero.c, the lines found for it are %s' % (AT_ZERO_LINES[0], AT_ZERO_LINES[1], lines))


def check_split(disclass, elf, got, syms, errors):
    """A function that is in two places"""
    if not got.can_demangle:
        return

    parts = [s for s in syms if unclone(s['demangled']) == 'split(int, int*)']

    if len(parts) != 2:
        errors.append('The image does not have split(int, int*) in two places, so it shows nothing. See target/loader/Makefile')
        return

    want = sorted((s['addr'], s['addr'] + s['size'] - 1) for s in parts)
    have = sorted((f['low'], f['high']) for f in got.named('split(int, int*)') if f['debug'])

    if have != want:
        errors.append('split(int, int*) is at %s, should be at %s, from the debug information' % (
            ', '.join('%08x-%08x' % h for h in have), ', '.join('%08x-%08x' % w for w in want)))


# Where at_zero is in zero.c
AT_ZERO_LINES = (6, 10)

# The toolchain cannot tell code that is at address zero from code that was thrown away, and reports the lines of
# discarded for the addresses of at_zero. Those are checked by check_zero instead.
DISTRUST = {'zero': lambda addr: addr < 0x10}

SPECIFIC = {'mixed': check_mixed, 'nodebug': check_nodebug, 'zero': check_zero, 'split4': check_split, 'split5': check_split}


# ---- An image that changes after it has been read

def check_watch(disclass, elf, errors):
    def spoil_touch(name):
        st = os.stat(name)
        os.utime(name, ns=(st.st_atime_ns, st.st_mtime_ns + 2000000000))

    def spoil_grow(name):
        with open(name, 'ab') as f:
            f.write(b'\0')

    def spoil_replace(name):
        # What a linker does; a new file put in place of the old one. It is given the times of the old one, so that
        # the only thing to go on is that it is not the same file.
        st = os.stat(name)
        shutil.copyfile(name, name + '.new')
        os.utime(name + '.new', ns=(st.st_atime_ns, st.st_mtime_ns))
        os.replace(name + '.new', name)

    cases = [('left alone', None, 'valid'), ('written to', spoil_touch, 'changed'), ('made longer', spoil_grow, 'changed'),
             ('replaced', spoil_replace, 'changed'), ('deleted', os.unlink, 'changed')]

    with tempfile.TemporaryDirectory() as d:
        for what, spoil, want in cases:
            name = os.path.join(d, 'image.elf')
            shutil.copyfile(elf, name)
            p = subprocess.Popen([disclass, 'watch', name], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

            try:
                if p.stdout.readline().strip() != 'loaded':
                    errors.append('An image to be %s could not be loaded' % what)
                    continue

                p.stdin.write('\n')
                p.stdin.flush()

                if p.stdout.readline().strip() != 'valid':
                    errors.append('An image is not valid straight after being loaded')

                if spoil:
                    spoil(name)

                p.stdin.write('\n')
                p.stdin.flush()
                got = p.stdout.readline().strip()

                if got != want:
                    errors.append('An image that has been %s is reported as %s, should be %s' % (what, got or 'nothing', want))
            finally:
                p.stdin.close()
                p.wait()

    return len(cases)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--disclass')
    ap.add_argument('--data', help='Directory holding the images and their references')
    ap.add_argument('--make', action='store_true', help='Write the reference for one image (--elf, --ref) instead of testing')
    ap.add_argument('--elf')
    ap.add_argument('--ref')
    ap.add_argument('--readelf', default='arm-none-eabi-readelf')
    ap.add_argument('--addr2line', default='arm-none-eabi-addr2line')
    ap.add_argument('--cxxfilt', default='arm-none-eabi-c++filt')
    ap.add_argument('--max-report', type=int, default=20)
    args = ap.parse_args()

    if args.make:
        make_ref(args.elf, args.ref, args.readelf, args.addr2line, args.cxxfilt)
        return 0

    failed = 0

    for image, specific in SPECIFIC.items():
        elf = os.path.join(args.data, image + '.elf')
        syms, addrs = read_ref(os.path.join(args.data, image + '.ref'))
        errors = []
        checked = 0
        got = None

        for options in ([], ['demangle']):
            got = Loaded(args.disclass, elf, *options)

            if not got.ok:
                errors.append('disclass failed: %s' % got.stderr.strip())
                break

            if options and not got.can_demangle:
                # No demangler in this build, so the names are the same as the first time around
                break

            checked += check_common(got, syms, addrs, bool(options), errors, DISTRUST.get(image))

        if got.ok:
            specific(args.disclass, elf, got, syms, errors)

        for e in errors[:args.max_report]:
            print('  %s: %s' % (image, e))

        print('%-8s %3d functions in the symbol table, %3d found, %3d lines, %4d addresses checked against the toolchain%s, %d errors' % (
            image, len(syms), len(got.funcs), len(got.lines), checked, '' if got.can_demangle else ' (no demangler)', len(errors)))
        failed += bool(errors)

    errors = []
    cases = check_watch(args.disclass, os.path.join(args.data, 'mixed.elf'), errors)

    for e in errors[:args.max_report]:
        print('  watch: %s' % e)

    print('%-8s %3d ways for an image to change after it has been read, %d errors' % ('watch', cases, len(errors)))
    failed += bool(errors)
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
