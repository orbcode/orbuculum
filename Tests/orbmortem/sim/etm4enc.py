#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
ETMv4 instruction trace generator.

Turns a record of what a program did (a 'truth' file, see armsim.py) into the ETMv4 trace stream
that a trace unit watching it could have produced, together with the exact list of things an
analyser should be able to recover from that stream. It is a model of the trace unit side of
ARM IHI0064H, written from the specification and from what a real Cortex-M7 ETM is seen to
output, and it is independent of the decoder it is used to test.

Because it is a model, the choices that the architecture leaves to the trace unit are all
adjustable; how atoms are packed, which address packet forms are used, whether the return stack
and branch broadcast are on, how exceptions are reported, how often it resynchronises. The same
program flow can therefore be presented to the decoder in a great many different ways.

Pure python, no dependencies.
"""

import random

import thumb_ref as ref
from check_exact import exception_to_etm

ASYNC = bytes([0] * 11 + [0x80])


class Config:
    def __init__(self, **kw):
        self.bb = False             # Branch broadcast
        self.rs = True              # Return stack
        self.rs_depth = 3
        self.atoms = 'greedy'       # greedy, single, random, pairs
        self.addr = 'auto'          # auto (shortest), long, noexact
        self.exc = 'auto'           # auto, combined; how an exception at a branch target is reported
        self.exc_short = False      # Use the single byte exception information form where it fits
        self.sync = 0               # Resynchronise every this many branches (0 for never)
        self.ts = 0                 # Timestamp packet every this many branches (0 for never)
        self.noise = 0              # Event/ignore packet every this many branches (0 for never)
        self.context = True         # Context packets on mode changes, as hardware does
        self.trace_on = True        # Begin with a Trace On packet
        self.max_atoms = 24         # Most atoms held back before a packet is made
        self.seed = 1
        # Speculation. None of what follows does anything unless spec_depth is set.
        self.spec_depth = 0         # Maximum speculation depth (TRCIDR8.MAXSPEC)
        self.commit = 'implicit'    # implicit (only when the depth is exceeded), eager (after every branch), random
        self.wrong = 0.0            # Chance that a conditional branch is predicted wrongly and execution carries on down
                                    # the wrong path for a while, to be cancelled and the branch corrected
        self.flip = 0.0             # Chance that a conditional branch is traced wrongly and corrected, nothing more
        self.late = 0.0             # Chance that such a branch has already been committed by the time it is corrected
        self.exc_cancel = 0.0       # Chance that execution has run on past the point that an exception is taken from
        self.wrong_addr = 0.0       # Chance that the target of an indirect branch is traced wrongly, then corrected
        self.cancel = 'auto'        # Cancel packet forms; auto (any that fit), f1
        self.final = 'commit'       # commit (everything is committed by the end), leave
        for k, v in kw.items():
            if not hasattr(self, k):
                raise ValueError('Unknown option %s' % k)
            setattr(self, k, v)

    def __str__(self):
        d = Config()
        diff = ['%s=%s' % (k, v) for k, v in sorted(self.__dict__.items()) if getattr(d, k) != v]
        return ' '.join(diff) or 'defaults'


# A trace unit is allowed to commit a branch and then say that it was traced with the wrong outcome ("A P0 element for
# a branch instruction might be mispredicted after it has been committed", IHI0064H.a 5.2.18). The reference decoder
# only corrects one that is still uncommitted, so this is here to be switched off when it is the one being run.
MISPREDICT_AFTER_COMMIT = True

# The Ignore packet has always been part of ETMv4, but the reference decoder only takes it from a v4.3 source
IGNORE_PACKETS = True


class Encoder:
    def __init__(self, elf, cfg):
        self.elf = elf
        self.cfg = cfg
        self.rnd = random.Random(cfg.seed)
        self.out = bytearray()
        self.atoms = []             # Pending atoms, True for E
        self.atom_toks = []         # For each of them, the instructions that it accounts for
        self.uncommitted = []       # Where in expected each uncommitted P0 element starts, oldest first
        self.cancels = 0            # P0 elements cancelled, for coverage reporting
        self.regs = [0, 0, 0]       # Address history, as the analyser will have it
        self.rs = []
        self.branches = 0
        self.syncs = []             # (byte offset of the start of a sync sequence, index of the next token)
        self.packets = []           # Byte offset of the end of every packet, the tokens known by then, and how many are certain
        self.known = 0              # Number of tokens the analyser can know about so far
        self.expected = []
        self._class_cache = {}
        self.pending_plain = []     # Instructions executed since the last branch
        self.formats = set()        # Packet forms used, for coverage reporting

    # ------------------------------------------------------------------------------------------
    # Packets
    def _packet(self, data):
        self.out += bytes(data)

    def _mark(self):
        """Note how much the analyser can know once it has everything output so far"""
        self.packets.append((len(self.out), len(self.expected), self.uncommitted[0] if self.uncommitted else len(self.expected)))

    def _p0(self, mark):
        """A P0 element has been generated, the instructions for which start at mark in expected"""
        if self.cfg.spec_depth:
            self.uncommitted.append(mark)
            if len(self.uncommitted) > self.cfg.spec_depth:
                self.uncommitted.pop(0)     # Implied commit of the oldest

    def _commit_atoms(self, hold=0):
        """
        Send the pending atoms; the instructions they cover are then known to the analyser. The last hold
        of them are not sent, as the caller is about to send them in a packet of its own.
        """
        a = self.atoms[:len(self.atoms) - hold]
        while a:
            n = self._atom_packet(a)
            del a[:n]
        for toks in self.atom_toks:
            self._p0(len(self.expected))
            self.expected.extend(toks)
        self.atoms = []
        self.atom_toks = []
        self._mark()

    def _atom(self, taken, toks):
        self.atoms.append(taken)
        self.atom_toks.append(toks)

    @staticmethod
    def _leb(v):
        b = []
        while True:
            b.append((v & 0x7F) | (0x80 if v > 0x7F else 0))
            v >>= 7
            if not v:
                return b

    def _commit(self, n):
        """Explicit commit of the oldest n uncommitted P0 elements"""
        self._commit_atoms()
        n = min(n, len(self.uncommitted))
        if n:
            self._packet([0x2D] + self._leb(n))
            self.formats.add('commit')
            del self.uncommitted[:n]

    def _tail(self, most):
        """How many of the pending atoms could go in the atom field of a cancel or mispredict packet; 0, 1 or 2"""
        a = self.atoms
        opts = [0]
        if a and most >= 1:
            opts.append(1)                  # One E or one N
        if len(a) >= 2 and a[-1] and a[-2] and most >= 2:
            opts.append(2)                  # Two E
        return self.rnd.choice(opts)

    def _cancel(self, k, mispredict):
        """Cancel the youngest k P0 elements, the pending atoms among them, and perhaps correct the atom before them"""
        forms = ['f1']
        if self.cfg.cancel == 'auto' and mispredict:
            if k == 1:
                forms.append('f2')
            if 2 <= k <= 5:
                forms.append('f3')
        form = self.rnd.choice(forms)
        if form == 'f2':
            n = self._tail(2)
            code = 0 if not n else (2 if n == 2 else (1 if self.atoms[-1] else 3))
            self._commit_atoms(hold=n)
            self._packet([0x34 | code])
        elif form == 'f3':
            n = 1 if (self.atoms and self.atoms[-1] and self.rnd.random() < 0.5) else 0
            self._commit_atoms(hold=n)
            self._packet([0x38 | ((k - 2) << 1) | n])
        else:
            self._commit_atoms()
            self._packet([0x2E | (1 if mispredict else 0)] + self._leb(k))
        self.formats.add('cancel-' + form)
        assert k <= len(self.uncommitted), (k, self.uncommitted)
        del self.uncommitted[len(self.uncommitted) - k:]
        self.cancels += k
        self.rs = []                        # A trace unit may flush its return stack whenever it likes; this one does so here
        self._mark()

    def _mispredict(self):
        """Correct the most recent atom, which may still be pending"""
        n = self._tail(2) if self.cfg.cancel == 'auto' else 0
        code = 0 if not n else (2 if n == 2 else (1 if self.atoms[-1] else 3))
        self._commit_atoms(hold=n)
        self._packet([0x30 | code])
        self.formats.add('mispredict')
        self.rs = []
        self._mark()

    def _is_cond(self, addr):
        """A direct branch whose own condition decides which way it goes"""
        hw1 = self.elf.halfword(addr)
        if hw1 is None:
            return False
        if (hw1 & 0xF000) == 0xD000:
            return (hw1 >> 8) & 0xF < 14
        if (hw1 & 0xF500) == 0xB100:
            return True                     # CBZ, CBNZ
        if (hw1 & 0xF800) == 0xF000:
            hw2 = self.elf.halfword(addr + 2)
            return hw2 is not None and (hw2 & 0xD000) == 0x8000 and ((hw1 >> 6) & 0xF) < 14
        return False

    def _wrong_path(self, start, most):
        """
        What a PE that ran on from start, where it had no business being, would be traced as doing; a list of
        (taken, where to) for each instruction that makes a P0 element. It stops short of anything that the
        destination of cannot be worked out, and of the edge of the image.
        """
        out = []
        a = start
        for _ in range(400):
            if len(out) >= most or self.elf.halfword(a) is None:
                break
            size, kind, dest, link = self._classify(a)
            if kind == ref.NONE or (kind == ref.NEXT and not ref.WFX_IS_BRANCH and self._is_wfx(a)):
                a += size
            elif kind == ref.DIRECT:
                taken = (not self._is_cond(a)) or self.rnd.random() < 0.5
                out.append((taken, dest if taken else None))
                a = dest if taken else a + size
            elif kind == ref.NEXT:
                out.append((True, a + size))
                a += size
            else:
                break
        return out

    def _run_wrong_path(self, path):
        for taken, dest in path:
            self._atom(taken, [])
            if taken and self.cfg.bb:
                self._commit_atoms()
                self._address(dest)

    def _atom_packet(self, a):
        """Emit one atom packet for some of the atoms at the front of a, return how many it took"""
        mode = self.cfg.atoms
        options = []

        # Format 6; three or more E, then a final E or N
        run = 0
        while run < len(a) and a[run] and run < 23:
            run += 1
        if run >= 3:
            if run < len(a) and not a[run]:
                options.append((run + 1, [0xC0 | 0x20 | (run - 3)]))
            if run >= 4:
                options.append((run, [0xC0 | (run - 4)]))

        # Format 5
        f5 = {(False, True, True, True, True): 0xF5, (False,) * 5: 0xD5,
              (False, True, False, True, False): 0xD6, (True, False, True, False, True): 0xD7}
        if tuple(a[:5]) in f5:
            options.append((5, [f5[tuple(a[:5])]]))

        # Format 4
        f4 = {(False, True, True, True): 0xDC, (False,) * 4: 0xDD,
              (False, True, False, True): 0xDE, (True, False, True, False): 0xDF}
        if tuple(a[:4]) in f4:
            options.append((4, [f4[tuple(a[:4])]]))

        if len(a) >= 3:
            options.append((3, [0xF8 | a[0] | (a[1] << 1) | (a[2] << 2)]))
        if len(a) >= 2:
            options.append((2, [0xD8 | a[0] | (a[1] << 1)]))
        options.append((1, [0xF6 | a[0]]))

        if mode == 'single':
            pick = options[-1]
        elif mode == 'pairs':
            pick = options[-2] if len(a) >= 2 else options[-1]
        elif mode == 'random':
            pick = self.rnd.choice(options)
        else:
            pick = max(options, key=lambda o: o[0])

        self.formats.add(pick[1][0] if pick[0] < 4 or pick[1][0] in (0xF5, 0xD5, 0xD6, 0xD7, 0xDC, 0xDD, 0xDE, 0xDF) else 'F6')
        self._packet(pick[1])
        return pick[0]

    def _address_bytes(self, addr, with_context=False, context=0):
        """Address packet for a Thumb (IS1) address"""
        mode = self.cfg.addr
        long = [addr >> 1 & 0x7F, addr >> 8 & 0xFF, addr >> 16 & 0xFF, addr >> 24 & 0xFF]
        r0 = self.regs[0]

        if with_context:
            b = [0x83] + long + [context]
        elif mode == 'long':
            b = [0x9B] + long
        elif mode == 'auto' and addr in self.regs and self.rnd.random() < 0.9:
            b = [0x90 + self.regs.index(addr)]
        elif (addr >> 8) == (r0 >> 8):
            b = [0x96, addr >> 1 & 0x7F]
        elif (addr >> 16) == (r0 >> 16):
            b = [0x96, 0x80 | (addr >> 1 & 0x7F), addr >> 8 & 0xFF]
        else:
            b = [0x9B] + long

        self.formats.add(b[0])
        self.regs = [addr, self.regs[0], self.regs[1]]
        return b

    def _address(self, addr, **kw):
        self._packet(self._address_bytes(addr, **kw))

    def _context(self, handler):
        if self.cfg.context:
            self._packet([0x81, 0x03 if handler else 0x00])

    def _sync(self, addr, index, trace_on=False):
        """Synchronisation sequence; the analyser can start from here knowing nothing"""
        self._commit_atoms()
        self.syncs.append((len(self.out), index, len(self.expected)))
        self._packet(ASYNC)
        # Trace Info, as a Cortex-M7 ETM sends it. The last byte is how many P0 elements are yet to be resolved.
        self._packet([0x01, 0x05, 0x00, len(self.uncommitted)])
        self.regs = [0, 0, 0]
        self.rs = []
        if trace_on:
            self._packet([0x04])
            self.expected.append(('S',))
        self._address(addr, with_context=True)
        self._mark()

    def _extras(self):
        c = self.cfg
        self.branches += 1
        if c.ts and self.branches % c.ts == 0:
            self._commit_atoms()
            v = self.branches * 37
            b = []
            while True:
                b.append((v & 0x7F) | (0x80 if v > 0x7F else 0))
                v >>= 7
                if not v:
                    break
            self._packet([0x02] + b)
        if c.noise and self.branches % c.noise == 0:
            self._commit_atoms()
            ignore = self.rnd.random() < 0.5
            self._packet([0x70] if ignore and IGNORE_PACKETS else [0x70 | self.rnd.choice((1, 2, 4, 8))])

    # ------------------------------------------------------------------------------------------
    def _classify(self, addr):
        c = self._class_cache.get(addr)
        if c is None:
            hw1 = self.elf.halfword(addr)
            hw2 = self.elf.halfword(addr + 2) if ref.is32(hw1) else 0
            c = self._class_cache[addr] = ref.classify(addr, hw1, hw2)
        return c

    def _next_address(self, tokens, i):
        """Where execution went after token i"""
        for j in range(i + 1, len(tokens)):
            t = tokens[j]
            if t[0] == 'I':
                return t[1]
            if t[0] == 'E' and t[2] != 0xFFFFFFFE:
                return t[2]
            if t[0] in ('O', 'S'):
                return None
        return None

    def encode(self, tokens, overflow_at=(), gaps=()):
        """
        Encode tokens (as from check_exact.parse_truth). overflow_at is a set of (index, count); at each,
        the trace unit overflows and count tokens go untraced. gaps is a set of (index, count); at each,
        tracing is switched off for count tokens. Both resume at the next instruction after that.
        """
        cfg = self.cfg
        handler_depth = 0
        skip_until = -1
        events = {}
        for i, n in overflow_at:
            events[i] = ('O', n)
        for i, n in gaps:
            events[i] = ('G', n)

        first = next(i for i, t in enumerate(tokens) if t[0] == 'I')
        self._sync(tokens[first][1], first, trace_on=cfg.trace_on)
        after_branch = False        # Nothing has executed since the last taken branch or exception entry
        need_address = None
        i = first - 1

        while i + 1 < len(tokens):
            i += 1
            t = tokens[i]

            if i in events and t[0] == 'I':
                kind, count = events[i]
                self._commit_atoms()
                self.pending_plain = []
                # Resume at the next instruction after the hole
                j = i + count
                while j < len(tokens) and tokens[j][0] != 'I':
                    j += 1
                if j >= len(tokens):
                    break
                if kind == 'O':
                    self._unresolved()
                    self._packet([0x00, 0x05])
                    self.expected.append(('O',))
                    self._sync(tokens[j][1], j, trace_on=True)
                else:
                    self.rs = []
                    self._packet([0x04])
                    self.expected.append(('S',))
                    self._address(tokens[j][1], with_context=True)
                    self._mark()
                after_branch = False
                i = j - 1
                continue

            if t[0] == 'I':
                addr = t[1]
                size, kind, dest, link = self._classify(addr)
                if kind in (ref.NONE, None, ref.SKIP) or (kind == ref.NEXT and not ref.WFX_IS_BRANCH and self._is_wfx(addr)):
                    self.pending_plain.append(t)
                    after_branch = False
                    continue

                # A branch; everything up to here becomes known when its atom is delivered
                self.pending_plain.append(t)
                taken = t[2]
                is_return = (i + 1 < len(tokens) and tokens[i + 1][0] == 'R')
                wrong = None
                if cfg.spec_depth and kind == ref.DIRECT and not link and not is_return and self._is_cond(addr):
                    r = self.rnd.random()
                    wrong = 'path' if r < cfg.wrong else ('flip' if r < cfg.wrong + cfg.flip else None)
                if wrong:
                    # Traced with the wrong outcome, to be corrected
                    self._atom(not taken, self.pending_plain)
                    if not taken and cfg.bb:
                        self._commit_atoms()
                        self._address(dest)
                    if self.rnd.random() < cfg.late and MISPREDICT_AFTER_COMMIT:
                        self._commit(len(self.uncommitted) + len(self.atoms))
                    path = []
                    if wrong == 'path':
                        # If this fills the speculation depth then the branch itself gets committed, wrong as it is
                        path = self._wrong_path(addr + size if taken else dest,
                                                min(cfg.spec_depth - (0 if MISPREDICT_AFTER_COMMIT else 1), self.rnd.choice((1, 1, 2, 3, 5, 9))))
                        self._run_wrong_path(path)
                    if path:
                        self._cancel(len(path), True)
                    else:
                        self._mispredict()
                else:
                    self._atom(taken, self.pending_plain)
                self.pending_plain = []
                after_branch = taken

                if taken:
                    if link and cfg.rs and not cfg.bb:
                        self.rs.append(addr + size)
                        if len(self.rs) > cfg.rs_depth:
                            self.rs.pop(0)

                    target = self._next_address(tokens, i)

                    if is_return:
                        pass                                        # Dealt with at the R token
                    elif kind == ref.INDIRECT:
                        if cfg.rs and not cfg.bb and self.rs and self.rs[-1] == target:
                            # Return stack match. No address element may be given for this, in any form.
                            self.rs.pop()
                            after_branch = False
                        elif target is not None:
                            if cfg.exc == 'combined' and tokens[i + 1][0] == 'E':
                                need_address = target               # Goes out as part of the exception packet
                            else:
                                self._commit_atoms()
                                if cfg.spec_depth and self.rnd.random() < cfg.wrong_addr:
                                    # Predicted to go somewhere that it did not. The address that is right follows.
                                    guess = self.rnd.choice(tokens)
                                    self._address(guess[1] if guess[0] == 'I' else addr)
                                    self.formats.add('wrong-address')
                                self._address(target)
                                self._mark()
                    elif cfg.bb and target is not None:
                        if cfg.exc == 'combined' and tokens[i + 1][0] == 'E':
                            need_address = target
                        else:
                            self._commit_atoms()
                            self._address(target)
                            self._mark()

                if len(self.atoms) >= cfg.max_atoms:
                    self._commit_atoms()

                if cfg.spec_depth and (cfg.commit == 'eager' or (cfg.commit == 'random' and self.rnd.random() < 0.3)):
                    n = len(self.uncommitted) + len(self.atoms)
                    self._commit(n if cfg.commit == 'eager' else self.rnd.randint(1, max(1, n)))

                self._extras()

                if cfg.sync and self.branches % cfg.sync == 0 and not is_return and need_address is None:
                    nxt = self._next_address(tokens, i)
                    if nxt is not None and tokens[i + 1][0] == 'I':
                        self._commit_atoms()
                        self._sync(nxt, i + 1)

            elif t[0] == 'R':
                # Exception return; the atom for the returning instruction, the return packet, and then where
                # it went to, unless another exception is chained straight on.
                self._commit_atoms()
                self._packet([0x07])
                self._p0(len(self.expected))                        # For M profile, this is one
                self.expected.append(t)
                handler_depth = max(0, handler_depth - 1)
                nxt = tokens[i + 1] if i + 1 < len(tokens) else None
                if nxt and nxt[0] == 'I':
                    self._address(nxt[1])
                    self._context(handler_depth > 0)
                elif nxt and nxt[0] == 'E' and nxt[2] != 0xFFFFFFFE:
                    # Back to somewhere that is immediately interrupted again
                    self._address(nxt[2])
                    self._context(handler_depth > 0)
                self._mark()
                after_branch = True

            elif t[0] == 'E':
                # Instructions since the last branch are implied by the return address in the packet
                if (cfg.spec_depth and self.rnd.random() < cfg.exc_cancel and t[2] != 0xFFFFFFFE and need_address is None
                        and not (after_branch and cfg.exc == 'combined')):
                    # Execution had run on past where the exception was taken from, and that has to be undone first
                    path = self._wrong_path(t[2], min(cfg.spec_depth, self.rnd.choice((1, 1, 2, 4))))
                    if path:
                        self._run_wrong_path(path)
                        self._cancel(len(path), False)
                self._commit_atoms()
                etype = exception_to_etm(t[1])
                tail = (t[2] == 0xFFFFFFFE)
                combined = tail or need_address is not None or (after_branch and cfg.exc == 'combined')
                need_address = None
                ee = 2 if combined else 1
                info0 = ((etype & 0x1F) << 1) | (ee & 1) | ((ee >> 1) << 6)
                if cfg.exc_short and etype < 32:
                    info = [info0]
                else:
                    info = [info0 | 0x80, (etype >> 5) & 0x1F]
                self._packet([0x06] + info + self._address_bytes(t[2], with_context=tail))
                self._p0(len(self.expected))
                self.expected.extend(self.pending_plain)
                self.pending_plain = []
                self.expected.append(t)
                handler_depth += 1
                # ...and the handler it went to
                nxt = self._next_address(tokens, i)
                if nxt is not None:
                    self._address(nxt)
                    self._context(True)
                self._mark()
                after_branch = True

        self._commit_atoms()
        if cfg.final == 'commit':
            self._commit(len(self.uncommitted))
        else:
            self._unresolved()
        return bytes(self.out), self.expected

    def _unresolved(self):
        """There is to be no more trace; what has not been committed will be reported as such"""
        self._commit_atoms()
        if self.uncommitted:
            self.expected.insert(self.uncommitted[0], ('V',))
            self.uncommitted = []

    def _is_wfx(self, addr):
        hw1 = self.elf.halfword(addr)
        return hw1 in (0xBF20, 0xBF30) or (hw1 == 0xF3AF and self.elf.halfword(addr + 2) in (0x8002, 0x8003))


def encode(elf, tokens, cfg=None, **kw):
    """Returns (trace bytes, expected tokens, encoder)"""
    e = Encoder(elf, cfg or Config())
    data, expected = e.encode(tokens, **kw)
    return data, expected, e
