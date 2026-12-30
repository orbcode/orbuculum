#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
Exhaustive check of the instruction classification that orbmortem relies on to follow program flow.

Every 16 bit Thumb encoding, every encoding of the 32 bit instructions that can change flow, and a
large pseudo-random sample of the rest of the 32 bit space are put through the classifier that
orbmortem uses (through the disclass tool) and the result is compared with an independent reference
(thumb_ref.py). Size, branch/call classification and direct branch destinations must all agree.

    test_disasm.py --disclass <path to disclass> [--verbose] [--keep <file>]
"""

import argparse
import os
import random
import struct
import subprocess
import sys
import tempfile

import thumb_ref as ref

BASE = 0x08000000
SLOT = 8
NOP = 0xBF00


def encodings():
    """Yield (hw1, hw2) for everything to be tested. hw2 is None for 16 bit instructions."""
    rnd = random.Random(0x0B5E55ED)

    # Every 16 bit instruction
    for hw in range(0x0000, 0xE800):
        yield (hw, None)

    # Every first halfword of the branch and miscellaneous control group, with second halfwords
    # that cover each form and the sign and extent of the offsets
    hw2s = [0x8000, 0x87FF, 0x8400, 0xA000, 0xA800, 0xAFFF, 0x9000, 0x97FF, 0xB000, 0xB800, 0xBFFF, 0x9801,
            0xD000, 0xD7FF, 0xF000, 0xF800, 0xFFFF, 0xF7FE, 0xD801, 0xE800, 0xC000, 0xE001]
    for hw1 in range(0xF000, 0xF800):
        for hw2 in hw2s:
            yield (hw1, hw2)
        for _ in range(4):
            yield (hw1, 0x8000 | rnd.getrandbits(15))

    # Miscellaneous control in full; barriers, hints, MSR and MRS
    for hw1 in (0xF3AF, 0xF3BF, 0xF3EF, 0xF380, 0xF381, 0xF38E):
        for hw2 in range(0x8000, 0x9000):
            yield (hw1, hw2)

    # Table branches
    for hw1 in range(0xE8D0, 0xE8E0):
        for hw2 in range(0xF000, 0xF020):
            yield (hw1, hw2)

    # Load multiple and POP.W, with and without the PC
    for hw1 in list(range(0xE890, 0xE8C0)) + list(range(0xE910, 0xE940)):
        for hw2 in (0x8000, 0x8001, 0x80F0, 0x9FFF, 0x4000, 0x4001, 0x5FFF, 0x0003, 0x1FFF, 0xC000, 0xA001, 0x0001):
            yield (hw1, hw2)
        for _ in range(64):
            yield (hw1, rnd.getrandbits(16))

    # Word loads, every form, for every target register
    for hw1 in list(range(0xF850, 0xF860)) + list(range(0xF8D0, 0xF8E0)) + [0xF85F, 0xF8DF]:
        for rt in range(16):
            for low in list(range(0x000, 0x040)) + list(range(0x800, 0x1000, 0x10)) + [0x004, 0xB04, 0xFFF, 0xD08, 0x900, 0xF01]:
                yield (hw1, (rt << 12) | low)

    # ...and a sample of everything else
    for _ in range(150000):
        yield (0xE800 + rnd.randrange(0x1800), rnd.getrandbits(16))


def expected(kind, dest, link, addr, size, ret=False):
    if kind == ref.NONE:
        return ('-', 0xFFFFFFFF)
    if kind == ref.DIRECT:
        return ('JCI' if link else 'JI', dest)
    if kind == ref.NEXT:
        return ('JI', addr + size)
    if kind == ref.INDIRECT:
        return (('JC' if link else 'J') + ('T' if ret else ''), 0xFFFFFFFF)
    raise ValueError(kind)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--disclass', required=True)
    ap.add_argument('--verbose', action='store_true')
    ap.add_argument('--max-report', type=int, default=40)
    args = ap.parse_args()

    encs = list(encodings())
    image = bytearray()
    for hw1, hw2 in encs:
        if hw2 is None:
            image += struct.pack('<HHHH', hw1, NOP, NOP, NOP)
        else:
            image += struct.pack('<HHHH', hw1, hw2, NOP, NOP)

    # The final slot is cut down to a lone 16 bit instruction, so there is nothing after it to read
    encs.append((0x4770, None))
    image += struct.pack('<H', 0x4770)

    with tempfile.NamedTemporaryFile(suffix='.bin', delete=False) as f:
        f.write(image)
        name = f.name

    try:
        out = subprocess.run([args.disclass, 'raw', name, hex(BASE), str(SLOT)], capture_output=True, text=True)
    finally:
        os.unlink(name)

    if out.returncode:
        print('disclass failed (%d): %s' % (out.returncode, out.stderr[-2000:]))
        return 1

    lines = out.stdout.splitlines()
    if len(lines) != len(encs):
        print('Expected %d results, got %d' % (len(encs), len(lines)))
        return 1

    errors = 0
    counts = {}
    undecoded = 0
    returns = 0

    for i, ((hw1, hw2), line) in enumerate(zip(encs, lines)):
        addr = BASE + i * SLOT
        f = line.split(None, 4)
        gaddr, gsize, gflags, gdest = int(f[0], 16), int(f[1]), f[2], int(f[3], 16)
        text = f[4] if len(f) > 4 else ''
        size, kind, dest, link = ref.classify(addr, hw1, hw2 or 0)
        counts[kind] = counts.get(kind, 0) + 1
        problem = None

        if gaddr != addr:
            problem = 'address %08x' % gaddr
        elif gsize != size:
            problem = 'size %d, expected %d' % (gsize, size)
        elif kind == ref.SKIP:
            pass
        elif kind is None:
            # No specific view from the reference, other than that it is not one of the branches
            if gflags != '-':
                problem = 'flags %s, expected none' % gflags
        else:
            ret = kind == ref.INDIRECT and ref.is_return(hw1, hw2 or 0)
            returns += ret
            eflags, edest = expected(kind, dest, link, addr, size, ret)
            if gflags != eflags:
                problem = 'flags %s, expected %s (%s)' % (gflags, eflags, kind)
            elif gdest != edest:
                problem = 'destination %08x, expected %08x' % (gdest, edest)

        if '<undecoded>' in text and kind not in (ref.SKIP, None):
            undecoded += 1

        if problem:
            errors += 1
            if errors <= args.max_report:
                enc = '%04x' % hw1 if hw2 is None else '%04x %04x' % (hw1, hw2)
                print('FAIL %s: %s    [%s]' % (enc, problem, text.strip()))
        elif args.verbose:
            print('ok   %s' % line)

    print('%d encodings checked (%s), %d of them returns, %d valid encodings not disassembled, %d errors' % (
        len(encs), ', '.join('%s %d' % (k, v) for k, v in sorted(counts.items(), key=lambda x: str(x[0]))), returns, undecoded, errors))
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
