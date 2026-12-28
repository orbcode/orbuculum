#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
Compare an orbmortem report, instruction for instruction, with what is known to have been executed.

The reference is a 'truth' file, as written by sim/armsim.py from an instruction level execution
of the same image (see there for the format). Every instruction line, whether the branch on it
was taken, and every exception entry and return in the report has to match the reference exactly.

Either the whole report is compared (--expect, used for synthesised traces where the precise
extent of the trace is known), or a section of both report and reference between two places is
picked out and compared (--truth with --from/--to, used for hardware captures where only parts of
the run are deterministic).

  --from/--to are <symbol>[:<occurrence>]; the section starts at the given (default first)
  execution of the first instruction of the 'from' function, and stops just before that of 'to'.
"""

import argparse
import bisect
import gzip
import re
import sys

from elfmini import Elf

ASM_RE = re.compile(r'^(\(\*\*)?\s*([0-9a-f]{1,8}):\s+([0-9a-f]{4})( [0-9a-f]{4})?\s+(\S+)\s*(.*?)( \*\*\))?$')
EXC_RE = re.compile(r'^=+ Exception Entry \((\d+) \((.*?)\) at 0x([0-9a-f]+) return to 0x([0-9a-f]+) \) =+$')
EXC_UNKNOWN_RE = re.compile(r'^=+ Exception Entry \((\d+) \((.*?)\), return address not known\) =+$')
EXIT_RE = re.compile(r'^=+ Exception Exit =+$')
OVERFLOW_RE = re.compile(r'^=+ Trace Overflow')
START_RE = re.compile(r'^=+ TRACE START EVENT =+$')
NOTFOUND_RE = re.compile(r'ASSEMBLY NOT FOUND')
SPEC_RE = re.compile(r'^=+ Speculative from here on')
LATE_RE = re.compile(r'^=+ Trace source (cancelled \d+ element|reversed)')
UNSEEN_RE = re.compile(r'^=+ Trace source cancelled flow from before')
LOST_RE = re.compile(r'^=+ (No code at this address|Flow not known)')

# Things in a report that say the flow either side of them is not continuous
BREAKS = 'OSG?'

EXC_DEBUG_HALT = 24


class AnyReturn(tuple):
    """
    An exception entry for which the report could not say where it will return to. ETMv3 does not carry the return
    address; it is where execution had got to, which is not known if the exception is taken straight after an
    indirect branch, as the trace source then never says where that went. It matches whatever the address really was.
    """
    def __eq__(self, other):
        return isinstance(other, tuple) and len(other) == 3 and tuple(self[:2]) == tuple(other[:2])

    def __ne__(self, other):
        return not self.__eq__(other)

    def __hash__(self):
        return hash(tuple(self[:2]))


def key(t):
    """What to look an element up by; all that has to be the same for two of them to possibly be equal"""
    return t[:2] if t[0] == 'E' else t


def etm_to_exception(n):
    """Convert the exception number carried in an ETMv4 M profile exception packet to the architectural one"""
    return 16 + (n - 0x200) if n >= 0x200 else n


def exception_to_etm(n):
    return n if n < 24 else 0x200 + (n - 16)


def parse_report(filename, speculative=False):
    """
    Returns a list of ('I', addr, executed) ('E', exception, return) ('R',) ('O',) ('S',) ('G',) ('?', lineno), and
    ('X', lineno) for where the trace source took back something already reported. With speculative set there is a
    ('V',) at the point after which things were never confirmed by the trace source, otherwise that goes unremarked.
    """
    out = []

    with open(filename, errors='replace') as f:
        for lineno, line in enumerate(f, 1):
            line = line.rstrip('\n')
            m = ASM_RE.match(line)

            if m:
                out.append(('I', int(m.group(2), 16), m.group(1) is None))
                continue

            m = EXC_RE.match(line)

            if m:
                out.append(('E', etm_to_exception(int(m.group(1))), int(m.group(4), 16)))
            elif EXC_UNKNOWN_RE.match(line):
                out.append(AnyReturn(('E', int(EXC_UNKNOWN_RE.match(line).group(1)), None)))
            elif EXIT_RE.match(line):
                out.append(('R',))
            elif OVERFLOW_RE.match(line):
                out.append(('O',))
            elif START_RE.match(line):
                out.append(('S',))
            elif NOTFOUND_RE.search(line):
                out.append(('?', lineno))
            elif LOST_RE.match(line):
                out.append(('G',))
            elif UNSEEN_RE.match(line):
                out.append(('G',))
            elif LATE_RE.match(line):
                out.append(('X', lineno))
            elif speculative and SPEC_RE.match(line):
                out.append(('V',))

    return out


def parse_truth(filename, conditions=False):
    """
    Returns the same form as parse_report. Overflow and start markers are 'O' and 'S' lines.
    With conditions, an instruction that is not a branch and whose condition failed counts as not executed, which
    is how a trace protocol that says so (ETMv3) has it reported. Otherwise nothing can tell, and it counts as executed.
    """
    out = []
    opener = gzip.open if filename.endswith('.gz') else open

    with opener(filename, 'rt') as f:
        for line in f:
            p = line.split()

            if not p or p[0] == 'C':
                continue

            if p[0] == 'E':
                out.append(('E', int(p[1]), int(p[2], 16)))
            elif p[0] in ('R', 'O', 'S'):
                out.append((p[0],))
            else:
                out.append(('I', int(p[0], 16), not (len(p) > 1 and (p[1] == 'N' or (conditions and p[1] == 'n')))))

    return out


def describe(t):
    if t is None:
        return '(nothing)'

    if t[0] == 'I':
        return '%08x%s' % (t[1], '' if t[2] else ' (not taken)')

    if t[0] == 'E':
        return 'exception %d entry, return %s' % (t[1], 'not known' if t[2] is None else 'to %08x' % t[2])

    return {'R': 'exception return', 'O': 'trace overflow', 'S': 'trace start', '?': 'assembly not found',
            'G': 'flow not known', 'V': 'speculative from here', 'X': 'cancelled after being reported'}[t[0]]


def section(tokens, start, stop):
    """Cut tokens down to [first instruction at start[0] (occurrence start[1]), instruction at stop)"""
    first = 0
    last = len(tokens)

    def nth(place, begin):
        # Occurrences count from one; negative ones count back from the last
        hits = [i for i in range(begin, len(tokens)) if tokens[i][0] == 'I' and tokens[i][1] == place[0]]
        n = place[1]
        if n > 0 and n <= len(hits):
            return hits[n - 1]
        if n < 0 and -n <= len(hits):
            return hits[n]
        return None

    if start:
        first = nth(start, 0)

        if first is None:
            return None

    if stop:
        last = nth(stop, first)

        if last is None:
            return None

    return tokens[first:last]


def compare(got, want, max_errors=10, context=4, prefix_ok=False):
    """Returns the number of differences found (it gives up at the first, as nothing after it means much)"""
    n = min(len(got), len(want))

    for i in range(n):
        if got[i] != want[i]:
            print('  Mismatch at element %d; report has [%s], expected [%s]' % (i, describe(got[i]), describe(want[i])))

            for j in range(max(0, i - context), min(n, i + context + 1)):
                print('    %s %-45s %s' % ('>>' if j == i else '  ', describe(got[j]), describe(want[j])))

            return 1

    if len(got) > len(want):
        print('  Report has %d elements more than expected, starting with [%s]' % (len(got) - len(want), describe(got[n])))
        return 1

    if len(got) < len(want) and not prefix_ok:
        print('  Report stops %d elements short, the next expected was [%s]' % (len(want) - len(got), describe(want[n])))
        return 1

    return 0


def compare_resync(got, want, max_breaks=None, prefix_ok=False):
    """
    Compare a report that has breaks in it (trace overflows, code that is not in the image) with the reference.
    Each unbroken run in the report has to be found, whole, in the reference, and they have to be in order
    and not overlap. Returns (errors, number of breaks, reference elements not covered by the report).
    """
    runs = []
    cur = []
    leading = False

    for t in got:
        if t[0] in BREAKS:
            if cur:
                runs.append(cur)
                cur = []
            elif not runs:
                leading = True
        else:
            cur.append(t)

    trailing = not cur and bool(runs)

    if cur:
        runs.append(cur)

    # Where each kind of element is in the reference, to make finding candidate positions quick
    index = {}

    for i, t in enumerate(want):
        index.setdefault(key(t), []).append(i)

    pos = 0
    covered = 0

    for n, run in enumerate(runs):
        if n == 0 and not leading:
            candidates = [0]
        else:
            lo = bisect.bisect_left(index.get(key(run[0]), []), pos)
            candidates = index.get(key(run[0]), [])[lo:]

        found = None
        best = (-1, None)

        for c in candidates:
            m = 0

            while m < len(run) and c + m < len(want) and want[c + m] == run[m]:
                m += 1

            if m == len(run):
                found = c
                break

            if m > best[0]:
                best = (m, c)

        if found is None:
            print('  Run %d of the report (%d elements, starting [%s]) is not in the reference after element %d' %
                  (n, len(run), describe(run[0]), pos))

            if best[1] is not None:
                m, c = best
                print('  Closest is at reference element %d, which differs after %d elements;' % (c, m))

                for k in range(max(0, m - 4), min(len(run), m + 5)):
                    w = want[c + k] if c + k < len(want) else None
                    print('    %s %-44s %s' % ('>>' if k == m else '  ', describe(run[k]), describe(w)))

            return (1, len(runs) - 1, 0)

        pos = found + len(run)
        covered += len(run)

    errors = 0
    breaks = max(0, len(runs) - 1) + (1 if leading else 0) + (1 if trailing else 0)

    if pos < len(want) and not prefix_ok and not trailing:
        print('  Report ends %d elements before the reference does' % (len(want) - pos))
        errors += 1

    if max_breaks is not None and breaks > max_breaks:
        print('  %d breaks in the flow, at most %d allowed' % (breaks, max_breaks))
        errors += 1

    return (errors, breaks, len(want) - covered)


def _place(elf, spec):
    if not spec:
        return None

    name, _, occurrence = spec.partition(':')
    return (elf.symbols[name], int(occurrence) if occurrence else 1)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--report', required=True)
    ap.add_argument('--expect', help='Truth format file that the complete report must match')
    ap.add_argument('--truth', help='Truth format file to compare a section against')
    ap.add_argument('--elf', help='Image, for --from and --to')
    ap.add_argument('--section', action='append', default=[], metavar='FROM,TO',
                    help='Section to compare. May be repeated. Either end may be empty for start/end of data.')
    ap.add_argument('--prefix-ok', action='store_true', help='With an open ended section, the report may stop early')
    ap.add_argument('--max-breaks', type=int, default=0,
                    help='Breaks in the flow (overflows, code not in the image) to tolerate in each section. The '
                         'unbroken runs between them must each match the reference exactly.')
    ap.add_argument('--min-cover', type=float, default=0,
                    help='With --max-breaks, the least fraction of the reference that the report must account for')
    ap.add_argument('--min', type=int, default=1, help='Minimum number of elements each comparison must cover')
    ap.add_argument('--conditions', action='store_true',
                    help='The trace protocol says whether the condition of every instruction passed, not only of branches (ETMv3)')
    args = ap.parse_args()

    got = parse_report(args.report)
    errors = 0

    # A debugger halting the core is reported as an exception. It is the end of the run, and not part of the program.
    for i, t in enumerate(got):
        if t[0] == 'E' and t[1] == EXC_DEBUG_HALT:
            got = got[:i]
            break

    if args.expect:
        want = parse_truth(args.expect, args.conditions)
        errors += compare(got, want)
        print('%d elements compared with %s, %d errors' % (len(got), args.expect, errors))

    if args.truth:
        want = parse_truth(args.truth, args.conditions)
        elf = Elf(args.elf) if args.elf else None

        for s in args.section or [',']:
            a, _, b = s.partition(',')
            g = section(got, _place(elf, a), _place(elf, b))
            w = section(want, _place(elf, a), _place(elf, b))

            if g is None or w is None:
                print('  Section %s not found in %s' % (s, 'report' if g is None else 'reference'))
                errors += 1
                continue

            if len(g) < args.min:
                print('  Section %s only has %d elements' % (s, len(g)))
                errors += 1

            if args.max_breaks:
                g = [t[:1] if t[0] == '?' else t for t in g]
                e, breaks, missed = compare_resync(g, w, args.max_breaks, prefix_ok=args.prefix_ok and not b)
                cover = 1 - missed / max(1, len(w))

                if not e and cover < args.min_cover:
                    print('  Only %.1f%% of the reference is accounted for' % (100 * cover))
                    e = 1

                errors += e
                print('Section [%s]: %d elements compared, %d breaks, %.1f%% of reference covered, %s' %
                      (s, len(g), breaks, 100 * cover, 'MISMATCH' if e else 'every run matches exactly'))
            else:
                e = compare(g, w, prefix_ok=args.prefix_ok and not b)
                errors += e
                print('Section [%s]: %d elements compared, %s' % (s, len(g), 'MISMATCH' if e else 'exact match'))

    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
