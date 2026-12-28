#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
ETMv3 instruction trace generator.

Turns a record of what a program did (a 'truth' file, see armsim.py) into the ETMv3 trace stream that a trace
macrocell watching it could have produced, together with the exact list of things an analyser should be able
to recover from that stream. It is a model of the macrocell side of ARM IHI0014Q chapter 7, for an ARMv7-M
processor in Thumb state, written from the specification and from what a real Cortex-M4 ETM (ETMv3.5) is seen
to output. It is independent of the decoder that it is used to test.

The choices that the architecture leaves to the macrocell are adjustable; how atoms are packed into P-headers,
how far branch addresses are compressed and in which of the two encodings, whether every branch has its
destination output, how exceptions are reported and whether they cancel the instruction before them, how often
it resynchronises and in what form. The same program flow can therefore be presented in a great many ways.

Pure python, no dependencies.
"""

import random

import thumb_ref as ref
from check_exact import AnyReturn

TAILCHAIN = 0xFFFFFFFE

# I-sync reason codes (Table 7-21)
PERIODIC, TRACE_ON, OVERFLOW, DEBUG_EXIT = 0, 1, 2, 3


class Config:
    def __init__(self, **kw):
        self.alt = True             # Alternative branch packet encoding (ETMIDR bit 20)
        self.bb = False             # Output the destination of every branch, not only the indirect ones (ETMCR bit 8)
        self.atoms = 'greedy'       # greedy, single, pairs, random; how P-headers are filled
        self.addr = 'auto'          # auto (as few address bytes as will do), full, extra (one more than needed)
        self.exc_long = False       # Always send the second exception information byte
        self.sync = 0               # Resynchronise every this many instructions (0 for never)
        self.sync_async = True      # ...with an A-sync as well as an I-sync
        self.async_zeros = 0        # Number of zeros in an A-sync; five or more are allowed, and 0 here is some of each
        self.lsip = 0.0             # Chance that a resynchronisation is done as Load/Store in Progress
        self.ts = 0                 # Timestamp packet every this many instructions (0 for never)
        self.noise = 0              # Trigger or ignore packet every this many instructions (0 for never)
        self.cancel = 0.0           # Chance that an exception is traced as cancelling the instruction that it is taken at
        self.cancel_return = 0.0    # Chance that an exception straight after a return from one is traced as cancelling it
        self.after_indirect = 'none'  # none, address; if the destination of an indirect branch is output when an
                                      # exception is taken before anything there is executed (hardware does not)
        self.reason = TRACE_ON      # What the first I-sync says the reason for it is
        self.seed = 1

        for k, v in kw.items():
            if not hasattr(self, k):
                raise ValueError('Unknown option %s' % k)
            setattr(self, k, v)

    def __str__(self):
        d = Config()
        return ' '.join('%s=%s' % (k, v) for k, v in sorted(vars(self).items()) if getattr(d, k) != v) or 'default'


def exception_code(n):
    """Exception[8:0] of a branch packet for ARMv7-M exception number n (Table 7-11)"""
    if 17 <= n <= 23:
        return n - 16

    if n >= 24:
        return n

    return {16: 0x08, 6: 0x09, 2: 0x0A, 11: 0x0B, 12: 0x0C, 4: 0x0D, 14: 0x0E, 15: 0x0F, 1: 0x11, 3: 0x13, 5: 0x15}[n]


class Encoder:
    def __init__(self, elf, cfg):
        self.elf = elf
        self.cfg = cfg
        self.rnd = random.Random(cfg.seed)
        self.out = bytearray()
        self.expected = []
        self.atoms = []
        self.last = 0               # Address most recently output, which the next is compressed against
        self.syncs = []             # (latest byte offset that a buffer can begin at and still catch it, index into expected)
        self.packets = []           # (byte offset, number of expected elements that are complete by then)
        self.forms = set()          # What has been made use of, for checking that everything has been
        self.tsval = 0x123456
        self._class_cache = {}

    # ---- Packets -------------------------------------------------------------------------------
    def _done(self):
        self.packets.append((len(self.out), len(self.expected)))

    def _flush(self):
        """Pack the atoms that are waiting into P-headers (Table 7-2)"""
        a = self.atoms
        self.atoms = []
        i = 0

        while i < len(a):
            how = self.cfg.atoms

            if how == 'random':
                how = self.rnd.choice(('greedy', 'single', 'pairs', 'short'))

            if how == 'pairs' and i + 1 < len(a):
                # Format 2; two atoms, bit 3 for the first and bit 2 for the second, set for N
                self.out.append(0x82 | ((0 if a[i] else 1) << 3) | ((0 if a[i + 1] else 1) << 2))
                self.forms.add('phdr-format2')
                i += 2
                continue

            # Format 1; zero to fifteen E, then zero or one N
            most = {'single': 1, 'short': self.rnd.randint(1, 5)}.get(how, 15)
            e = 0

            while i < len(a) and a[i] and e < most:
                e += 1
                i += 1

            n = 0

            if i < len(a) and not a[i] and (how != 'single' or e == 0):
                n = 1
                i += 1

            self.out.append(0x80 | (n << 6) | (e << 2))
            self.forms.add('phdr-format1')

        self._done()

    def _address_bytes(self, addr, exception=None, cancel=False):
        """Branch packet for a Thumb state address (Figures 7-4, 7-13 to 7-18 and 7-19 to 7-29)"""
        v = addr >> 1
        diff = (addr ^ self.last) >> 1
        alt = self.cfg.alt
        need = 5

        for n in (1, 2, 3, 4):
            bits = 6 + 7 * (n - 1) - (1 if alt and n > 1 else 0)

            if diff >> bits == 0:
                need = n
                break

        if self.cfg.addr == 'full':
            need = 5
        elif self.cfg.addr == 'extra':
            need = min(5, need + 1)

        if exception is not None:
            # There has to be somewhere to say that exception information follows; any byte but the first in the
            # alternative encoding, only the fifth in the original one
            need = max(need, 2) if alt else 5

        out = bytearray()

        for k in range(need):
            last = k == need - 1

            if k == 0:
                out.append((0 if last else 0x80) | ((v & 0x3F) << 1) | 1)
                v >>= 6
            elif k == 4:
                out.append((0x40 if exception is not None else 0) | 0x10 | (v & 0x0F))
            elif not last:
                out.append(0x80 | (v & 0x7F))
                v >>= 7
            elif alt:
                out.append((0x40 if exception is not None else 0) | (v & 0x3F))
            else:
                out.append(v & 0x7F)

        self.forms.add('branch-%d-bytes' % need)

        if exception is not None:
            long = exception > 0x0F or self.cfg.exc_long
            out.append((0x80 if long else 0) | (0x20 if cancel else 0) | ((exception & 0x0F) << 1))

            if long:
                out.append((exception >> 4) & 0x1F)
                self.forms.add('exception-2-bytes')
            else:
                self.forms.add('exception-1-byte')

            if cancel:
                self.forms.add('exception-cancel')

        self.last = addr
        return bytes(out)

    def _branch(self, addr, **kw):
        self._flush()
        self.out += self._address_bytes(addr, **kw)

    def _isync(self, addr, reason, lsip_next=None):
        """Figure 7-42, with no context ID, and Figure 7-44"""
        self._flush()
        a = addr | 1
        self.out += bytes([0x08, 0x01 | (reason << 5) | (0x80 if lsip_next is not None else 0),
                           a & 0xFF, (a >> 8) & 0xFF, (a >> 16) & 0xFF, (a >> 24) & 0xFF])
        self.last = addr

        if lsip_next is not None:
            self.out += self._address_bytes(lsip_next)
            self.forms.add('isync-lsip')

        self.forms.add('isync-reason-%d' % reason)

    def _async(self):
        self._flush()
        zeros = self.cfg.async_zeros or self.rnd.randint(5, 9)
        self.out += bytes(zeros) + b'\x80'

        # A buffer that begins anywhere up to here still has five zeros of it left
        self.syncs.append((len(self.out) - 6, len(self.expected)))

    def _extras(self, count):
        cfg = self.cfg

        if cfg.ts and count % cfg.ts == 0:
            self._flush()
            self.tsval += self.rnd.randint(1, 100000)
            v = self.tsval
            b = bytearray([0x42 | (0x04 if self.rnd.random() < 0.1 else 0)])

            # As many bytes as it takes, or more; seven bits in each, and never enough zeros to look like an A-sync
            n = max(1, (v.bit_length() + 6) // 7) + self.rnd.randint(0, 1)

            for k in range(n):
                b.append(((v >> (7 * k)) & 0x7F) | (0x80 if k < n - 1 else 0))

            self.out += b
            self.forms.add('timestamp')

        if cfg.noise and count % cfg.noise == 0:
            self._flush()
            self.out.append(self.rnd.choice((0x0C, 0x66)))
            self.forms.add('trigger-ignore')

    # ---- Program flow --------------------------------------------------------------------------
    def _classify(self, addr):
        c = self._class_cache.get(addr)

        if c is None:
            hw1 = self.elf.halfword(addr)
            hw2 = self.elf.halfword(addr + 2) if ref.is32(hw1) else 0
            c = self._class_cache[addr] = ref.classify(addr, hw1, hw2)

        return c

    def encode(self, tokens, overflow_at=(), gaps=()):
        """
        tokens is what was executed, in the form that check_exact.parse_truth gives. overflow_at and gaps are lists
        of (token index, number of tokens) for trace to be lost, or switched off, over.
        """
        cfg = self.cfg
        holes = {k: (size, OVERFLOW) for k, size in overflow_at}
        holes.update({k: (size, TRACE_ON) for k, size in gaps})
        first = next((i for i, t in enumerate(tokens) if t[0] == 'I'), None)

        if first is None:
            return

        self._async()
        self._isync(tokens[first][1], cfg.reason)
        self.expected.append(('S',))
        self.syncs[0] = (self.syncs[0][0], 1)
        self._done()

        known = True                # The analyser can know where execution has got to
        returned = False            # ...and if not, that is because of a return from exception that went nowhere yet
        cancel_return = False
        count = 0
        i = first

        while i < len(tokens):
            t = tokens[i]
            nxt = tokens[i + 1] if i + 1 < len(tokens) else None

            if i in holes and i > first:
                size, reason = holes[i]
                j = i + size

                while j < len(tokens) and tokens[j][0] != 'I':
                    j += 1

                self._flush()

                if j >= len(tokens):
                    break

                if reason == TRACE_ON and self.rnd.random() < 0.5:
                    self._async()

                self._isync(tokens[j][1], reason)
                self.expected.append(('O',) if reason == OVERFLOW else ('S',))
                self._done()
                known = True
                returned = False
                i = j
                continue

            if t[0] == 'I':
                addr, executed = t[1], t[2]
                size, kind, dest, link = self._classify(addr)
                count += 1
                self._extras(count)

                if cfg.sync and count % cfg.sync == 0 and known:
                    if cfg.sync_async:
                        self._async()

                    if executed and nxt is not None and nxt[0] == 'I' and self.rnd.random() < cfg.lsip:
                        # In the middle of this instruction; it is implied to have executed, and where things go
                        # on from is given along with it
                        self._isync(addr, PERIODIC, lsip_next=nxt[1])
                        self.expected.append(t)
                        self._done()
                        i += 1
                        continue

                    self._isync(addr, PERIODIC)

                self.atoms.append(executed)
                self.expected.append(t)

                if executed and (kind == ref.INDIRECT or (kind == ref.DIRECT and cfg.bb)):
                    # Somewhere that the analyser cannot work out for itself, or is not being asked to
                    if nxt is not None and nxt[0] == 'I':
                        self._branch(nxt[1])
                    elif nxt is not None and nxt[0] == 'R':
                        pass
                    elif nxt is not None and nxt[0] == 'E' and nxt[2] != TAILCHAIN and cfg.after_indirect == 'address':
                        self._branch(nxt[2])
                    elif kind == ref.INDIRECT:
                        known = False
                        returned = False

            elif t[0] == 'R':
                # Between the atom for the instruction that did it, and where it went (Figure 7-38)
                self._flush()
                self.out.append(0x76)
                self.expected.append(t)
                self._done()
                self.forms.add('exception-return')
                cancel_return = False

                if nxt is not None and nxt[0] == 'I':
                    self._branch(nxt[1])
                    known = True
                elif nxt is not None and nxt[0] == 'E' and nxt[2] != TAILCHAIN and cfg.after_indirect == 'address':
                    self._branch(nxt[2])
                    known = True
                else:
                    known = False
                    returned = True
                    cancel_return = nxt is not None and nxt[0] == 'E' and self.rnd.random() < cfg.cancel_return

            elif t[0] == 'E':
                number, ret = t[1], t[2]

                if nxt is None or nxt[0] != 'I':
                    # No telling where the handler is, as none of it was executed
                    break

                cancel = False

                if cancel_return:
                    # The return was not completed. It is that which is cancelled, not the instruction (7.6.1).
                    self.expected.pop()
                    cancel = True
                    self.forms.add('cancel-return')
                elif known and ret != TAILCHAIN and self.elf.halfword(ret) is not None and self.rnd.random() < cfg.cancel:
                    # The instruction that the exception is taken at is traced as if it had been executed, and then
                    # said not to have been
                    self.atoms.append(True)
                    cancel = True
                    self.forms.add('cancel-instruction')

                self._branch(nxt[1], exception=exception_code(number), cancel=cancel)

                if known:
                    self.expected.append(('E', number, ret))
                elif returned:
                    # Straight from the end of one handler to the start of another; there is nothing in the trace to
                    # tell whether or not it went back to what was interrupted in between
                    self.expected.append(('E', number, TAILCHAIN))
                else:
                    self.expected.append(AnyReturn(('E', number, None)))

                self._done()
                known = True
                returned = False
                cancel_return = False

            i += 1

        self._flush()


def encode(elf, tokens, cfg=None, **kw):
    """Returns (trace bytes, expected elements, the encoder)"""
    enc = Encoder(elf, cfg or Config())
    enc.encode(tokens, **kw)
    return bytes(enc.out), enc.expected, enc
