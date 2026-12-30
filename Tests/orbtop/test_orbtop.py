#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
Check what orbtop makes of streams of Program Counter (PC) samples.

For each test image there is a list of the addresses of its instructions, and from that several streams of
samples are made. orbtop is run over each of them with a range of options, and everything that it writes (the
table on the console, the JSON, the 'current' file and the history file) is compared with what is expected.

    test_orbtop.py --orbtop <orbtop> --images <dir> --data <dir>
        Run every case and compare with the expected output that is kept in the data directory.

    test_orbtop.py --orbtop <orbtop> --images <dir> --data <dir> --reference <other orbtop> --sources <dir>
        Run every case through two builds of orbtop and compare one with the other. This is the way to find
        out what a change to orbtop has done to its output. A reference build that uses objdump has to be
        run from where the source files are, so that is where both of them are run from.

    test_orbtop.py --orbtop <orbtop> --images <dir> --data <dir> --make [--objdump <objdump>]
        Write the lists of addresses (which needs objdump) and the expected output, from what orbtop does
        now. Only to be done when what it does now is known to be right.
"""

import argparse
import collections
import difflib
import gzip
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import itmgen

# The images, where each is below the image directory, and where its source is below the source directory
IMAGES = (
    ('flowtest',      'flowtest.elf',        '.'),
    ('flowtest_f427', 'flowtest_f427.elf',   '.'),
    ('mixed',         'loader/mixed.elf',    'loader'),
    ('nodebug',       'loader/nodebug.elf',  'loader'),
    ('zero',          'loader/zero.elf',     'loader'),
)

# Samples that are not in any image
INTERRUPTS = (0xfffffff9, 0xfffffffd, 0xffffffbc, 0xffffff80)
NOWHERE = (0x00000004, 0x10000000, 0x5ffffffe, 0xe000e010, 0xffffff7e)

# Functions that the binutils are wrong about. The one at address zero in the image that has code there gets
# the line numbers of a function that the linker threw away.
DISTRUST = {'zero': ('at_zero',)}

# Sets of options that every one of the main streams is put through
OPTIONS = (
    (),
    ('-l',),
    ('-R',),
    ('-R', '-l'),
    ('-r', '100000'),
    ('-r', '100000', '-l'),
    ('-r', '100000', '-R', '-l'),
    ('-r', '3', '-R'),
    ('-c', '2'),
    ('-c', '2', '-R', '-l'),
    ('-c', '101', '-l'),
    ('-D',),
    ('-D', '-R', '-l'),
    ('-d', './', '-R'),
    ('-d', './', '-R', '-l'),
    ('-d', 'nothing/starts/like/this', '-R'),
    ('-E', '-R'),
)


def lcg(seed):
    """Numbers that look random but are the same every time"""
    x = seed

    while True:
        x = (x * 1103515245 + 12345) & 0x7fffffff
        yield x >> 8


def read_addresses(filename):
    """
    The addresses of an image; those that instructions start at, the rest of what is in its code, and where
    the binutils say that each instruction is, as (file, function, line).
    """
    starts, between, where = [], [], {}

    with open(filename) as f:
        for line in f:
            p = line.rstrip('\n').split('\t')

            if p[0] == 'I':
                starts.append(int(p[1], 16))
                where[starts[-1]] = (p[2], p[4], int(p[3]))
            elif p[0] == 'B':
                between.append(int(p[1], 16))

    return starts, between, where


def make_addresses(objdump, readelf, addr2line, elf, filename):
    """
    Find the addresses of an image from a disassembly of it. For each instruction the label that the
    disassembly has it under is recorded, and the file and line that addr2line gives for it. If addr2line
    has nothing to say about an instruction then it goes with the one before, if that is under the same
    label, which is how a listing reads.
    """
    listing = subprocess.run([objdump, '-d', '-C', elf], capture_output=True, text=True, check=True).stdout
    label = {}
    current = None

    for line in listing.split('\n'):
        m = re.match(r'^[0-9a-f]+ <(.*)>:$', line)

        if m:
            current = m.group(1)
            continue

        m = re.match(r'^\s*([0-9a-f]+):\t[0-9a-f ]+\t\S', line)

        if m and current is not None:
            label[int(m.group(1), 16)] = current

    starts = sorted(label)
    out = subprocess.run([addr2line, '-e', elf] + ['%x' % a for a in starts], capture_output=True, text=True, check=True).stdout
    places = out.rstrip('\n').split('\n')
    assert len(places) == len(starts)
    lines = []
    last = None

    for a, place in zip(starts, places):
        place = re.sub(r' \(discriminator \d+\)$', '', place)
        name, _, number = place.rpartition(':')
        number = int(number) if number.isdigit() else 0

        if name.startswith('?') or not number:
            name, number = (last[1], last[2]) if (last and last[0] == label[a]) else ('No Source', 0)

        last = (label[a], name, number)
        lines.append('I\t%08x\t%s\t%d\t%s\n' % (a, name, number, label[a]))

    sections = subprocess.run([readelf, '-SW', elf], capture_output=True, text=True, check=True).stdout
    between = []

    for m in re.finditer(r'^\s*\[\s*\d+\]\s+\S+\s+PROGBITS\s+([0-9a-f]+)\s+[0-9a-f]+\s+([0-9a-f]+)\s+\S+\s+(\S+)', sections, re.M):
        if 'A' in m.group(3) and 'X' in m.group(3):
            base, size = int(m.group(1), 16), int(m.group(2), 16)
            between += [a for a in range(base & ~1, base + size, 2) if a not in label]

    with open(filename, 'w') as f:
        f.write(''.join(lines) + ''.join('B\t%08x\n' % a for a in sorted(between)))


def streams(starts, between):
    """The streams for an image, as (name, protocol, options or None for all of them, bytes, what is in it)"""
    E = itmgen.exception
    T = itmgen.timestamp
    specials = [None] * 3 + list(INTERRUPTS) + list(NOWHERE)
    out = []

    # Every instruction, once
    every = itmgen.stream(starts + specials)
    out.append(('every', 'ITM', None, every, starts + specials))

    # Every instruction a different number of times, in no particular order, with plenty that come out equal
    weighted = []
    r = lcg(len(starts))

    for a in starts + specials:
        weighted += [a] * (1 + next(r) % 7)

    r = lcg(42)
    weighted = [a for _, _, a in sorted(((next(r), i, a) for i, a in enumerate(weighted)), key=lambda x: x[:2])]
    out.append(('weighted', 'ITM', None, itmgen.stream(weighted), weighted))

    # Most of the time in a few places, as real programs are
    hot = []
    r = lcg(7)

    for n in (5000, 2500, 1200, 600, 300, 150, 75, 40, 20, 10, 5, 2, 1):
        hot += [starts[next(r) % len(starts)]] * n

    hot += [None] * 4000 + [INTERRUPTS[0]] * 30
    out.append(('hot', 'ITM', None, itmgen.stream(hot), hot))

    # Places in the code that are not the start of an instruction, which is things like the vector table
    if between:
        out.append(('between', 'ITM', (('-r', '100000', '-R', '-l'), ('-R',)), itmgen.stream(between + starts[:3]), None))

    # Nothing at all, and nothing that is in the image
    out.append(('empty', 'ITM', ((), ('-R', '-l')), itmgen.stream([]), []))
    out.append(('strangers', 'ITM', ((), ('-R', '-l')), itmgen.stream(specials * 3), specials * 3))

    # Exceptions, events and an overflow amongst the samples
    busy = []
    r = lcg(99)

    for i in range(40):
        n = 15 + (next(r) % 4)
        busy += [starts[next(r) % len(starts)], T(1 + next(r) % 50), E(n, itmgen.EXC_ENTER), T(1 + next(r) % 500)]

        if not i % 5:
            busy += [E(n + 10, itmgen.EXC_ENTER), T(3 + i), INTERRUPTS[0], E(n + 10, itmgen.EXC_EXIT), T(2), E(n, itmgen.EXC_RESUME), T(4)]

        busy += [E(n, itmgen.EXC_EXIT), T(1 + next(r) % 9), E(0, itmgen.EXC_RESUME), itmgen.event(1 << (i % 6))]

    busy.insert(50, itmgen.OVERFLOW)
    out.append(('exceptions', 'ITM', (('-E',), ('-E', '-R', '-l'), ()), itmgen.stream(busy), [b for b in busy if not isinstance(b, bytes)]))

    # The same things, in the frames that orbuculum puts them into
    out.append(('framed', 'OFLOW', ((), ('-r', '100000', '-R', '-l'), ('-t', '1', '-l')), itmgen.oflow(itmgen.stream(weighted)), weighted))
    out.append(('othertag', 'OFLOW', (('-t', '2', '-R', '-l'),), itmgen.oflow(every, tag=1, chunk=50) + itmgen.oflow(itmgen.stream(starts[:20]), tag=2, chunk=3), starts[:20]))
    return out


def cases(starts, between):
    for name, protocol, options, data, items in streams(starts, between):
        for o in (OPTIONS if options is None else options):
            yield '%s [%s]' % (name, ' '.join(o)), protocol, o, data, items


def normalise(text):
    """Take out the things that depend on what time it is"""
    text = re.sub(r'Interval = \d+ms', 'Interval = <n>ms', text)
    text = re.sub(r'"timestamp":[-+.e\d]+', '"timestamp":0', text)
    return re.sub(r'"interval":\d+', '"interval":0', text)


def run(orbtop, elf, protocol, options, data, cwd=None):
    """Run orbtop over a stream. Returns everything that it wrote, as one piece of text, and the JSON on its own"""
    with tempfile.TemporaryDirectory() as d:
        with open(os.path.join(d, 'stream'), 'wb') as f:
            f.write(data)

        cmd = [orbtop, '-p', protocol, '-f', os.path.join(d, 'stream'), '-x', '-M', '-I', '100000', '-e', elf,
               '-j', os.path.join(d, 'json'), '-o', os.path.join(d, 'current'), '-g', os.path.join(d, 'history')] + list(options)
        r = subprocess.run(cmd, capture_output=True, cwd=cwd or d, timeout=120)
        text = '--- console (exit %d)\n%s' % (r.returncode, r.stdout.decode('utf-8', 'replace').replace('\x1b', '<ESC>'))
        js = ''

        for part in ('json', 'current', 'history'):
            content = ''

            if os.path.exists(os.path.join(d, part)):
                with open(os.path.join(d, part), errors='replace') as f:
                    content = f.read()

            if part == 'json':
                js = content

            text += '\n--- %s\n%s' % (part, content)

    return normalise(text), js


def rows(js):
    """The table from the JSON, as a count for each (file, function, line)"""
    c = collections.Counter()

    for line in js.split('\n'):
        if line.strip():
            for e in json.loads(line).get('toptable', []):
                c[(e['filename'], e['function'], e.get('line', -1))] += e['count']

    return c


def explain(ref, new, distrust=()):
    """
    Account for the difference between the tables of two builds. Returns the number of samples that moved
    for each reason that is understood, and a list of what is not understood. Samples only ever move for
    one of these reasons, and then only to another row of the same function;
        the reference did not know where the address was at all,
        the reference knew the function but had no file or no line for it,
        the function is one that the reference is known to be wrong about (distrust).
    """
    gone = ref - new
    come = new - ref
    reasons = collections.Counter()
    mystery = []
    pool = collections.defaultdict(lambda: [0, 0])

    for (filename, function, line), n in gone.items():
        if function == 'Unknown':
            reasons['reference did not know where the address was'] += n
            pool[None][0] += n
        elif function in distrust:
            reasons['reference is wrong about ' + function] += n
            pool[function][0] += n
        elif filename == 'No Source':
            reasons['reference had no source file'] += n
            pool[function][0] += n
        elif line == 0:
            reasons['reference had no line number'] += n
            pool[function][0] += n
        else:
            mystery.append('only in reference: %6d %s::%s::%d' % (n, filename, function, line))

    for (filename, function, line), n in come.items():
        # These have to be samples that left a row of the same function or, failing that, ones that were lost
        own = min(n, pool[function][0] - pool[function][1]) if (function in pool and function != 'Unknown') else 0
        pool[function][1] += own

        if (function != 'Unknown') and (pool[None][0] - pool[None][1] >= n - own):
            pool[None][1] += n - own
        elif n - own:
            mystery.append('only in candidate: %6d %s::%s::%d' % (n - own, filename, function, line))

    for function, (a, b) in sorted(pool.items(), key=str):
        if a != b:
            mystery.append('%s: %d samples left the rows of the reference and %d turned up' % (function, a, b))

    return reasons, mystery


def check_binutils(name, title, js, items, where, distrust, files):
    """
    See that a table is what the binutils say it should be. items are the things that were in the stream.
    This is a check of where the samples were put that owes nothing to orbtop, or to what it did last week.
    """
    want = collections.Counter()

    for a in items:
        if a is None:
            want[('NONE', '** Sleeping **', 0)] += 1
        elif (a & 0xffffff80) == 0xffffff80:
            want[('NONE', 'INTERRUPT', 0)] += 1
        elif a in where:
            want[where[a]] += 1
        else:
            want[('NONE', 'Unknown', 0)] += 1

    got = rows(js)

    if not files:
        # Without -R things of the same name are counted together whatever file they are in, so files say nothing
        want = collections.Counter({k: sum(n for j, n in want.items() if j[1:] == k[1:]) for k in (('', ) + k[1:] for k in want)})
        got = collections.Counter({k: sum(n for j, n in got.items() if j[1:] == k[1:]) for k in (('', ) + k[1:] for k in got)})

    for function in distrust:
        # Nothing is known about the lines of these, so only the file and the function are compared
        for table in (want, got):
            for k in [k for k in table if k[1] == function]:
                table[(k[0], k[1], 0)] += table.pop(k)

    errors = 0

    for k in sorted(set(want) | set(got), key=str):
        if want[k] != got[k]:
            errors += 1

            if errors < 20:
                print('%s: %s: %s::%s::%d has %d samples and the binutils make it %d' % (name, title, k[0], k[1], k[2], got[k], want[k]))

    return errors


def check_reload(orbtop, images, verbose):
    """Change the elf file underneath a running orbtop, and see that it notices"""
    errors = 0
    first = os.path.join(images, 'flowtest_f427.elf')
    second = os.path.join(images, 'loader/mixed.elf')

    with tempfile.TemporaryDirectory() as d:
        elf = os.path.join(d, 'image.elf')
        js = os.path.join(d, 'json')
        shutil.copy(first, elf)

        with open(os.path.join(d, 'stream'), 'wb') as f:
            f.write(itmgen.stream([0x20000100] * 10))

        p = subprocess.Popen([orbtop, '-p', 'ITM', '-f', os.path.join(d, 'stream'), '-M', '-I', '100', '-e', elf, '-j', js],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, cwd=d)

        def wait_for(function):
            end = time.time() + 15

            while time.time() < end:
                try:
                    with open(js) as f:
                        if any(k[1] == function for line in f.read().split('\n') if line.strip() for k in rows(line)):
                            return True
                except (OSError, ValueError):
                    pass

                time.sleep(0.1)

            return False

        try:
            if not wait_for('Default_Handler'):
                print('reload: nothing was reported for the first image')
                errors += 1

            # Replace the image by one that has its code somewhere else, the way that a build does it
            shutil.copy(second, elf + '.new')
            os.replace(elf + '.new', elf)
            time.sleep(1.2)

            with open(os.path.join(d, 'stream'), 'ab') as f:
                f.write(itmgen.stream([0x0800011c] * 10 + [0x20000100] * 3)[len(itmgen.SYNC):])

            if not wait_for('main'):
                print('reload: samples were not attributed to the image that replaced the first one')
                errors += 1
        finally:
            p.kill()
            p.wait()

    if verbose or errors:
        print('reload: %d errors' % errors)

    return errors


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--orbtop', required=True)
    ap.add_argument('--images', required=True, help='directory that the elf files are below')
    ap.add_argument('--data', required=True, help='directory of address lists and expected output')
    ap.add_argument('--reference', help='another build of orbtop to compare with, in place of the expected output')
    ap.add_argument('--sources', help='directory that the sources of the images are below (with --reference)')
    ap.add_argument('--make', action='store_true', help='write the address lists and the expected output')
    ap.add_argument('--objdump', default='arm-none-eabi-objdump')
    ap.add_argument('--readelf', default='arm-none-eabi-readelf')
    ap.add_argument('--addr2line', default='arm-none-eabi-addr2line')
    ap.add_argument('--only', help='only the image of this name')
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args()

    orbtop = os.path.abspath(args.orbtop)
    reference = os.path.abspath(args.reference) if args.reference else None
    errors = 0

    for name, elffile, srcdir in IMAGES:
        if args.only and args.only != name:
            continue

        elf = os.path.abspath(os.path.join(args.images, elffile))
        addrfile = os.path.join(args.data, name + '.addr')
        goldfile = os.path.join(args.data, name + '.expected.gz')

        if args.make and shutil.which(args.objdump):
            make_addresses(args.objdump, args.readelf, args.addr2line, elf, addrfile)

        starts, between, where = read_addresses(addrfile)
        distrust = DISTRUST.get(name, ())
        checked = 0
        expected = {}
        got = {}
        same = different = 0
        reasons = collections.Counter()

        if not args.make and not reference:
            with gzip.open(goldfile, 'rt') as f:
                expected = json.load(f)

        cwd = os.path.abspath(os.path.join(args.sources, srcdir)) if (reference and args.sources) else None

        for title, protocol, options, data, items in cases(starts, between):
            text, js = run(orbtop, elf, protocol, options, data, cwd)
            got[title] = text

            # Where there is a line for every row, and nothing has been done to the names, the binutils can be asked
            if items is not None and '-l' in options and '-D' not in options and '-d' not in options:
                checked += 1
                errors += check_binutils(name, title, js, items, where, distrust, '-R' in options)

            if args.make:
                continue

            if reference:
                want, wantjs = run(reference, elf, protocol, options, data, cwd)
            else:
                want, wantjs = expected.get(title, '(there is no expected output for this case)\n'), None

            if text == want:
                same += 1
                continue

            different += 1

            if reference:
                why, mystery = explain(rows(wantjs), rows(js), distrust)
                reasons += why

                if not mystery and why:
                    if args.verbose:
                        print('%s: %s: differs, %s' % (name, title, ', '.join('%d: %s' % (n, r) for r, n in why.items())))

                    continue

                for m in mystery[:20]:
                    print('%s: %s: %s' % (name, title, m))

            errors += 1
            print('%s: %s: output is not what was expected' % (name, title))
            diff = list(difflib.unified_diff(want.split('\n'), text.split('\n'), 'expected', 'got', lineterm='', n=1))
            print('\n'.join('    ' + l[:160] for l in diff[:40 if not args.verbose else 400]))

        if args.make:
            with gzip.GzipFile(goldfile, 'wb', mtime=0) as f:
                f.write(json.dumps(got, indent=0, sort_keys=True).encode())

            print('%s: wrote %d cases' % (name, len(got)))
        else:
            unused = [t for t in expected if t not in got]

            if unused:
                errors += len(unused)
                print('%s: expected output for cases that were not run: %s' % (name, ', '.join(unused)))

            print('%s: %d instructions, %d cases, %d of them checked against the binutils, %d the same as %s, %d different%s' %
                  (name, len(starts), same + different, checked, same, 'the reference' if reference else 'expected', different,
                   ''.join('\n    %d samples: %s' % (n, r) for r, n in reasons.items())))

    if not args.make and not args.only:
        errors += check_reload(orbtop, args.images, args.verbose)

    print('%d errors' % errors)
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
