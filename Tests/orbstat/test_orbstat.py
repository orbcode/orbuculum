#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
Check what orbstat makes of a stream of function entry and exit events.

For each test image a stream of calls and returns is made up, between places that are known to be in the
image. orbstat is run over it and the call graph and the profile that it writes are checked.

    test_orbstat.py --orbstat <orbstat> --images <dir> --addresses <dir> --data <dir>
        Run every case and compare with the expected output that is kept in the data directory.

    test_orbstat.py ... --reference <other orbstat> --sources <dir>
        Run every case through two builds of orbstat and compare one with the other.

    test_orbstat.py ... --make
        Write the expected output, from what orbstat does now.

The lists of addresses are the ones that the orbtop tests use, and that is where they are made.
"""

import argparse
import collections
import difflib
import gzip
import json
import os
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'orbtop'))
import itmgen

IMAGES = (
    ('flowtest',      'flowtest.elf',        '.'),
    ('flowtest_f427', 'flowtest_f427.elf',   '.'),
    ('mixed',         'loader/mixed.elf',    'loader'),
    ('nodebug',       'loader/nodebug.elf',  'loader'),
    ('zero',          'loader/zero.elf',     'loader'),
)

# Functions that the binutils are wrong about (see the orbtop tests)
DISTRUST = {'zero': ('at_zero',)}

OPTIONS = ((), ('-D',), ('-d', './'), ('-d', './', '-T'))

CHANNEL = 30
IN_EVENT = 0x40000000
OUT_EVENT = 0x50000000


def lcg(seed):
    x = seed

    while True:
        x = (x * 1103515245 + 12345) & 0x7fffffff
        yield x >> 8


def read_addresses(filename):
    """Where the binutils say that each instruction is, as (file, function, line), in address order"""
    where = collections.OrderedDict()

    with open(filename) as f:
        for line in f:
            p = line.rstrip('\n').split('\t')

            if p[0] == 'I':
                where[int(p[1], 16)] = (p[2], p[4], int(p[3]))

    return where


def make_calls(where, count=1500):
    """
    Make up calls from anywhere in the image to the start of anything in it, and returns from them, nested
    up to a dozen deep. Returns the stream, the number of times each address is mentioned, and the calls.
    """
    starts = list(where)
    heads = [a for i, a in enumerate(starts) if not i or where[a][1] != where[starts[i - 1]][1]]
    r = lcg(len(starts))
    t = 0
    stack = []
    out = []
    visits = collections.Counter()
    calls = collections.Counter()

    def event(kind, src, dst):
        nonlocal t
        t += 1 + next(r) % 400
        # What is sent for the source is the address to return to, which is taken to be four further on
        out.extend([itmgen.software(CHANNEL, kind | (t & 0xffffff)), itmgen.software(CHANNEL, src + 4), itmgen.software(CHANNEL, dst)])
        visits[src] += 1
        visits[dst] += 1

    for _ in range(count):
        if stack and (next(r) % 3 == 0 or len(stack) > 12):
            event(OUT_EVENT, *stack.pop())
        else:
            stack.append((starts[next(r) % len(starts)], heads[next(r) % len(heads)]))
            calls[stack[-1]] += 1
            event(IN_EVENT, *stack[-1])

    while stack:
        event(OUT_EVENT, *stack.pop())

    return itmgen.stream(out), visits, calls


def read_profile(text):
    """
    Take a callgrind file to pieces. Returns the lines of it with the numbered handles written out as names
    and the positions made absolute, the cost records as {address: (file, function, line, cost)}, and the
    calls as a count for each (from address, to address).
    """
    names = {'fl': {}, 'fn': {}}
    out = []
    cost = {}
    calls = collections.Counter()
    addr = line = 0
    fl = fn = None
    pending = None
    incalls = False

    for l in text.split('\n'):
        if 'Calls Follow' in l:
            incalls = True

        m = re.match(r'^(fl|fn|cfl|cfn)=\((\d+)\)(?: (.*))?$', l)

        if m:
            kind = m.group(1)[-2:]

            if m.group(3) is not None:
                names[kind][m.group(2)] = m.group(3)

            name = names[kind].get(m.group(2), '?' + m.group(2))

            if m.group(1) == 'fl':
                fl = name
            elif m.group(1) == 'fn':
                fn = name

            out.append('%s=%s' % (m.group(1), name))
            continue

        m = re.match(r'^calls=(\d+) (0x[0-9a-f]+) (\d+)$', l)

        if m:
            pending = (int(m.group(1)), int(m.group(2), 16))
            out.append(l)
            continue

        m = re.match(r'^(0x[0-9a-f]+|[-+]\d+|\*) ([-+]?\d+|\*) (.*)$', l)

        if m:
            a, b = m.group(1), m.group(2)
            addr = int(a, 16) if a.startswith('0x') else addr if a == '*' else addr + int(a)
            line = line if b == '*' else line + int(b) if b[0] in '+-' else int(b)
            out.append('0x%08x %d %s' % (addr, line, m.group(3)))

            if incalls and pending:
                calls[(addr, pending[1])] += pending[0]
                pending = None
            elif not incalls:
                cost[addr] = (fl, fn, line, m.group(3))

            continue

        out.append(re.sub(r'^ob=.*/', 'ob=', l))

    return out, cost, calls


def read_graph(text):
    """The edges of a dot file, as a count for each (file, from function, to function)"""
    edges = collections.Counter()

    for m in re.finditer(r'"\n\((.*?)\)\n(.*?)\n\n" -- "\n\((.*?)\)\n(.*?)\n\n" \[label=(\d+)', text, re.S):
        edges[(m.group(1), m.group(2), m.group(4))] += int(m.group(5))

    return edges


def run(orbstat, elf, options, data, cwd=None):
    """Run orbstat over a stream. Returns the profile and the graph that it wrote, as text"""
    with tempfile.TemporaryDirectory() as d:
        with open(os.path.join(d, 'stream'), 'wb') as f:
            f.write(data)

        cmd = [orbstat, '-p', 'ITM', '-f', os.path.join(d, 'stream'), '-E', '-I', '100000', '-e', elf,
               '-z', os.path.join(d, 'profile'), '-y', os.path.join(d, 'graph')] + list(options)
        subprocess.run(cmd, capture_output=True, cwd=cwd or d, timeout=120)
        got = []

        for part in ('profile', 'graph'):
            content = ''

            if os.path.exists(os.path.join(d, part)):
                with open(os.path.join(d, part), errors='replace') as f:
                    content = f.read()

            got.append(content)

    return got


def digest(profile, graph):
    """What is kept of a run to compare with later; it does not depend on how the handles came to be numbered"""
    lines, _, _ = read_profile(profile)
    return '\n'.join(lines) + '\n--- graph\n' + '\n'.join('%s | %s | %s | %d' % (k + (n,)) for k, n in sorted(read_graph(graph).items()))


def check_binutils(name, title, profile, graph, where, visits, calls, distrust):
    """See that what was written is what the binutils say it should be, for the stream that went in"""
    _, cost, called = read_profile(profile)
    errors = []

    for a in sorted(set(visits) | set(cost)):
        want = where[a] + (str(visits[a]),) if a in visits else None
        got = cost.get(a)

        if want and got and want[1] in distrust:
            want, got = want[:2] + want[3:], got[:2] + got[3:]

        if want != got:
            errors.append('%08x is %s and should be %s' % (a, got, want))

    # Not every call that was made gets as far as the profile. The graph is written first, and sorting the calls
    # for that leaves the profile starting part of the way down the list. So this only asks that the calls that
    # are there were made, and made that many times; the graph, below, has to have all of them.
    wrong = [k for k in called if called[k] != calls.get(k)]

    if wrong or not called:
        errors.append('%d of the %d sorts of call in the profile are not calls that were made' % (len(wrong), len(called)))

    edges = collections.Counter()

    for (src, dst), n in calls.items():
        edges[(where[src][0], where[src][1], where[dst][1])] += n

    # Calls from two files of one name to the same place come out as two edges or as one, depending on
    # what is between them in address order, so the file is left out of this
    fold = lambda e: collections.Counter({k: sum(n for j, n in e.items() if j[1:] == k) for k in set(j[1:] for j in e)})

    if fold(read_graph(graph)) != fold(edges):
        errors.append('the graph is not the calls that were made')

    for e in errors[:10]:
        print('%s: %s: %s' % (name, title, e))

    return len(errors)


def explain(ref, new, distrust, made):
    """
    Account for the difference between what two builds wrote. Returns the number of records that differ for
    each reason that is understood, and a list of what is not understood.
    """
    reasons = collections.Counter()
    mystery = []
    _, rcost, rcalls = read_profile(ref[0])
    _, ncost, ncalls = read_profile(new[0])

    # An event with an address that is not known is thrown away whole, so the other end of it is not counted either
    lost = set(a for a in ncost if a not in rcost)
    partners = set(src for src, dst in made if dst in lost) | set(dst for src, dst in made if src in lost)

    for a in sorted(set(rcost) | set(ncost)):
        r, n = rcost.get(a), ncost.get(a)

        if r == n:
            continue

        if r is None:
            reasons['reference did not know where the address was'] += 1
        elif n is not None and r[:3] == n[:3] and a in partners and int(r[3]) < int(n[3]):
            reasons['reference did not know where the other end of a call was'] += 1
        elif n is None or r[1] != n[1] or r[3] != n[3]:
            mystery.append('%08x: reference %s, candidate %s' % (a, r, n))
        elif r[1] in distrust:
            reasons['reference is wrong about ' + r[1]] += 1
        elif r[0].endswith('No Source'):
            reasons['reference had no source file'] += 1
        elif r[2] == 0 and r[0] == n[0]:
            reasons['reference had no line number'] += 1
        else:
            mystery.append('%08x: reference %s, candidate %s' % (a, r, n))

    for k in sorted(set(rcalls) | set(ncalls)):
        if rcalls[k] != ncalls[k]:
            if k[0] in lost or k[1] in lost:
                reasons['reference did not know where the address was'] += 1
            else:
                mystery.append('call %08x to %08x: reference %d, candidate %d' % (k + (rcalls[k], ncalls[k])))

    # The graph is by function, and the functions have to be the same ones
    fold = lambda e: collections.Counter({k: sum(n for j, n in e.items() if j[1:] == k) for k in set(j[1:] for j in e)})
    rg, ng = fold(read_graph(ref[1])), fold(read_graph(new[1]))

    for k in sorted(set(rg) | set(ng)):
        if rg[k] != ng[k]:
            if lost:
                reasons['reference did not know where the address was'] += 1
            else:
                mystery.append('graph %s to %s: reference %d, candidate %d' % (k + (rg[k], ng[k])))

    return reasons, mystery


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--orbstat', required=True)
    ap.add_argument('--images', required=True, help='directory that the elf files are below')
    ap.add_argument('--addresses', required=True, help='directory of address lists (from the orbtop tests)')
    ap.add_argument('--data', required=True, help='directory of expected output')
    ap.add_argument('--reference', help='another build of orbstat to compare with, in place of the expected output')
    ap.add_argument('--sources', help='directory that the sources of the images are below (with --reference)')
    ap.add_argument('--make', action='store_true', help='write the expected output')
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args()

    orbstat = os.path.abspath(args.orbstat)
    reference = os.path.abspath(args.reference) if args.reference else None
    errors = 0

    for name, elffile, srcdir in IMAGES:
        elf = os.path.abspath(os.path.join(args.images, elffile))
        goldfile = os.path.join(args.data, name + '.expected.gz')
        where = read_addresses(os.path.join(args.addresses, name + '.addr'))
        distrust = DISTRUST.get(name, ())
        data, visits, calls = make_calls(where)
        cwd = os.path.abspath(os.path.join(args.sources, srcdir)) if (reference and args.sources) else None
        expected = {}
        got = {}
        same = different = 0
        reasons = collections.Counter()

        if not args.make and not reference:
            with gzip.open(goldfile, 'rt') as f:
                expected = json.load(f)

        for options in OPTIONS:
            title = '[%s]' % ' '.join(options)
            profile, graph = run(orbstat, elf, options, data, cwd)
            got[title] = digest(profile, graph)

            if not profile or not graph:
                errors += 1
                print('%s: %s: nothing was written' % (name, title))
                continue

            if not options:
                errors += check_binutils(name, title, profile, graph, where, visits, calls, distrust)

            if args.make:
                continue

            if reference:
                ref = run(reference, elf, options, data, cwd)
                want = digest(*ref)
            else:
                want = expected.get(title, '(there is no expected output for this case)')

            if got[title] == want:
                same += 1
                continue

            different += 1

            if reference:
                why, mystery = explain(ref, (profile, graph), distrust, calls)
                reasons += why

                if not mystery and why:
                    continue

                for m in mystery[:20]:
                    print('%s: %s: %s' % (name, title, m))

            errors += 1
            print('%s: %s: output is not what was expected' % (name, title))
            diff = list(difflib.unified_diff(want.split('\n'), got[title].split('\n'), 'expected', 'got', lineterm='', n=1))
            print('\n'.join('    ' + l[:160] for l in diff[:40 if not args.verbose else 400]))

        if args.make:
            with gzip.GzipFile(goldfile, 'wb', mtime=0) as f:
                f.write(json.dumps(got, indent=0, sort_keys=True).encode())

            print('%s: wrote %d cases' % (name, len(got)))
        else:
            print('%s: %d events at %d addresses, %d cases, %d the same as %s, %d different%s' %
                  (name, sum(visits.values()) // 2, len(visits), same + different, same, 'the reference' if reference else 'expected', different,
                   ''.join('\n    %d records: %s' % (n, r) for r, n in sorted(reasons.items()))))

    print('%d errors' % errors)
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
