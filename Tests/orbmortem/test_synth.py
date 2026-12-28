#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
Drive orbmortem with synthesised ETMv4 traces and check its output instruction for instruction.

A record of exactly what the test image executed (data/<image>.truth.gz, made by sim/armsim.py) is
turned into trace by a model of the trace unit (sim/etm4enc.py), decoded by orbmortem, and the
result compared with what went in. Because the trace is made here, any circumstance can be set
up on demand and exhaustively, which cannot be done with hardware;

  configs   : The complete run, in every combination of the choices a trace unit has to make
              (atom packing, address forms, return stack, branch broadcast, exception forms,
              resynchronisation, timestamps, event packets)
  starts    : Trace switched on at every single instruction in turn
  exceptions: An exception taken at every single instruction in turn, including nested ones,
              ones that tail chain, and ones inside the handler of another
  wraps     : A post-mortem buffer that begins at every byte offset, and ends at every byte offset
  holes     : Trace overflows and trace off/on gaps at every instruction in turn
  fuzz      : Corrupted trace. No particular output is expected, but orbmortem must survive it.
  spec      : A trace unit that reports execution before it is certain of it, at every speculation depth; branches
              traced the wrong way and corrected, execution down the wrong path and cancelled, in every packet form
              for doing so, on its own and together with all of the above. Only what was really executed may be
              reported, other than what was still not resolved when the trace ran out, which must be marked.

    test_synth.py --orbmortem <path> --elf <image> --truth <truth file> [--suite name,...] [--quick]
"""

import argparse
import concurrent.futures
import os
import random
import re
import subprocess
import sys
import tempfile
import zlib

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'sim'))

import check_exact
import etm4enc
import thumb_ref as ref
from elfmini import Elf

SUITES = ('configs', 'starts', 'exceptions', 'wraps', 'holes', 'fuzz', 'spec')


# Making the traces takes far longer than decoding them does, and python will only do that on one processor. So the
# work is shared out between a number of copies of this, each of which makes and checks its own part.
SHARD = (0, 1)
_encodes = 0


class Mine(bytes):
    """Trace that only this copy has made"""


SKIP = object()


def encode(elf, tokens, cfg, **kw):
    """etm4enc.encode, for places that make one trace for each check; only done if that trace is one of ours"""
    global _encodes
    _encodes += 1

    if _encodes % SHARD[1] != SHARD[0]:
        return SKIP, [], None

    data, expected, enc = etm4enc.encode(elf, tokens, cfg, **kw)
    return Mine(data), expected, enc


def mine(label, data):
    """Is this copy the one that checks this trace?"""
    if data is SKIP:
        return False

    if isinstance(data, Mine) or SHARD[1] == 1:
        return True

    # Everyone has this one (it was cut from a trace that all of us made), so it is selected by name
    return zlib.crc32(label.encode()) % SHARD[1] == SHARD[0]


class Runner:
    def __init__(self, orbmortem, elffile, tmp, jobs, extra=(), timeout=60, reference=False):
        self.timeout = timeout
        self.reference = reference
        self.protocol = 'ETM4'
        self.show = 8
        self.every = 1
        self.orbmortem = orbmortem
        self.extra = list(extra)
        self.elffile = elffile
        self.tmp = tmp
        self.pool = concurrent.futures.ThreadPoolExecutor(max_workers=jobs)
        self.serial = 0
        self.failures = 0
        self.runs = 0

    def decode(self, data, name, spec=None):
        """
        Run orbmortem over trace data, returning (tokens or None, return code). spec is the speculation depth to
        tell it about, in which case where it says that what follows is unconfirmed is part of the result.
        """
        trace = os.path.join(self.tmp, name + '.etm')
        report = os.path.join(self.tmp, name + '.rep')

        with open(trace, 'wb') as f:
            f.write(data)

        try:
            r = subprocess.run([self.orbmortem, '-M', '-P', self.protocol, '-p', 'ETM', '-e', self.elffile, '-f', trace, '-o', report] + self.extra +
                               (['-S', str(spec)] if spec is not None else []),
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=self.timeout)
            rc = r.returncode
        except subprocess.TimeoutExpired:
            return None, 'timeout'

        got = check_exact.parse_report(report, speculative=spec is not None) if os.path.exists(report) else None
        os.unlink(trace)

        if os.path.exists(report):
            os.unlink(report)

        return got, rc

    def check(self, label, data, expected, prefix_ok=False, least=0, keep=False, spec=None, survive=False, certain=False,
              retracted=False, unsure=False):
        """
        Decode data and compare with expected. Returns an error description, or None. With survive all that is
        asked is that orbmortem finishes. With certain only what is reported as confirmed is compared. With
        retracted the report has to say that the trace source took back something already reported.
        """
        self.serial += 1
        name = 't%d' % self.serial
        got, rc = self.decode(data, name, spec)

        if rc != 0 or got is None:
            return '%s: orbmortem failed (%s)' % (label, rc)

        if survive:
            return None

        if self.reference:
            # It says nothing at all about what was not confirmed, and is not in the business of being told the wrong depth.
            # Trace that is lost before there has been any is reported as lost, not as started and then lost, and it does
            # not remark on things from before the trace began being cancelled.
            if retracted or unsure or (expected[:1] == [('S',)] and got[:1] == [('O',)]):
                return None

            # What was not confirmed by the time that trace was lost, or ran out, it does not report
            trimmed = []
            skipping = False

            for t in expected:
                if t[0] == 'V':
                    skipping = True
                elif t[0] == 'O':
                    skipping = False

                if not skipping:
                    trimmed.append(t)

            expected = trimmed

            # ...and a loss of trace with nothing after it goes unreported, there being nothing to report it with
            while len(expected) > len(got) and expected[-1][0] in ('O', 'S'):
                expected = expected[:-1]

            if ('V',) in got:
                got = got[:got.index(('V',))]

        if retracted:
            return None if any(t[0] == 'X' for t in got) else '%s: nothing to say that the trace source took back what was reported' % label

        if certain and ('V',) in got:
            got = got[:got.index(('V',))]

        for t in got:
            if t[0] == '?':
                return '%s: assembly not found at report line %d' % (label, t[1])

            if t[0] == 'X':
                return '%s: trace source said to have taken back something already reported, at report line %d' % (label, t[1])

        n = min(len(got), len(expected))

        for i in range(n):
            if got[i] != expected[i]:
                return '%s: element %d is [%s], expected [%s] (after [%s])' % (
                    label, i, check_exact.describe(got[i]), check_exact.describe(expected[i]),
                    check_exact.describe(expected[i - 1]) if i else 'start')

        if len(got) > len(expected):
            return '%s: %d more elements than expected, first is [%s]' % (label, len(got) - len(expected), check_exact.describe(got[n]))

        if len(got) < len(expected) and not prefix_ok:
            return '%s: stops %d elements short, next expected [%s]' % (label, len(expected) - len(got), check_exact.describe(expected[n]))

        if len(got) < least:
            return '%s: only %d elements recovered, at least %d were available' % (label, len(got), least)

        return None

    def run(self, suite, jobs):
        """jobs is an iterable of (label, data, expected, kwargs). Returns number of failures."""
        ours = ((label, data, expected, kw) for label, data, expected, kw in jobs if mine(label, data))
        futures = [self.pool.submit(self.check, label, data, expected, **kw)
                   for n, (label, data, expected, kw) in enumerate(ours) if n % self.every == 0]
        failures = 0

        for f in futures:
            e = f.result()
            self.runs += 1

            if e:
                failures += 1

                if failures <= self.show:
                    print('  FAIL %s' % e)

        if failures > self.show:
            print('  ...and %d more' % (failures - self.show))

        print('%-10s: %5d traces, %d failures' % (suite, len(futures), failures))
        self.failures += failures
        return failures


# ----------------------------------------------------------------------------------------------
def handler_runs(tokens):
    """Pick out complete exception handler executions (entry to matching return) that can be reused elsewhere"""
    runs = {}
    i = 0

    while i < len(tokens):
        t = tokens[i]

        if t[0] == 'E' and t[2] != 0xFFFFFFFE and t[1] not in runs:
            depth = 0
            j = i

            while j < len(tokens):
                if tokens[j][0] == 'E':
                    depth += 1
                elif tokens[j][0] == 'R':
                    depth -= 1

                    # A chained exception carries straight on
                    if depth == 0 and not (j + 1 < len(tokens) and tokens[j + 1][0] == 'E' and tokens[j + 1][2] == 0xFFFFFFFE):
                        break

                j += 1

            if j < len(tokens):
                runs[t[1]] = tokens[i:j + 1]

        i += 1

    return runs


def splice(tokens, k, run):
    """Take the exception in run just before the instruction at tokens[k]"""
    entry = ('E', run[0][1], tokens[k][1])
    return tokens[:k] + [entry] + run[1:] + tokens[k:]


def suite_configs(elf, tokens, quick):
    base = [
        {}, {'bb': True}, {'rs': False}, {'rs_depth': 1}, {'rs_depth': 15},
        {'atoms': 'single'}, {'atoms': 'pairs'}, {'atoms': 'random'}, {'max_atoms': 1}, {'max_atoms': 3},
        {'addr': 'long'}, {'addr': 'noexact'}, {'exc': 'combined'}, {'exc_short': True},
        {'sync': 1}, {'sync': 2}, {'sync': 17}, {'ts': 1}, {'ts': 5, 'noise': 3}, {'noise': 1},
        {'context': False}, {'trace_on': False},
        {'bb': True, 'exc': 'combined'}, {'bb': True, 'atoms': 'single', 'addr': 'long'},
        {'rs': False, 'exc': 'combined', 'exc_short': True}, {'bb': True, 'sync': 3, 'ts': 2, 'noise': 2},
    ]
    rnd = random.Random(42)

    for n in range(8 if quick else 60):
        base.append({
            'bb': rnd.random() < 0.3, 'rs': rnd.random() < 0.8, 'rs_depth': rnd.choice((1, 2, 3, 4, 8, 15)),
            'atoms': rnd.choice(('greedy', 'single', 'pairs', 'random')), 'addr': rnd.choice(('auto', 'long', 'noexact')),
            'exc': rnd.choice(('auto', 'combined')), 'exc_short': rnd.random() < 0.5,
            'sync': rnd.choice((0, 0, 1, 5, 50, 500)), 'ts': rnd.choice((0, 0, 1, 7)), 'noise': rnd.choice((0, 0, 1, 9)),
            'context': rnd.random() < 0.8, 'max_atoms': rnd.choice((1, 2, 5, 24, 24)), 'seed': n + 100})

    for kw in base:
        cfg = etm4enc.Config(**kw)
        data, expected, _ = encode(elf, tokens, cfg)
        yield ('config [%s]' % cfg, data, expected, {})


def interesting(elf, tokens, limit):
    """
    Indices of instruction tokens worth using as the place for something to happen; the first execution of
    each distinct (previous instruction, instruction) pair, so that every way of arriving at every
    instruction that the image demonstrates is covered once.
    """
    seen = set()
    out = []
    prev = None

    for i, t in enumerate(tokens):
        if t[0] != 'I':
            prev = t
            continue

        key = (prev[:2] if prev else None, t[1])

        if key not in seen and i + 1 < len(tokens):
            seen.add(key)
            out.append(i)

        prev = t

    if limit and len(out) > limit:
        step = len(out) / limit
        out = [out[int(i * step)] for i in range(limit)]

    return out


def suite_starts(elf, tokens, quick):
    cfgs = [{}, {'bb': True}, {'atoms': 'single', 'rs': False}]

    for k in interesting(elf, tokens, 150 if quick else 0):
        window = tokens[k:k + 600]

        for n, kw in enumerate(cfgs if not quick else cfgs[:1]):
            cfg = etm4enc.Config(seed=k, **kw)
            data, expected, _ = encode(elf, window, cfg)
            yield ('trace started at token %d (%08x) [%s]' % (k, tokens[k][1], cfg), data, expected, {})


def suite_exceptions(elf, tokens, quick):
    runs = handler_runs(tokens)

    if not runs:
        raise SystemExit('No exception handler executions in the reference to work with')

    kinds = sorted(runs)
    cfgs = [{}, {'exc': 'combined'}, {'bb': True}, {'rs': False, 'exc_short': True, 'atoms': 'single'}]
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
        nested_run = [run[0]] + splice(run[1:], where - 1, inner)
        nested = splice(tokens[lo:hi], k - lo, nested_run)

        # ...and two in a row at the same place, the second chained on to the first
        chained_run = run + [('E', inner[0][1], 0xFFFFFFFE)] + inner[1:]
        chained = splice(tokens[lo:hi], k - lo, chained_run)

        for what, toks in (('exception', one), ('nested exceptions', nested), ('chained exceptions', chained)):
            for kw in (cfgs if not quick else cfgs[:2]):
                cfg = etm4enc.Config(seed=k, **kw)
                data, expected, _ = encode(elf, toks, cfg)
                yield ('%s at token %d (%08x) [%s]' % (what, k, tokens[k][1], cfg), data, expected, {})


def suite_wraps(elf, tokens, quick):
    window = tokens[:6000]

    for kw in ({'sync': 6}, {'sync': 6, 'bb': True, 'ts': 4}):
        cfg = etm4enc.Config(**kw)
        data, expected, enc = etm4enc.encode(elf, window, cfg)
        step = 7 if quick else 1

        # Buffer that starts part way through; everything from the first complete synchronisation on must be recovered
        for cut in range(1, min(len(data) - 200, 2500), step):
            sync = next((s for s in enc.syncs if s[0] >= cut), None)

            if sync is None:
                break

            yield ('buffer starts at byte %d [%s]' % (cut, cfg), data[cut:], expected[sync[2]:], {})

        # Buffer that stops part way through; nothing wrong may be reported, and nothing complete may be lost
        for cut in range(len(data) - 1, max(len(data) - 1500, 100), -step):
            least = max((p[1] for p in enc.packets if p[0] <= cut), default=0)
            yield ('buffer ends at byte %d [%s]' % (cut, cfg), data[:cut], expected, {'prefix_ok': True, 'least': least})


def suite_holes(elf, tokens, quick):
    cfgs = [{}, {'bb': True, 'atoms': 'random'}]

    for n, k in enumerate(interesting(elf, tokens, 100 if quick else 0)):
        lo = max(0, k - 200)
        hi = min(len(tokens), k + 400)
        window = tokens[lo:hi]
        size = (3, 11, 40, 150)[n % 4]

        for kw in (cfgs if not quick else cfgs[:1]):
            cfg = etm4enc.Config(seed=k, **kw)
            data, expected, _ = encode(elf, window, cfg, overflow_at=[(k - lo, size)])
            yield ('overflow at token %d (%08x) losing %d [%s]' % (k, tokens[k][1], size, cfg), data, expected, {})
            data, expected, _ = encode(elf, window, cfg, gaps=[(k - lo, size)])
            yield ('trace off at token %d (%08x) for %d [%s]' % (k, tokens[k][1], size, cfg), data, expected, {})


SPEC_BASE = [
    {'spec_depth': 1}, {'spec_depth': 1, 'commit': 'eager'}, {'spec_depth': 1, 'commit': 'random'},
    {'spec_depth': 1, 'flip': 0.2}, {'spec_depth': 1, 'wrong': 0.2}, {'spec_depth': 1, 'wrong': 0.2, 'late': 0.5, 'commit': 'random'},
    {'spec_depth': 1, 'exc_cancel': 1.0}, {'spec_depth': 1, 'wrong_addr': 0.3},
    {'spec_depth': 1, 'final': 'leave'}, {'spec_depth': 1, 'bb': True, 'wrong': 0.3, 'flip': 0.1},
    {'spec_depth': 2, 'wrong': 0.3, 'flip': 0.1}, {'spec_depth': 3, 'wrong': 0.5, 'commit': 'random'},
    {'spec_depth': 4, 'flip': 0.5, 'late': 0.5, 'commit': 'random'}, {'spec_depth': 4, 'flip': 0.5, 'late': 1.0},
    {'spec_depth': 4, 'wrong': 0.3, 'cancel': 'f1'}, {'spec_depth': 4, 'wrong': 0.3, 'atoms': 'single'},
    {'spec_depth': 4, 'wrong': 0.3, 'bb': True, 'commit': 'random'}, {'spec_depth': 4, 'wrong': 0.3, 'rs': False},
    {'spec_depth': 8, 'wrong': 0.4, 'flip': 0.2, 'late': 0.3, 'exc_cancel': 0.5, 'wrong_addr': 0.2, 'commit': 'random'},
    {'spec_depth': 8, 'wrong': 1.0}, {'spec_depth': 8, 'flip': 1.0}, {'spec_depth': 8, 'exc_cancel': 1.0, 'exc': 'combined'},
    {'spec_depth': 8, 'wrong': 0.3, 'final': 'leave'}, {'spec_depth': 8, 'commit': 'eager', 'wrong': 0.3, 'flip': 0.3},
    {'spec_depth': 15, 'wrong': 0.3, 'sync': 5, 'ts': 3, 'noise': 2}, {'spec_depth': 32, 'wrong': 0.3, 'flip': 0.3, 'exc_cancel': 0.3},
    {'spec_depth': 32, 'final': 'leave'}, {'spec_depth': 100, 'wrong': 0.3, 'commit': 'random', 'max_atoms': 3},
    {'spec_depth': 200, 'final': 'leave', 'wrong': 0.1},
]


SPEC_FORMS = {'commit', 'cancel-f1', 'cancel-f2', 'cancel-f3', 'mispredict', 'wrong-address'}


def spec_random(rnd, seed):
    return {
        'spec_depth': rnd.choice((1, 1, 1, 2, 3, 4, 7, 8, 16, 32, 64)), 'commit': rnd.choice(('implicit', 'eager', 'random', 'random')),
        'wrong': rnd.choice((0, 0.1, 0.3, 0.6)), 'flip': rnd.choice((0, 0.1, 0.4)), 'late': rnd.choice((0, 0.3, 1.0)),
        'exc_cancel': rnd.choice((0, 0.5, 1.0)), 'wrong_addr': rnd.choice((0, 0, 0.3)), 'cancel': rnd.choice(('auto', 'auto', 'f1')),
        'final': rnd.choice(('commit', 'commit', 'leave')),
        'bb': rnd.random() < 0.3, 'rs': rnd.random() < 0.8, 'rs_depth': rnd.choice((1, 2, 3, 4, 8, 15)),
        'atoms': rnd.choice(('greedy', 'single', 'pairs', 'random')), 'addr': rnd.choice(('auto', 'long', 'noexact')),
        'exc': rnd.choice(('auto', 'combined')), 'exc_short': rnd.random() < 0.5,
        'sync': rnd.choice((0, 0, 1, 5, 50, 500)), 'ts': rnd.choice((0, 0, 1, 7)), 'noise': rnd.choice((0, 0, 1, 9)),
        'context': rnd.random() < 0.8, 'max_atoms': rnd.choice((1, 2, 5, 24, 24)), 'seed': seed}


def suite_spec(elf, tokens, quick):
    rnd = random.Random(4242)
    seen = set()

    def job(what, toks, kw, **enckw):
        cfg = etm4enc.Config(**kw)
        data, expected, enc = encode(elf, toks, cfg, **enckw)
        if enc:
            seen.update(f for f in enc.formats if isinstance(f, str))
        return ('%s [%s]' % (what, cfg), data, expected, {'spec': cfg.spec_depth})

    # The complete run, in every way of going about it
    for kw in SPEC_BASE + [spec_random(rnd, n + 500) for n in range(10 if quick else 150)]:
        yield job('speculation', tokens, kw)

    # Around every instruction in turn, with as much going wrong as can
    runs = handler_runs(tokens)
    kinds = sorted(runs)
    heavy = [{'spec_depth': 1, 'wrong': 0.5, 'flip': 0.2, 'late': 0.3, 'exc_cancel': 1.0, 'commit': 'random'},
             {'spec_depth': 6, 'wrong': 0.7, 'flip': 0.2, 'late': 0.5, 'exc_cancel': 1.0, 'wrong_addr': 0.3, 'commit': 'random'},
             {'spec_depth': 6, 'wrong': 0.5, 'exc_cancel': 1.0, 'final': 'leave', 'bb': True, 'exc': 'combined'}]

    for n, k in enumerate(interesting(elf, tokens, 120 if quick else 0)):
        lo = max(0, k - 150)
        hi = min(len(tokens), k + 300)
        window = tokens[lo:hi]
        size = (3, 11, 40, 150)[n % 4]

        for m, kw in enumerate(heavy if not quick else [heavy[n % 3]]):
            kw = dict(kw, seed=k + m)
            yield job('speculation about token %d (%08x)' % (k, tokens[k][1]), window, kw)
            yield job('speculation, exception at token %d (%08x)' % (k, tokens[k][1]), splice(window, k - lo, runs[kinds[n % len(kinds)]]), kw)
            yield job('speculation, overflow at token %d (%08x) losing %d' % (k, tokens[k][1], size), window, kw, overflow_at=[(k - lo, size)])
            yield job('speculation, trace off at token %d (%08x) for %d' % (k, tokens[k][1], size), window, kw, gaps=[(k - lo, size)])

    # Buffers that start and stop anywhere. The wrong direction of a branch can be all that there is if the
    # trace stops before it is corrected, so that is left out; things that are cancelled are not.
    for kw in ({'spec_depth': 1, 'sync': 6, 'exc_cancel': 1.0, 'commit': 'random'},
               {'spec_depth': 5, 'sync': 6, 'exc_cancel': 1.0, 'commit': 'random', 'bb': True, 'ts': 4}):
        cfg = etm4enc.Config(**kw)
        data, expected, enc = etm4enc.encode(elf, tokens[:6000], cfg)
        step = 11 if quick else 1

        for cut in range(1, min(len(data) - 200, 2500), step):
            sync = next((s for s in enc.syncs if s[0] >= cut), None)

            if sync is None:
                break

            yield ('speculation, buffer starts at byte %d [%s]' % (cut, cfg), data[cut:], expected[sync[2]:], {'spec': cfg.spec_depth})

        for cut in range(len(data) - 1, max(len(data) - 1500, 100), -step):
            least = max((p[2] for p in enc.packets if p[0] <= cut), default=0)
            yield ('speculation, buffer ends at byte %d [%s]' % (cut, cfg), data[:cut], expected,
                   {'spec': cfg.spec_depth, 'prefix_ok': True, 'least': least, 'certain': True})

    # With the wrong path taken in the same buffers, everything from the first synchronisation must still be right
    for kw in ({'spec_depth': 1, 'sync': 6, 'wrong': 0.4, 'flip': 0.2, 'late': 0.3, 'exc_cancel': 0.5, 'commit': 'random'},
               {'spec_depth': 5, 'sync': 6, 'wrong': 0.4, 'flip': 0.2, 'late': 0.3, 'exc_cancel': 0.5, 'commit': 'random'}):
        cfg = etm4enc.Config(**kw)
        data, expected, enc = etm4enc.encode(elf, tokens[:6000], cfg)

        for cut in range(1, min(len(data) - 200, 2500), 11 if quick else 1):
            sync = next((s for s in enc.syncs if s[0] >= cut), None)

            if sync is None:
                break

            yield ('speculation with correction, buffer starts at byte %d [%s]' % (cut, cfg), data[cut:], expected[sync[2]:],
                   {'spec': cfg.spec_depth})

    # Not told that the source speculates; it cannot be corrected, but it has to be said that the report is wrong
    cfg = etm4enc.Config(spec_depth=4, wrong=0.5, cancel='f1')
    data, expected, _ = etm4enc.encode(elf, tokens[:3000], cfg)
    yield ('speculation that was not expected [%s]' % cfg, data, expected, {'retracted': True})
    cfg = etm4enc.Config(spec_depth=4, flip=0.5, cancel='f1')
    data, expected, _ = etm4enc.encode(elf, tokens[:3000], cfg)
    yield ('correction that was not expected [%s]' % cfg, data, expected, {'retracted': True})

    # ...and the same when told that it speculates less than it does
    cfg = etm4enc.Config(spec_depth=6, wrong=1.0, cancel='f1', commit='implicit')
    data, expected, _ = etm4enc.encode(elf, tokens[:3000], cfg)
    yield ('more speculation than expected [%s]' % cfg, data, expected, {'retracted': True, 'spec': 1})

    # Something from before the start of the trace is cancelled; where execution went back to cannot be known
    cfg = etm4enc.Config(spec_depth=4, trace_on=False)
    data, expected, _ = etm4enc.encode(elf, tokens[:500], cfg)
    start = next(t[1] for t in tokens if t[0] == 'I')
    lead = etm4enc.ASYNC + bytes([0x01, 0x05, 0x00, 0x02, 0x9B, (start >> 1) & 0x7F, (start >> 8) & 0xFF, (start >> 16) & 0xFF, (start >> 24) & 0xFF])
    yield ('cancel of what was never seen', lead + bytes([0x2E, 0x02]) + data, [('G',)] + expected, {'spec': 4, 'unsure': True})

    # Damaged trace full of all of this
    data, _, _ = etm4enc.encode(elf, tokens[:3000], etm4enc.Config(spec_depth=4, wrong=0.4, flip=0.2, late=0.3, exc_cancel=0.5,
                                                                    commit='random', sync=20, ts=6, noise=9))

    for n in range(60 if quick else 1000):
        d = bytearray(data[:rnd.randrange(64, len(data))])

        for _ in range(rnd.choice((1, 1, 2, 5, 30))):
            p = rnd.randrange(len(d))
            kind = rnd.randrange(4)

            if kind == 0:
                d[p] ^= 1 << rnd.randrange(8)
            elif kind == 1:
                d[p] = rnd.choice((0x2D, 0x2E, 0x2F, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x3B, 0x3F, 0x07, 0x03))
            elif kind == 2:
                del d[p:p + rnd.randrange(1, 6)]
            else:
                d[p:p] = bytes(rnd.choice((0x2D, 0x2E, 0x2F, 0x30, 0x34, 0x38, 0xFF, 0x7F, rnd.randrange(256))) for _ in range(rnd.randrange(1, 6)))

        yield ('damaged speculative trace %d' % n, bytes(d), None, {'spec': rnd.choice((1, 4, 32)), 'survive': True})

    # Every way of saying these things has to have been used. Between all of the copies of this, if there are several.
    if SHARD[1] > 1:
        print('FORMS %s' % ' '.join(sorted(seen)))
    elif SPEC_FORMS - seen:
        yield ('packet forms never generated: %s' % ', '.join(sorted(SPEC_FORMS - seen)), Mine(), [('S',)], {})


def suite_fuzz(runner, elf, tokens, quick):
    """Damaged trace. All that is asked is that orbmortem terminates normally."""
    rnd = random.Random(7)
    data, _, _ = etm4enc.encode(elf, tokens[:3000], etm4enc.Config(sync=20, ts=6, noise=9))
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

    cases += [b'', b'\x00', bytes(5000), bytes([0xFF] * 5000), etm4enc.ASYNC, etm4enc.ASYNC * 50]

    def one(i, d):
        got, rc = runner.decode(d, 'f%d' % i)
        return None if rc == 0 else 'fuzz case %d: orbmortem failed (%s)' % (i, rc)

    cases = [d for i, d in enumerate(cases) if i % SHARD[1] == SHARD[0]][::runner.every]
    futures = [runner.pool.submit(one, i, d) for i, d in enumerate(cases)]
    failures = 0

    for f in futures:
        e = f.result()
        runner.runs += 1

        if e:
            failures += 1

            if failures <= 8:
                print('  FAIL %s' % e)

    print('%-10s: %5d traces, %d failures' % ('fuzz', len(cases), failures))
    runner.failures += failures


def processors():
    """How many processors there are for us to use, which is not always how many the machine has"""
    try:
        return len(os.sched_getaffinity(0))
    except AttributeError:
        return os.cpu_count() or 4


def share_out(args):
    """Run a copy of this for each processor, each doing its own part of the work, and put what they say together"""
    n = args.jobs
    cmd = [sys.executable, os.path.abspath(__file__)] + sys.argv[1:]
    procs = [subprocess.Popen(cmd + ['--shard', '%d/%d' % (k, n), '--jobs', '2'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
             for k in range(n)]
    suites = args.suite.split(',')
    traces = dict.fromkeys(suites, 0)
    failures = dict.fromkeys(suites, 0)
    detail = {s: [] for s in suites}
    forms = set()
    broken = 0
    pending = []

    for k, p in enumerate(procs):
        out = p.communicate()[0]

        for line in out.splitlines():
            m = re.match(r'^(\w+) *: *(\d+) traces, (\d+) failures$', line)

            if m and m.group(1) in traces:
                traces[m.group(1)] += int(m.group(2))
                failures[m.group(1)] += int(m.group(3))
                detail[m.group(1)] += pending
                pending = []
            elif line.startswith('  FAIL '):
                pending.append(line)
            elif line.startswith('FORMS'):
                forms.update(line.split()[1:])
            elif not (line.startswith('  ...and ') or re.match(r'^\d+ traces decoded', line)):
                print(line)

        if p.returncode not in (0, 1):
            print('  FAIL part %d of %d of the work did not finish (exit code %s)' % (k + 1, n, p.returncode))
            broken += 1

    if 'spec' in suites and SPEC_FORMS - forms:
        detail['spec'].append('  FAIL packet forms never generated: %s' % ', '.join(sorted(SPEC_FORMS - forms)))
        failures['spec'] += 1

    for s in suites:
        for line in detail[s][:args.show]:
            print(line)

        if failures[s] > args.show:
            print('  ...and %d more' % (failures[s] - args.show))

        print('%-10s: %5d traces, %d failures' % (s, traces[s], failures[s]))

    total = sum(failures.values()) + broken
    print('%d traces decoded, %d failures' % (sum(traces.values()), total))
    return 1 if total else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--orbmortem', required=True)
    ap.add_argument('--elf', required=True)
    ap.add_argument('--truth', required=True)
    ap.add_argument('--suite', default=','.join(SUITES))
    ap.add_argument('--quick', action='store_true', help='Sample each sweep rather than doing all of it')
    ap.add_argument('--wfx-branch', action='store_true', help='WFI and WFE are traced as branches (TRCIDR2.WFXMODE)')
    ap.add_argument('--reference', action='store_true',
                    help='What is being run is the reference decoder (tools/ocsdflow.c), to check the traces rather than orbmortem')
    ap.add_argument('--every', type=int, default=1, help='Only decode one trace in this many (for builds that are very slow)')
    ap.add_argument('--show', type=int, default=8, help='Number of failures to give the detail of, for each suite')
    ap.add_argument('--timeout', type=int, default=60, help='Seconds to allow each decode (a sanitizer build needs a lot more)')
    ap.add_argument('--jobs', type=int, default=processors(), help='Number of processors to use')
    ap.add_argument('--shard', help=argparse.SUPPRESS)
    args = ap.parse_args()

    if args.shard:
        global SHARD
        SHARD = tuple(int(x) for x in args.shard.split('/'))
    elif args.jobs > 1:
        return share_out(args)

    ref.WFX_IS_BRANCH = args.wfx_branch
    etm4enc.MISPREDICT_AFTER_COMMIT = not args.reference
    etm4enc.IGNORE_PACKETS = not args.reference
    elf = Elf(args.elf)
    tokens = check_exact.parse_truth(args.truth)

    # Code that is run from somewhere the image has nothing cannot be encoded, or followed. Leave it to the
    # tests that use real hardware and stop when it is reached.
    for i, t in enumerate(tokens):
        if t[0] == 'I' and elf.halfword(t[1]) is None:
            tokens = tokens[:i]
            break

    with tempfile.TemporaryDirectory(prefix='orbmortem-synth-') as tmp:
        runner = Runner(args.orbmortem, args.elf, tmp, args.jobs, ['-W'] if args.wfx_branch else [], args.timeout, args.reference)

        runner.show = args.show
        runner.every = args.every

        for s in args.suite.split(','):
            if s == 'fuzz':
                suite_fuzz(runner, elf, tokens, args.quick)
            else:
                runner.run(s, globals()['suite_' + s](elf, tokens, args.quick))

    print('%d traces decoded, %d failures' % (runner.runs, runner.failures))
    return 1 if runner.failures else 0


if __name__ == '__main__':
    sys.exit(main())
