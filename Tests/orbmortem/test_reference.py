#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
Decode the same capture with orbmortem and with the Arm reference decoder (OpenCSD, by way of tools/ocsdflow.c),
and check that the two say the same thing.

They are two implementations of the same specification that share nothing, so where they agree neither is likely
to be wrong. For ETMv3 the reference decoder gives no return address for an exception (the protocol has none, and
orbmortem works it out), so there only the fact of the exception and its number are compared. The comparison stops
where the image starts to run code that is not in it (if it does); orbmortem says that it cannot follow that, and
the reference decoder carries on regardless.

    test_reference.py --orbmortem <path> --reference <path> --elf <image> --trace <capture> [--spec-depth n]
"""

import argparse
import os
import subprocess
import sys
import tempfile

import check_exact


def decode(exe, args, report, depth):
    cmd = [exe, '-M', '-P', args.protocol, '-e', args.elf, '-f', args.trace, '-o', report]

    if args.protocol == 'ETM4':
        cmd += ['-S', str(depth)]

    r = subprocess.run(cmd,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=300)

    if r.returncode:
        raise SystemExit('%s failed with exit code %d' % (exe, r.returncode))

    return check_exact.parse_report(report, speculative=True)


def segments(tokens):
    """Split at each place that trace was lost. The two decoders may differ around those, and may not differ between them."""
    out = [[]]
    complete = True
    skipping = False

    for t in tokens:
        if t[0] in ('O', 'S', 'G'):
            skipping = False

            if out[-1]:
                out.append([])
        elif t[0] == 'V':
            # Not confirmed by the trace source from here until trace is next lost; the reference decoder leaves that out
            skipping = True
        elif t[0] == '?':
            # Code that is not in the image
            complete = False
            break
        elif not skipping:
            out[-1].append(t)

    return [s for s in out if s], complete


def drop_cancelled(x, y):
    """
    ETMv3: an exception can say that the instruction traced before it was cancelled (IHI0014Q 7.5.2). The reference
    decoder (OpenCSD 1.9.0) only acts on that if the instruction was the only one in its P-header packet; it means to
    hold the last instruction of each packet back in case, but OcsdGenElemList::pendLastNElem() does nothing unless
    it is asked to hold back at least as many elements as there are. So where the reference decoder has one more
    instruction than orbmortem before an exception, and that instruction is at the address that orbmortem says the
    exception returns to (which is to say, it had not been executed when the exception was taken), leave it out.
    Returns what is left of y and how many were left out.
    """
    out = []
    i = 0
    n = 0

    for k, t in enumerate(y):
        if (i < len(x) and x[i][0] == 'E' and x[i][2] is not None and t[0] == 'I' and t[1] == x[i][2] and
                k + 1 < len(y) and y[k + 1][0] == 'E' and y[k + 1][1] == x[i][1]):
            n += 1
            continue

        out.append(t)
        i += 1

    return out, n


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--orbmortem', required=True)
    ap.add_argument('--reference', required=True, help='Built from tools/ocsdflow.c')
    ap.add_argument('--elf', required=True)
    ap.add_argument('--trace', required=True)
    ap.add_argument('--protocol', default='ETM4', help='Trace protocol the capture is in (ETM4 or ETM3.5)')
    ap.add_argument('--spec-depth', type=int, default=0, help='Maximum speculation depth of the trace source (TRCIDR8)')
    ap.add_argument('--min', type=int, default=5000, help='Fewest instructions that have to be compared')
    ap.add_argument('--edge', type=int, default=8,
                    help='Instructions either side of a loss of trace that one may report and the other not')
    args = ap.parse_args()

    with tempfile.TemporaryDirectory(prefix='orbmortem-ref-') as tmp:
        ours = decode(args.orbmortem, args, os.path.join(tmp, 'a'), args.spec_depth)
        theirs = decode(args.reference, args, os.path.join(tmp, 'b'), args.spec_depth)

    a, complete = segments(ours)
    b, _ = segments(theirs)
    errors = 0
    compared = 0
    kept = 0

    if not complete:
        # The reference decoder carries on past where orbmortem stops, so it cannot be known how much it should have
        b = b[:len(a)]

    if len(a) != len(b):
        print('ERROR: orbmortem has %d runs of unbroken trace, reference decoder has %d' % (len(a), len(b)))
        return 1

    for n, (x, y) in enumerate(zip(a, b)):
        # Line the two up; how soon after a loss each starts again, and how close to the next it gets, can differ
        offset = None

        for d in range(args.edge + 1):
            if x[d:d + 4] == y[:4]:
                offset = (d, 0)
                break

            if y[d:d + 4] == x[:4]:
                offset = (0, d)
                break

        if offset is None:
            print('ERROR: run %d does not start in the same place; orbmortem [%s], reference decoder [%s]' % (
                n, check_exact.describe(x[0]), check_exact.describe(y[0])))
            errors += 1
            continue

        x = x[offset[0]:]
        y = y[offset[1]:]

        if args.protocol != 'ETM4':
            y, n_kept = drop_cancelled(x, y)
            kept += n_kept

        m = min(len(x), len(y))

        for i in range(m):
            if x[i] != y[i]:
                print('ERROR: run %d element %d; orbmortem [%s], reference decoder [%s] (after [%s])' % (
                    n, i, check_exact.describe(x[i]), check_exact.describe(y[i]), check_exact.describe(x[i - 1]) if i else 'start'))
                errors += 1
                break
        else:
            if abs(len(x) - len(y)) > args.edge and (complete or n + 1 < len(a) or len(y) < len(x)):
                print('ERROR: run %d; orbmortem has %d elements, reference decoder has %d' % (n, len(x), len(y)))
                errors += 1

            compared += sum(1 for t in x[:m] if t[0] == 'I')

    if compared < args.min:
        print('ERROR: only %d instructions compared, expected at least %d' % (compared, args.min))
        errors += 1

    if kept:
        print('%d instructions that the trace source cancelled were reported by the reference decoder all the same' % kept)

    print('%d instructions in %d runs of unbroken trace compared with the reference decoder, %d errors' % (compared, len(a), errors))
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
