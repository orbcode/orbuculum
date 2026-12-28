#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
Drive orbmortem with synthesised ETMv3 traces and check its output instruction for instruction.

The ETMv3 counterpart of test_synth.py. A record of exactly what the test image executed (data/<image>.truth.gz,
made by sim/armsim.py) is turned into trace by a model of the trace macrocell (sim/etm3enc.py), decoded by
orbmortem, and the result compared with what went in;

  configs   : The complete run, in every combination of the choices a macrocell has to make (how atoms are packed
              into P-headers, both branch address encodings and every length of them, branch output, exception
              forms, exceptions that cancel the instruction or the exception return before them, resynchronisation
              in each of its forms, timestamps, trigger and ignore packets)
  starts    : Trace switched on at every single instruction in turn
  exceptions: An exception taken at every single instruction in turn, cancelling it and not, including nested ones
              and ones that follow straight on from another
  wraps     : A post-mortem buffer that begins at every byte offset, and ends at every byte offset
  holes     : Trace overflows and trace off/on gaps at every instruction in turn
  fuzz      : Corrupted trace. No particular output is expected, but orbmortem must survive it.

    test_synth3.py --orbmortem <path> --elf <image> --truth <truth file> [--suite name,...] [--quick]

With --reference what is run is the reference decoder (tools/ocsdflow.c) instead, which checks the traces
rather than orbmortem.
"""

import argparse
import os
import random
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'sim'))

import check_exact
import etm3enc
import test_synth
from check_exact import AnyReturn
from elfmini import Elf
from test_synth import handler_runs, interesting, splice

SUITES = ('configs', 'starts', 'exceptions', 'wraps', 'holes', 'fuzz')

# Everything that the generator can make, all of which has to have been made by the time that 'configs' is done
FORMS = {'phdr-format1', 'phdr-format2', 'branch-1-bytes', 'branch-2-bytes', 'branch-3-bytes', 'branch-4-bytes', 'branch-5-bytes',
         'exception-1-byte', 'exception-2-bytes', 'exception-cancel', 'exception-return', 'cancel-instruction', 'cancel-return',
         'isync-lsip', 'isync-reason-0', 'isync-reason-1', 'isync-reason-3', 'timestamp', 'trigger-ignore'}

REFERENCE = False
SHARD = (0, 1)


def config(**kw):
    """
    The reference decoder (OpenCSD 1.9.0) cannot be relied on to act on an instruction, or an exception return, being
    cancelled; see test_reference.py. So it is not given any of those. Neither will it have an A-sync of more than
    five zeros anywhere but at the start, although the specification allows any number (IHI0014Q 7.10.4), and it
    leaves out the instruction that a Load/Store in Progress I-sync says was executed (its source marks that as still to be done).
    """
    if REFERENCE:
        kw['lsip'] = 0.0
        kw['async_zeros'] = 5
        kw['cancel'] = 0.0
        kw['cancel_return'] = 0.0

    return etm3enc.Config(**kw)


class Runner(test_synth.Runner):
    def decode(self, data, name, alt=True):
        """Run the decoder over trace data, returning (tokens or None, return code)"""
        trace = os.path.join(self.tmp, name + '.etm')
        report = os.path.join(self.tmp, name + '.rep')

        with open(trace, 'wb') as f:
            f.write(data)

        try:
            r = subprocess.run([self.orbmortem, '-M', '-P', 'ETM3.5', '-p', 'ETM', '-e', self.elffile, '-f', trace, '-o', report] +
                               ([] if alt else ['-A']), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=self.timeout)
            rc = r.returncode
        except subprocess.TimeoutExpired:
            return None, 'timeout'

        got = check_exact.parse_report(report) if os.path.exists(report) else None
        os.unlink(trace)

        if os.path.exists(report):
            os.unlink(report)

        return got, rc

    def check(self, label, data, expected, prefix_ok=False, least=0, survive=False, alt=True):
        self.serial += 1
        got, rc = self.decode(data, 't%d' % self.serial, alt)

        if rc != 0 or got is None:
            return '%s: decoder failed (%s)' % (label, rc)

        if survive:
            return None

        if self.reference:
            # Trace that has been lost is reported as lost and then as started again
            got = [t for i, t in enumerate(got) if not (t == ('S',) and i and got[i - 1] == ('O',))]

            # ...and it remarks on there being nothing to be made of what is in front of the first synchronisation
            while got and got[0] == ('G',):
                got = got[1:]

        for t in got:
            if t[0] in ('?', 'G'):
                return '%s: flow lost at report line %s' % (label, t[1] if len(t) > 1 else '?')

        n = min(len(got), len(expected))

        for i in range(n):
            g, e = got[i], expected[i]

            # Where an exception will return to has to be given when it can be known, and not when it cannot. The
            # reference decoder never gives it.
            if g != e or (not self.reference and isinstance(g, AnyReturn) != isinstance(e, AnyReturn)):
                if self.reference and prefix_ok and i == len(got) - 1 and i >= least:
                    # The reference decoder makes what it can of a packet that the end of the buffer has cut short,
                    # which for an I-sync is an instruction somewhere that nothing was executed
                    break

                return '%s: element %d is [%s], expected [%s] (after [%s])' % (
                    label, i, check_exact.describe(g), check_exact.describe(e), check_exact.describe(expected[i - 1]) if i else 'start')

        if len(got) > len(expected):
            return '%s: %d more elements than expected, first is [%s]' % (label, len(got) - len(expected), check_exact.describe(got[n]))

        if len(got) < len(expected) and not prefix_ok:
            return '%s: stops %d elements short, next expected [%s]' % (label, len(expected) - len(got), check_exact.describe(expected[n]))

        if len(got) < least:
            return '%s: only %d elements recovered, at least %d were available' % (label, len(got), least)

        return None

    def run(self, suite, jobs):
        """jobs yields (label, function that returns (data, expected, kwargs)). Only those that are ours are made."""
        futures = []

        def one(label, make):
            data, expected, kw = make()
            return self.check(label, data, expected, **kw)

        for n, (label, make) in enumerate(jobs):
            if n % SHARD[1] == SHARD[0] and (n // SHARD[1]) % self.every == 0:
                futures.append(self.pool.submit(one, label, make))

        failures = 0

        for f in futures:
            e = f.result()
            self.runs += 1

            if e:
                failures += 1
                print('  FAIL %s' % e)

        print('%-10s: %5d traces, %d failures' % (suite, len(futures), failures))
        self.failures += failures


def job(elf, toks, cfg, label, forms=None, **kw):
    def make():
        data, expected, enc = etm3enc.encode(elf, toks, cfg, **kw)

        if forms is not None:
            forms.update(enc.forms)

        return data, expected, {'alt': cfg.alt}

    return (label, make)


# ----------------------------------------------------------------------------------------------
def suite_configs(elf, tokens, quick, forms):
    base = [
        {}, {'alt': False}, {'bb': True}, {'bb': True, 'alt': False},
        {'atoms': 'single'}, {'atoms': 'pairs'}, {'atoms': 'random'},
        {'addr': 'full'}, {'addr': 'extra'}, {'addr': 'full', 'alt': False}, {'addr': 'extra', 'alt': False},
        {'exc_long': True}, {'exc_long': True, 'alt': False},
        {'cancel': 1.0}, {'cancel': 0.5, 'atoms': 'random'}, {'cancel': 1.0, 'alt': False}, {'cancel_return': 1.0},
        {'cancel': 0.5, 'cancel_return': 0.5, 'bb': True},
        {'after_indirect': 'address'}, {'after_indirect': 'address', 'cancel': 1.0},
        {'sync': 1}, {'sync': 2}, {'sync': 17, 'sync_async': False}, {'sync': 5, 'lsip': 1.0}, {'sync': 3, 'lsip': 0.5, 'alt': False},
        {'ts': 1}, {'ts': 5, 'noise': 3}, {'noise': 1}, {'reason': etm3enc.DEBUG_EXIT},
        {'bb': True, 'sync': 3, 'ts': 2, 'noise': 2, 'atoms': 'random', 'cancel': 0.3},
    ]
    rnd = random.Random(42)

    for n in range(8 if quick else 60):
        base.append({
            'alt': rnd.random() < 0.7, 'bb': rnd.random() < 0.3, 'atoms': rnd.choice(('greedy', 'single', 'pairs', 'random')),
            'addr': rnd.choice(('auto', 'auto', 'full', 'extra')), 'exc_long': rnd.random() < 0.3,
            'cancel': rnd.choice((0.0, 0.2, 1.0)), 'cancel_return': rnd.choice((0.0, 0.5)),
            'after_indirect': rnd.choice(('none', 'address')), 'sync': rnd.choice((0, 0, 1, 5, 50, 500)),
            'sync_async': rnd.random() < 0.7, 'lsip': rnd.choice((0.0, 0.3)), 'ts': rnd.choice((0, 0, 1, 7)),
            'noise': rnd.choice((0, 0, 1, 9)), 'seed': n + 100})

    for kw in base:
        cfg = config(**kw)
        yield job(elf, tokens, cfg, 'config [%s]' % cfg, forms)


def suite_starts(elf, tokens, quick, forms):
    cfgs = [{}, {'bb': True}, {'atoms': 'single', 'alt': False}]

    for k in interesting(elf, tokens, 150 if quick else 0):
        window = tokens[k:k + 600]

        for kw in (cfgs if not quick else cfgs[:1]):
            cfg = config(seed=k, **kw)
            yield job(elf, window, cfg, 'trace started at token %d (%08x) [%s]' % (k, tokens[k][1], cfg))


def suite_exceptions(elf, tokens, quick, forms):
    runs = handler_runs(tokens)

    if not runs:
        raise SystemExit('No exception handler executions in the reference to work with')

    kinds = sorted(runs)
    cfgs = [{}, {'cancel': 1.0}, {'bb': True, 'cancel': 0.5}, {'alt': False, 'cancel': 1.0, 'atoms': 'single'},
            {'after_indirect': 'address', 'exc_long': True}]
    n = 0

    for k in interesting(elf, tokens, 150 if quick else 0):
        lo = max(0, k - 300)
        hi = min(len(tokens), k + 300)
        n += 1
        run = runs[kinds[n % len(kinds)]]

        # One exception, just before this instruction
        one = splice(tokens[lo:hi], k - lo, run)

        # The same, but with another taken at an instruction inside its handler
        inner = runs[kinds[(n + 1) % len(kinds)]]
        places = [i for i in range(1, len(run)) if run[i][0] == 'I']
        where = places[n % len(places)] if places else 1
        nested = splice(tokens[lo:hi], k - lo, [run[0]] + splice(run[1:], where - 1, inner))

        # ...and two in a row at the same place, the second following straight on from the first
        chained = splice(tokens[lo:hi], k - lo, run + [('E', inner[0][1], etm3enc.TAILCHAIN)] + inner[1:])

        for what, toks in (('exception', one), ('nested exceptions', nested), ('chained exceptions', chained)):
            for kw in (cfgs if not quick else cfgs[:2]):
                cfg = config(seed=k, cancel_return=0.5 if what.startswith('chained') else 0.0, **kw)
                yield job(elf, toks, cfg, '%s at token %d (%08x) [%s]' % (what, k, tokens[k][1], cfg))


def suite_wraps(elf, tokens, quick, forms):
    window = tokens[:6000]

    for kw in ({'sync': 60}, {'sync': 60, 'bb': True, 'ts': 4, 'alt': False}):
        cfg = config(**kw)
        data, expected, enc = etm3enc.encode(elf, window, cfg)
        step = 7 if quick else 1

        # Buffer that starts part way through; everything from the first complete synchronisation on must be recovered
        for cut in range(1, min(len(data) - 200, 2500), step):
            sync = next((s for s in enc.syncs if s[0] >= cut), None)

            if sync is None:
                break

            yield ('buffer starts at byte %d [%s]' % (cut, cfg),
                   lambda cut=cut, sync=sync, data=data, expected=expected, cfg=cfg: (data[cut:], [('S',)] + expected[sync[1]:], {'alt': cfg.alt}))

        # Buffer that stops part way through; nothing wrong may be reported, and nothing complete may be lost
        for cut in range(len(data) - 1, max(len(data) - 1500, 100), -step):
            least = max((p[1] for p in enc.packets if p[0] <= cut), default=0)
            yield ('buffer ends at byte %d [%s]' % (cut, cfg),
                   lambda cut=cut, least=least, data=data, expected=expected, cfg=cfg: (data[:cut], expected, {'prefix_ok': True, 'least': least, 'alt': cfg.alt}))


def suite_holes(elf, tokens, quick, forms):
    cfgs = [{}, {'bb': True, 'atoms': 'random'}]

    for n, k in enumerate(interesting(elf, tokens, 100 if quick else 0)):
        lo = max(0, k - 200)
        hi = min(len(tokens), k + 400)
        window = tokens[lo:hi]
        size = (3, 11, 40, 150)[n % 4]

        for kw in (cfgs if not quick else cfgs[:1]):
            cfg = config(seed=k, **kw)
            yield job(elf, window, cfg, 'overflow at token %d (%08x) losing %d [%s]' % (k, tokens[k][1], size, cfg), overflow_at=[(k - lo, size)])
            yield job(elf, window, cfg, 'trace off at token %d (%08x) for %d [%s]' % (k, tokens[k][1], size, cfg), gaps=[(k - lo, size)])


def suite_fuzz(elf, tokens, quick, forms):
    """Damaged trace. All that is asked is that the decoder terminates normally."""
    rnd = random.Random(7)
    data, _, _ = etm3enc.encode(elf, tokens[:3000], config(sync=20, ts=6, noise=9, cancel=0.5, lsip=0.3))
    cases = []

    for n in range(100 if quick else 1500):
        d = bytearray(data[:rnd.randrange(64, len(data))])
        kind = n % 5

        for _ in range(rnd.choice((1, 1, 2, 5, 30))):
            if not d:
                break

            p = rnd.randrange(len(d))

            if kind == 0:
                d[p] ^= 1 << rnd.randrange(8)
            elif kind == 1:
                d[p] = rnd.randrange(256)
            elif kind == 2:
                del d[p:p + rnd.randrange(1, 6)]
            elif kind == 3:
                d[p:p] = bytes(rnd.randrange(256) for _ in range(rnd.randrange(1, 6)))
            else:
                d[p:p + rnd.randrange(1, 40)] = bytes(rnd.randrange(256) for _ in range(rnd.randrange(1, 40)))

        cases.append(bytes(d))

    for n in range(20 if quick else 200):
        cases.append(bytes(rnd.randrange(256) for _ in range(rnd.randrange(1, 4000))))

    cases += [b'', b'\x00', bytes(5000), bytes([0xFF] * 5000), bytes(5) + b'\x80', (bytes(5) + b'\x80') * 50,
              bytes(5) + b'\x80\x08', bytes(5) + b'\x80\x08\xa1\x01\x00\x00\x20', bytes(5) + b'\x80\x08\x21\x01\x00\x00\x20' + bytes([0xBC] * 4000)]

    for i, d in enumerate(cases):
        yield ('fuzz case %d' % i, lambda d=d: (d, [], {'survive': True}))


# ----------------------------------------------------------------------------------------------
def share_out(args, n):
    """Run n copies of this, each doing its own share of the traces, and add up what they say"""
    procs = [subprocess.Popen([sys.executable, os.path.abspath(__file__)] + sys.argv[1:] + ['--shard', '%d/%d' % (k, n)],
                              stdout=subprocess.PIPE, text=True) for k in range(n)]
    traces = {}
    failures = {}
    forms = set()
    broken = 0
    shown = 0

    for k, p in enumerate(procs):
        out, _ = p.communicate()

        for line in out.splitlines():
            m = re.match(r'^(\w+) *: +(\d+) traces, (\d+) failures$', line)

            if line.startswith('FORMS'):
                forms.update(line.split()[1:])
            elif m:
                traces[m.group(1)] = traces.get(m.group(1), 0) + int(m.group(2))
                failures[m.group(1)] = failures.get(m.group(1), 0) + int(m.group(3))
            elif line.startswith('  FAIL'):
                shown += 1

                if shown <= args.show:
                    print(line)

        if p.returncode not in (0, 1):
            print('  FAIL part %d of %d of the work did not finish (exit code %s)' % (k + 1, n, p.returncode))
            broken += 1

    if shown > args.show:
        print('  ...and %d more' % (shown - args.show))

    for s in args.suite.split(','):
        print('%-10s: %5d traces, %d failures' % (s, traces.get(s, 0), failures.get(s, 0)))

    return finish(args, forms, sum(traces.values()), sum(failures.values()) + broken)


def finish(args, forms, traces, failures):
    if 'configs' in args.suite.split(',') and not args.every > 1:
        missing = FORMS - forms - ({'cancel-return', 'cancel-instruction', 'exception-cancel', 'isync-lsip'} if REFERENCE else set())

        if missing:
            print('  FAIL packet forms never generated: %s' % ', '.join(sorted(missing)))
            failures += 1

    print('%d traces decoded, %d failures' % (traces, failures))
    return 1 if failures else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--orbmortem', required=True)
    ap.add_argument('--elf', required=True)
    ap.add_argument('--truth', required=True)
    ap.add_argument('--suite', default=','.join(SUITES))
    ap.add_argument('--quick', action='store_true', help='Sample each sweep rather than doing all of it')
    ap.add_argument('--reference', action='store_true',
                    help='What is being run is the reference decoder (tools/ocsdflow.c), to check the traces rather than orbmortem')
    ap.add_argument('--every', type=int, default=1, help='Only decode one trace in this many (for builds that are very slow)')
    ap.add_argument('--show', type=int, default=8, help='Number of failures to give the detail of')
    ap.add_argument('--timeout', type=int, default=60, help='Seconds to allow each decode (a sanitizer build needs a lot more)')
    ap.add_argument('--jobs', type=int, default=test_synth.processors(), help='Number of processors to use')
    ap.add_argument('--shard', help=argparse.SUPPRESS)
    args = ap.parse_args()

    global REFERENCE, SHARD
    REFERENCE = args.reference

    if args.shard:
        SHARD = tuple(int(x) for x in args.shard.split('/'))
    elif args.jobs > 1:
        return share_out(args, args.jobs)

    elf = Elf(args.elf)
    tokens = check_exact.parse_truth(args.truth, conditions=True)

    # Code that is run from somewhere the image has nothing cannot be encoded, or followed. Leave it to the
    # tests that use real hardware and stop when it is reached.
    for i, t in enumerate(tokens):
        if t[0] == 'I' and elf.halfword(t[1]) is None:
            tokens = tokens[:i]
            break

    forms = set()

    with tempfile.TemporaryDirectory(prefix='orbmortem-synth3-') as tmp:
        runner = Runner(args.orbmortem, args.elf, tmp, 1 if args.shard else args.jobs, [], args.timeout, args.reference)
        runner.every = args.every

        for s in args.suite.split(','):
            if s == 'fuzz' and args.reference:
                continue

            runner.run(s, globals()['suite_' + s](elf, tokens, args.quick, forms))

    if args.shard:
        print('FORMS ' + ' '.join(sorted(forms)))
        return 1 if runner.failures else 0

    return finish(args, forms, runner.runs, runner.failures)


if __name__ == '__main__':
    sys.exit(main())
