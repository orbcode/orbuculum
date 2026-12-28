#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
Instruction level reference execution of a Cortex-M image.

Runs an image built for the orbmortem tests under the Unicorn CPU emulator and records exactly
which instructions were executed, which way each branch went, and where exceptions were taken and
returned from. That record (a 'truth' file) is the reference that orbmortem output is compared
with, both for traces synthesised from it (etm4enc.py, etm3enc.py) and for traces captured from hardware
running the very same image.

Unicorn provides the instruction set. Everything to do with M profile exceptions is modelled here,
because that is the part that matters to trace and so needs to be explicit; stacking, priorities,
preemption, tail chaining, PendSV/SysTick/SVC/NMI/external interrupts, faults and their escalation,
main and process stacks.

    armsim.py --elf image.elf --stop flowtest_done --out image.truth.gz

Needs the 'unicorn' python package. It is only needed to regenerate truth files, not to run tests.

Truth file format, one record per line;

    <addr>           Instruction at addr (hex) executed and was not something trace calls a branch
    <addr> n         The same, but it was in an IT block and its condition failed. ETMv4 does not say, ETMv3 does.
    <addr> T|N       Branch instruction at addr; taken, or not taken (which includes not executed)
    E <n> <ret> <t>  Exception n taken with preferred return address ret. t is 1 if tail chained.
    R                The instruction just listed caused an exception return
    C <name> <d>     (comment) A function with a symbol was entered at depth d. Not used in checks.
"""

import argparse
import gzip
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))

import thumb_ref as ref
from elfmini import Elf

from unicorn import Uc, UcError, UC_ARCH_ARM, UC_MODE_THUMB, UC_MODE_MCLASS, UC_HOOK_INTR
from unicorn import UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE, UC_ERR_FETCH_UNMAPPED
from unicorn import arm_const as A

EXC_NMI, EXC_HARDFAULT, EXC_MEMMANAGE, EXC_BUSFAULT, EXC_USAGEFAULT = 2, 3, 4, 5, 6
EXC_SVC, EXC_DEBUGMON, EXC_PENDSV, EXC_SYSTICK, EXC_IRQ0 = 11, 12, 14, 15, 16

# Handlers are given a look-alike of the real EXC_RETURN values, at the top of RAM, with the same low bits.
# The emulator has its own ideas about the real ones, and code that tests the low bits (for example a context
# switcher) works unchanged with these.
EXC_RETURN_BASE = 0x2007FF00

SCS_BASE = 0xE000E000
SCS_SIZE = 0x1000

REGS = [A.UC_ARM_REG_R0, A.UC_ARM_REG_R1, A.UC_ARM_REG_R2, A.UC_ARM_REG_R3, A.UC_ARM_REG_R12, A.UC_ARM_REG_LR]


class SimError(Exception):
    pass


class Sim:
    def __init__(self, elf, ram=(0x20000000, 0x80000), systick_scale=1, verbose=False, pend_latency=1, unmask_latency=0, pend_latency_narrow=None):
        self.elf = elf
        self.verbose = verbose
        self.records = []
        self.uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        self.uc.ctl_set_cpu_model(A.UC_CPU_ARM_CORTEX_M7)
        self.uc.mem_map(ram[0], ram[1])
        self.uc.mem_map(SCS_BASE, SCS_SIZE)
        self.uc.hook_add(UC_HOOK_MEM_WRITE, self._scs_write, begin=SCS_BASE, end=SCS_BASE + SCS_SIZE - 1)
        self.uc.hook_add(UC_HOOK_MEM_READ, self._scs_read, begin=SCS_BASE, end=SCS_BASE + SCS_SIZE - 1)
        self.uc.hook_add(UC_HOOK_INTR, self._intr)

        for addr, data, _ in elf.sections:
            self.uc.mem_write(addr, data)

        self.pending = set()
        self.active = []            # Exception numbers, innermost last
        self.enabled = set()        # External interrupts that are enabled
        self.prio = {}              # Configurable priorities
        self.shcsr = 0
        self.ccr = 0x200
        self.vtor = 0
        self.syst_csr = 0
        self.syst_rvr = 0
        self.syst_cvr = 0
        self.systick_scale = systick_scale
        self.svc_request = False
        self.thread_spsel = 0
        self.pend_latency = pend_latency
        self.unmask_latency = unmask_latency
        self.pend_latency_narrow = pend_latency if pend_latency_narrow is None else pend_latency_narrow
        self.wide = True            # The instruction being executed is a 32 bit one
        self.masks = None           # PRIMASK, FAULTMASK and BASEPRI as they were before the last instruction
        self.hold = 0               # Instructions to run before a newly pended exception is recognised
        self.count = 0
        self.depth = 0

    # ------------------------------------------------------------------------------------------
    # System control space
    def _scs_read(self, uc, access, address, size, value, user):
        off = address - SCS_BASE
        v = 0
        if off == 0x010:
            v = self.syst_csr
        elif off == 0x014:
            v = self.syst_rvr
        elif off == 0x018:
            v = self.syst_cvr
        elif off == 0xD04:
            v = (self.active[-1] if self.active else 0)
            v |= (1 << 28) if EXC_PENDSV in self.pending else 0
            v |= (1 << 26) if EXC_SYSTICK in self.pending else 0
        elif off == 0xD08:
            v = self.vtor
        elif off == 0xD14:
            v = self.ccr
        elif off == 0xD24:
            v = self.shcsr
        elif 0xD18 <= off < 0xD24:
            v = 0
            for i in range(size):
                v |= self.prio.get(4 + (off - 0xD18) + i, 0) << (8 * i)
        elif 0x400 <= off < 0x500:
            for i in range(size):
                v |= self.prio.get(16 + (off - 0x400) + i, 0) << (8 * i)
        elif 0x100 <= off < 0x120:
            base = ((off - 0x100) // 4) * 32
            for n in self.enabled:
                if base <= n < base + 32:
                    v |= 1 << (n - base)
        uc.mem_write(address, struct.pack('<I', v)[:size])

    def _scs_write(self, uc, access, address, size, value, user):
        off = address - SCS_BASE
        value &= (1 << (8 * size)) - 1
        if off == 0x010:
            self.syst_csr = value & 7
        elif off == 0x014:
            self.syst_rvr = value & 0xFFFFFF
        elif off == 0x018:
            self.syst_cvr = 0
        elif off == 0xD04:
            if value & ((1 << 31) | (1 << 28) | (1 << 26)):
                self.hold = self.pend_latency if self.wide else self.pend_latency_narrow
            if value & (1 << 31):
                self.pending.add(EXC_NMI)
            if value & (1 << 28):
                self.pending.add(EXC_PENDSV)
            if value & (1 << 27):
                self.pending.discard(EXC_PENDSV)
            if value & (1 << 26):
                self.pending.add(EXC_SYSTICK)
            if value & (1 << 25):
                self.pending.discard(EXC_SYSTICK)
        elif off == 0xD08:
            self.vtor = value
        elif off == 0xD14:
            self.ccr = value | 0x200
        elif off == 0xD24:
            self.shcsr = value
        elif 0xD18 <= off < 0xD24:
            for i in range(size):
                self.prio[4 + (off - 0xD18) + i] = (value >> (8 * i)) & 0xF0
        elif 0x400 <= off < 0x500:
            for i in range(size):
                self.prio[16 + (off - 0x400) + i] = (value >> (8 * i)) & 0xF0
        elif 0x100 <= off < 0x120:
            base = ((off - 0x100) // 4) * 32
            self.enabled |= {base + i for i in range(32) if value & (1 << i)}
        elif 0x180 <= off < 0x1A0:
            base = ((off - 0x180) // 4) * 32
            self.enabled -= {base + i for i in range(32) if value & (1 << i)}
        elif 0x200 <= off < 0x220:
            base = ((off - 0x200) // 4) * 32
            self.hold = self.pend_latency if self.wide else self.pend_latency_narrow
            self.pending |= {EXC_IRQ0 + base + i for i in range(32) if value & (1 << i)}
        elif 0x280 <= off < 0x2A0:
            base = ((off - 0x280) // 4) * 32
            self.pending -= {EXC_IRQ0 + base + i for i in range(32) if value & (1 << i)}

    def _intr(self, uc, intno, user):
        if intno == 2:
            self.svc_request = True
        else:
            self.fault_request = intno
            uc.emu_stop()

    # ------------------------------------------------------------------------------------------
    # Exception model
    def _priority_of(self, n):
        if n == EXC_NMI:
            return -2
        if n == EXC_HARDFAULT:
            return -1
        return self.prio.get(n, 0)

    def _current_priority(self):
        p = 256
        for n in self.active:
            p = min(p, self._priority_of(n))
        if self.uc.reg_read(A.UC_ARM_REG_PRIMASK) & 1:
            p = min(p, 0)
        if self.uc.reg_read(A.UC_ARM_REG_FAULTMASK) & 1:
            p = min(p, -1)
        b = self.uc.reg_read(A.UC_ARM_REG_BASEPRI) & 0xF0
        if b:
            p = min(p, b)
        return p

    def _takeable(self, n):
        if n >= EXC_IRQ0 and (n - EXC_IRQ0) not in self.enabled:
            return False
        return self._priority_of(n) < self._current_priority()

    def _best_pending(self):
        best = None
        for n in sorted(self.pending):
            if self._takeable(n) and (best is None or self._priority_of(n) < self._priority_of(best)):
                best = n
        return best

    def _rd32(self, addr):
        return struct.unpack('<I', self.uc.mem_read(addr, 4))[0]

    def _wr32(self, addr, v):
        self.uc.mem_write(addr, struct.pack('<I', v & 0xFFFFFFFF))

    def _xpsr(self):
        return self.uc.reg_read(A.UC_ARM_REG_XPSR)

    def _enter(self, n, return_addr, tailchain=False):
        uc = self.uc
        self.pending.discard(n)

        if not tailchain:
            in_handler = bool(self.active)
            spsel = 0 if in_handler else (uc.reg_read(A.UC_ARM_REG_CONTROL) >> 1) & 1
            sp = uc.reg_read(A.UC_ARM_REG_SP)
            align = (sp >> 2) & 1
            sp = (sp - 32) & ~7
            xpsr = (self._xpsr() & ~0x3FF) | (self.active[-1] if self.active else 0) | (align << 9)
            vals = [uc.reg_read(r) for r in REGS] + [return_addr, xpsr]
            for i, v in enumerate(vals):
                self._wr32(sp + 4 * i, v)
            uc.reg_write(A.UC_ARM_REG_SP, sp)
            if in_handler:
                lr = EXC_RETURN_BASE | 0xF1
            else:
                lr = EXC_RETURN_BASE | (0xFD if spsel else 0xF9)
                if spsel:
                    # Handlers always run on the main stack
                    uc.reg_write(A.UC_ARM_REG_CONTROL, uc.reg_read(A.UC_ARM_REG_CONTROL) & ~2)
            self.exc_lr = lr
        else:
            lr = self.exc_lr_tail

        self.active.append(n)
        uc.reg_write(A.UC_ARM_REG_LR, lr)
        vector = self._rd32(self.vtor + 4 * n)
        # Clear IT state, we are starting something new
        uc.reg_write(A.UC_ARM_REG_XPSR, (self._xpsr() & 0xF8000000) | 0x01000000)
        uc.reg_write(A.UC_ARM_REG_PC, vector | 1)
        self.records.append('E %d %08x %d' % (n, 0xFFFFFFFE if tailchain else return_addr, 1 if tailchain else 0))
        if self.verbose:
            print('  exception %d entry, return %08x%s' % (n, return_addr, ' (tail chained)' if tailchain else ''))

    def _exit(self, exc_return):
        uc = self.uc

        if not self.active:
            raise SimError('Exception return %08x while not in an exception' % exc_return)

        self.records.append('R')
        self.active.pop()

        # Anything waiting that can now run gets chained straight on, with no unstack/restack
        nxt = self._best_pending()
        if nxt is not None:
            self.exc_lr_tail = exc_return | 1
            self._enter(nxt, 0, tailchain=True)
            return

        to_thread = bool(exc_return & 8)
        if to_thread and self.active:
            raise SimError('Return to thread mode with exceptions still active')

        if to_thread and (exc_return & 4):
            uc.reg_write(A.UC_ARM_REG_CONTROL, uc.reg_read(A.UC_ARM_REG_CONTROL) | 2)

        sp = uc.reg_read(A.UC_ARM_REG_SP)
        vals = [self._rd32(sp + 4 * i) for i in range(8)]
        for r, v in zip(REGS, vals):
            uc.reg_write(r, v)
        xpsr = vals[7]
        sp += 32
        if xpsr & (1 << 9):
            sp += 4
        uc.reg_write(A.UC_ARM_REG_SP, sp)
        uc.reg_write(A.UC_ARM_REG_XPSR, xpsr & 0xFF00FC00)
        uc.reg_write(A.UC_ARM_REG_PC, vals[6] | 1)
        if self.verbose:
            print('  exception return to %08x' % vals[6])

    def _fault(self, n, pc):
        """Raise a fault for the instruction at pc, escalating if it cannot be taken as it is"""
        enables = {EXC_USAGEFAULT: 18, EXC_BUSFAULT: 17, EXC_MEMMANAGE: 16}
        if n in enables and not (self.shcsr & (1 << enables[n])):
            n = EXC_HARDFAULT
        if n != EXC_HARDFAULT and not (self._priority_of(n) < self._current_priority()):
            n = EXC_HARDFAULT
        if n == EXC_HARDFAULT and self._current_priority() <= -1:
            raise SimError('Lockup; fault at %08x with HardFault or NMI active' % pc)
        self._enter(n, pc)

    # ------------------------------------------------------------------------------------------
    def _tick(self):
        if self.syst_csr & 1:
            self.syst_cvr -= self.systick_scale
            if self.syst_cvr <= 0:
                self.syst_cvr = self.syst_rvr
                if self.syst_csr & 2:
                    self.pending.add(EXC_SYSTICK)

    def _cond_passed(self, cond, xpsr):
        n, z, c, v = (xpsr >> 31) & 1, (xpsr >> 30) & 1, (xpsr >> 29) & 1, (xpsr >> 28) & 1
        r = [z, c, n, v, c and not z, n == v, n == v and not z, True][cond >> 1]
        return bool(r) != bool(cond & 1) if cond < 14 else True

    def run(self, entry, sp, stop, limit=5000000, inject=None):
        """
        Execute from entry until the instruction at stop is reached. inject, if given, is called
        before every instruction with (sim, pc, count) and may pend exceptions.
        """
        uc = self.uc
        uc.reg_write(A.UC_ARM_REG_SP, sp)
        uc.reg_write(A.UC_ARM_REG_PC, entry | 1)
        uc.reg_write(A.UC_ARM_REG_XPSR, 0x01000000)
        pc = entry & ~1

        while self.count < limit:
            if pc == stop:
                return True

            if inject:
                inject(self, pc, self.count)

            # Anything to take before this instruction? Something pended by the instruction just executed is
            # not seen by the core straight away.
            if self.unmask_latency:
                # Neither is something that the last instruction has just unmasked, on some cores
                masks = (uc.reg_read(A.UC_ARM_REG_PRIMASK) & 1, uc.reg_read(A.UC_ARM_REG_FAULTMASK) & 1,
                         (uc.reg_read(A.UC_ARM_REG_BASEPRI) & 0xF0) or 256)
                if self.masks and (masks[0] < self.masks[0] or masks[1] < self.masks[1] or masks[2] > self.masks[2]):
                    self.hold = max(self.hold, self.unmask_latency)
                self.masks = masks

            n = self._best_pending() if not self.hold else None
            self.hold = max(0, self.hold - 1)
            if n is not None:
                self._enter(n, pc)
                pc = uc.reg_read(A.UC_ARM_REG_PC) & ~1
                continue

            try:
                hw1 = struct.unpack('<H', uc.mem_read(pc, 2))[0]
            except UcError:
                # Execution has gone somewhere there is nothing; the fault belongs to this address, and
                # whatever branched here has already been executed (and reported) as taken
                self._fault(EXC_BUSFAULT, pc)
                pc = uc.reg_read(A.UC_ARM_REG_PC) & ~1
                continue

            wide = ref.is32(hw1)
            self.wide = wide
            hw2 = struct.unpack('<H', uc.mem_read(pc + 2, 2))[0] if wide else 0
            size, kind, dest, link = ref.classify(pc, hw1, hw2)
            xpsr = self._xpsr()
            self.svc_request = False
            self.fault_request = None
            self.count += 1
            wait = (not wide and hw1 in (0xBF20, 0xBF30)) or (wide and hw1 == 0xF3AF and hw2 in (0x8002, 0x8003))
            # The emulator objects to YIELD, which is no more than a NOP here
            hint = (not wide and hw1 == 0xBF10) or (wide and hw1 == 0xF3AF and hw2 == 0x8001)

            fn = self.elf.function_at(pc)
            if fn and self.elf.symbols.get(fn) == pc:
                self.records.append('C %s %d' % (fn, len(self.active)))

            # Divide by zero trap is a property of the system, not the instruction set
            if wide and (hw1 & 0xFFD0) == 0xFB90 and (hw2 & 0xF0F0) == 0xF0F0 and (self.ccr & 0x10):
                rm = uc.reg_read(A.UC_ARM_REG_R0 + (hw2 & 0xF)) if (hw2 & 0xF) < 13 else 1
                if rm == 0:
                    self._fault(EXC_USAGEFAULT, pc)
                    pc = uc.reg_read(A.UC_ARM_REG_PC) & ~1
                    continue

            if hint:
                uc.reg_write(A.UC_ARM_REG_PC, (pc + size) | 1)
                npc = pc + size
            elif wait:
                # Sleep; move time on to the next thing that will wake us
                uc.reg_write(A.UC_ARM_REG_PC, (pc + size) | 1)
                npc = pc + size
                if not self.pending and (self.syst_csr & 3) == 3:
                    self.syst_cvr = self.syst_rvr
                    self.pending.add(EXC_SYSTICK)
            else:
                err = None
                try:
                    uc.emu_start(pc | 1, 0, count=1)
                except UcError as e:
                    err = e

                # A branch to somewhere there is nothing has been executed; it is the destination that faults
                if err is not None and not (err.errno == UC_ERR_FETCH_UNMAPPED and (uc.reg_read(A.UC_ARM_REG_PC) & ~1) != pc):
                    e = err
                    # The instruction faulted, and so was not executed
                    self.count -= 1
                    uc.reg_write(A.UC_ARM_REG_XPSR, xpsr)
                    self._fault(EXC_USAGEFAULT if 'nvalid instruction' in str(e) or 'INSN' in str(e) else EXC_BUSFAULT, pc)
                    pc = uc.reg_read(A.UC_ARM_REG_PC) & ~1
                    continue

                if self.fault_request is not None:
                    self.count -= 1
                    uc.reg_write(A.UC_ARM_REG_XPSR, xpsr)
                    self._fault(EXC_USAGEFAULT, pc)
                    pc = uc.reg_read(A.UC_ARM_REG_PC) & ~1
                    continue

                npc = uc.reg_read(A.UC_ARM_REG_PC) & ~1

            # The emulator runs a whole IT block as one step. List the instructions in it, and pick out the last
            # as the one to classify, as that is the only place a branch can be.
            if not wide and (hw1 & 0xFF00) == 0xBF00 and (hw1 & 0xF) and not wait:
                self.records.append('%08x' % pc)
                n = 4 - ((hw1 & 0xF) & -(hw1 & 0xF)).bit_length() + 1
                conds = [(hw1 >> 4) & 0xF]
                for i in range(1, n):
                    conds.append(((hw1 >> 4) & 0xE) | ((hw1 >> (4 - i)) & 1))
                a = pc + 2
                for i in range(n):
                    h1 = struct.unpack('<H', uc.mem_read(a, 2))[0]
                    h2 = struct.unpack('<H', uc.mem_read(a + 2, 2))[0] if ref.is32(h1) else 0
                    size, kind, dest, link = ref.classify(a, h1, h2)
                    if i < n - 1:
                        if kind not in (ref.NONE, None):
                            raise SimError('Branch at %08x is not the last instruction in its IT block' % a)
                        # Flags as they were on the way in. Nothing in a block made by a compiler changes them.
                        self.records.append('%08x%s' % (a, '' if self._cond_passed(conds[i], xpsr) else ' n'))
                        self.count += 1
                        a += size
                pc = a
                hw1, hw2, wide = h1, h2, ref.is32(h1)
                it_result = self._cond_passed(conds[-1], self._xpsr())
                self.count += 1
            else:
                it_result = None

            # Record what happened
            if kind in (ref.NONE, None) or (kind == ref.NEXT and wait and not ref.WFX_IS_BRANCH) or hint:
                self.records.append('%08x%s' % (pc, ' n' if it_result is False else ''))

                if it_result is not None and npc != pc + size:
                    # The emulator has been seen to carry on past the end of an IT block, into an unconditional
                    # branch that follows it. That was executed too, and has to be accounted for.
                    b = pc + size
                    h1 = struct.unpack('<H', uc.mem_read(b, 2))[0]
                    h2 = struct.unpack('<H', uc.mem_read(b + 2, 2))[0] if ref.is32(h1) else 0
                    bsize, bkind, bdest, blink = ref.classify(b, h1, h2)
                    conditional = (not ref.is32(h1) and (h1 & 0xF000) == 0xD000) or (ref.is32(h1) and (h2 & 0x5000) == 0)

                    if bkind != ref.DIRECT or bdest != npc or conditional:
                        raise SimError('IT block at %08x was left at %08x, and execution is now at %08x' % (pc, b, npc))

                    self.records.append('%08x T' % b)
                    self.count += 1
                    self.hold = max(0, self.hold - 1)
            elif kind == ref.SKIP:
                raise SimError('Executed an instruction with no defined flow behaviour at %08x (%04x)' % (pc, hw1))
            else:
                if it_result is not None:
                    taken = it_result
                elif kind == ref.NEXT:
                    taken = self._it_passed(xpsr)
                elif kind == ref.DIRECT and (hw1 & 0xF500) == 0xB100 and not wide:
                    taken = (npc == dest)                           # CBZ/CBNZ, cannot be in an IT block
                elif kind == ref.DIRECT and not wide and (hw1 & 0xF000) == 0xD000:
                    taken = self._cond_passed((hw1 >> 8) & 0xF, xpsr)
                elif kind == ref.DIRECT and wide and (hw2 & 0x5000) == 0:
                    taken = self._cond_passed((hw1 >> 6) & 0xF, xpsr)
                else:
                    taken = self._it_passed(xpsr)
                self.records.append('%08x %s' % (pc, 'T' if taken else 'N'))
                if taken and kind == ref.DIRECT and npc != dest:
                    raise SimError('Direct branch at %08x went to %08x, expected %08x' % (pc, npc, dest))
                if not taken and npc != pc + size:
                    raise SimError('Branch at %08x not taken but went to %08x' % (pc, npc))

            self._tick()

            if self.svc_request:
                self._fault(EXC_SVC, npc)
                pc = uc.reg_read(A.UC_ARM_REG_PC) & ~1
                continue

            if (npc & 0xFFFFFF00) == EXC_RETURN_BASE:
                self._exit(npc)
                npc = uc.reg_read(A.UC_ARM_REG_PC) & ~1

            pc = npc

        return False

    def _it_passed(self, xpsr):
        """Condition result for an instruction that is conditional only by virtue of an IT block"""
        it = ((xpsr >> 25) & 3) | ((xpsr >> 8) & 0xFC)
        if not it & 0xF:
            return True
        return self._cond_passed(it >> 4, xpsr)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--elf', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--stop', default='flowtest_done')
    ap.add_argument('--entry', default=None, help='Symbol to start at, defaults to the ELF entry point')
    ap.add_argument('--stack', default='_estack')
    ap.add_argument('--limit', type=int, default=5000000)
    ap.add_argument('--systick-scale', type=int, default=1)
    ap.add_argument('--wfx-branch', action='store_true', help='WFI and WFE are traced as branches (TRCIDR2.WFXMODE)')
    ap.add_argument('--pend-latency', type=int, default=1,
                    help='Instructions executed after one that pends an exception before it is taken (1 on a Cortex-M7)')
    ap.add_argument('--pend-latency-narrow', type=int, default=None,
                    help='The same, where the instruction that does it is a 16 bit one (the same, unless given; 2 on a Cortex-M4)')
    ap.add_argument('--unmask-latency', type=int, default=0,
                    help='Instructions executed after one that unmasks a pending exception before it is taken '
                         '(0 on a Cortex-M7, 1 on a Cortex-M4)')
    ap.add_argument('--verbose', action='store_true')
    args = ap.parse_args()

    ref.WFX_IS_BRANCH = args.wfx_branch
    elf = Elf(args.elf)
    sim = Sim(elf, systick_scale=args.systick_scale, verbose=args.verbose, pend_latency=args.pend_latency,
              unmask_latency=args.unmask_latency, pend_latency_narrow=args.pend_latency_narrow)
    entry = elf.symbols[args.entry] if args.entry else elf.entry
    done = sim.run(entry, elf.symbols[args.stack], elf.symbols[args.stop], limit=args.limit)

    opener = gzip.open if args.out.endswith('.gz') else open
    with opener(args.out, 'wt') as f:
        f.write('\n'.join(sim.records) + '\n')

    print('%d instructions, %d records, %s' % (sim.count, len(sim.records), 'ran to completion' if done else 'DID NOT FINISH'))
    return 0 if done else 1


if __name__ == '__main__':
    sys.exit(main())
