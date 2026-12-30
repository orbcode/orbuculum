#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
Reference classification of Thumb instructions for program flow purposes.

This is written directly from the instruction encodings in the ARMv7-M Architecture Reference
Manual and the branch instruction categories in Appendix F of the ETMv4 specification
(ARM IHI0064H). It deliberately shares nothing with the disassembler that orbmortem uses, so
that the two can be checked against each other.

classify(addr, hw1, hw2) returns (size, kind, dest, link) where kind is one of;

  NONE     : Not a branch as far as trace is concerned
  DIRECT   : Branch with destination encoded in the instruction (dest is valid)
  NEXT     : Traced as a branch, but always continues at the following instruction (ISB/WFI/WFE)
  INDIRECT : Branch with destination only known at run time
  SKIP     : UNDEFINED or UNPREDICTABLE in ARMv7-M; flow classification is not meaningful

is_return(hw1, hw2) says if an INDIRECT one is a return from a subroutine.
"""

NONE, DIRECT, NEXT, INDIRECT, SKIP = 'NONE', 'DIRECT', 'NEXT', 'INDIRECT', 'SKIP'

# Special register numbers that exist for MRS and MSR
SYSM = (0, 1, 2, 3, 5, 6, 7, 8, 9, 16, 17, 18, 19, 20)

# Are WFI and WFE traced as branches? This is the ETMv4 TRCIDR2.WFXMODE setting of the trace unit.
WFX_IS_BRANCH = False


def sext(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


def is32(hw1):
    return (hw1 & 0xE000) == 0xE000 and (hw1 & 0x1800) != 0


def classify(addr, hw1, hw2=0):
    if not is32(hw1):
        return (2,) + _classify16(addr, hw1)
    return (4,) + _classify32(addr, hw1, hw2)


def is_return(hw1, hw2=0):
    """
    Is this a return from a subroutine? That is the PC loaded from LR or from the stack, which is how a
    compiler ends a function. (An exception return is one of these too; only the value loaded tells them apart.)
    """
    if not is32(hw1):
        rm = (hw1 >> 3) & 0xF
        rdn = ((hw1 >> 4) & 8) | (hw1 & 7)
        if (hw1 & 0xFF87) == 0x4700:             # BX Rm
            return rm == 14
        if (hw1 & 0xFF00) == 0x4600:             # MOV Rd, Rm
            return rdn == 15 and rm == 14
        return (hw1 & 0xFF00) == 0xBD00          # POP including PC

    rn = hw1 & 0xF
    if (hw1 & 0xFFD0) == 0xE890:                 # LDMIA, which is POP when it is from SP with writeback
        return rn == 13 and bool(hw2 & 0x8000)
    if (hw1 & 0xFFF0) == 0xF850:                 # LDR pc, [sp], #imm
        return rn == 13 and (hw2 >> 12) == 15 and bool(hw2 & 0x0800) and ((hw2 >> 8) & 7) == 3
    return False


def _classify16(addr, hw):
    pc = addr + 4

    # Conditional branch, UDF and SVC
    if (hw & 0xF000) == 0xD000:
        cond = (hw >> 8) & 0xF
        if cond == 0xE:
            return (SKIP, None, False)           # UDF
        if cond == 0xF:
            return (NONE, None, False)           # SVC, reported by an exception packet
        return (DIRECT, (pc + sext((hw & 0xFF) << 1, 9)) & 0xFFFFFFFF, False)

    # Unconditional branch
    if (hw & 0xF800) == 0xE000:
        return (DIRECT, (pc + sext((hw & 0x7FF) << 1, 12)) & 0xFFFFFFFF, False)

    # Special data instructions and branch and exchange
    if (hw & 0xFC00) == 0x4400:
        op = (hw >> 8) & 3
        rm = (hw >> 3) & 0xF
        rdn = ((hw >> 4) & 8) | (hw & 7)
        if op == 0:                              # ADD Rdn, Rm
            if rdn == 15 and rm == 15:
                return (SKIP, None, False)
            return (INDIRECT if rdn == 15 else NONE, None, False)
        if op == 1:                              # CMP
            return (NONE, None, False)
        if op == 2:                              # MOV Rd, Rm
            return (INDIRECT if rdn == 15 else NONE, None, False)
        # BX / BLX
        if hw & 7:
            return (SKIP, None, False)
        if rm == 15:
            return (SKIP, None, False)           # BX pc / BLX pc are not usable in M profile
        return (INDIRECT, None, bool(hw & 0x80))

    # Miscellaneous 16 bit instructions
    if (hw & 0xF000) == 0xB000:
        if (hw & 0x0500) == 0x0100:              # CBZ / CBNZ
            imm = ((hw >> 3) & 0x40) | ((hw >> 2) & 0x3E)
            return (DIRECT, pc + imm, False)
        if (hw & 0x0F00) == 0x0D00:              # POP including PC
            return (INDIRECT, None, False)
        if (hw & 0x0F00) == 0x0C00:              # POP
            return (SKIP if (hw & 0xFF) == 0 else NONE, None, False)
        if (hw & 0x0E00) == 0x0400:              # PUSH
            return (SKIP if (hw & 0x1FF) == 0 else NONE, None, False)
        if (hw & 0x0F00) == 0x0F00:              # IT and hints
            if hw & 0xF:
                return (NONE, None, False)       # IT
            if hw in (0xBF20, 0xBF30):
                return (NEXT if WFX_IS_BRANCH else NONE, addr + 2, False)   # WFE, WFI
            return (NONE, None, False)
        if (hw & 0x0F00) == 0x0E00:              # BKPT
            return (NONE, None, False)
        if (hw & 0x0F00) in (0x0000, 0x0200):    # ADD/SUB SP, extends
            return (NONE, None, False)
        if (hw & 0x0FC0) in (0x0A00, 0x0A40, 0x0AC0):   # REV, REV16, REVSH
            return (NONE, None, False)
        if (hw & 0x0FE8) == 0x0660:              # CPS
            return (NONE if (hw & 0x17) in (1, 2, 3, 0x11, 0x12, 0x13) else SKIP, None, False)
        return (SKIP, None, False)

    # Load and store multiple with an empty register list
    if (hw & 0xF000) == 0xC000 and (hw & 0xFF) == 0:
        return (SKIP, None, False)

    return (NONE, None, False)


def _classify32(addr, hw1, hw2):
    pc = addr + 4

    # Branches and miscellaneous control
    if (hw1 & 0xF800) == 0xF000 and (hw2 & 0x8000):
        s = (hw1 >> 10) & 1
        j1 = (hw2 >> 13) & 1
        j2 = (hw2 >> 11) & 1
        sel = hw2 & 0x5000

        if sel == 0x0000:
            cond = (hw1 >> 6) & 0xF
            if cond < 0xE:                       # B<cond>.W
                imm = (s << 20) | (j2 << 19) | (j1 << 18) | ((hw1 & 0x3F) << 12) | ((hw2 & 0x7FF) << 1)
                return (DIRECT, (pc + sext(imm, 21)) & 0xFFFFFFFF, False)
            if hw1 == 0xF3BF and (hw2 & 0xFFF0) == 0x8F60:
                return (NEXT, addr + 4, False)   # ISB
            if hw1 == 0xF3AF and hw2 in (0x8002, 0x8003):
                return (NEXT if WFX_IS_BRANCH else NONE, addr + 4, False)   # WFE.W, WFI.W
            if hw1 == 0xF3BF and (hw2 == 0x8F2F or (hw2 & 0xFFF0) in (0x8F40, 0x8F50)):
                return (NONE, None, False)       # CLREX, DSB, DMB
            if hw1 == 0xF3AF and (hw2 & 0xFF00) == 0x8000:
                return (NONE, None, False)       # Other hints
            if (hw1 & 0xFFF0) == 0xF380 and (hw2 & 0xF300) == 0x8000 and (hw2 & 0x0C00) and (hw2 & 0xFF) in SYSM:
                return (NONE, None, False)       # MSR
            if hw1 == 0xF3EF and (hw2 & 0xF000) == 0x8000 and (hw2 & 0xFF) in SYSM and ((hw2 >> 8) & 0xF) not in (13, 15):
                return (NONE, None, False)       # MRS
            return (SKIP, None, False)

        i1 = 1 - (j1 ^ s)
        i2 = 1 - (j2 ^ s)
        imm = (s << 24) | (i1 << 23) | (i2 << 22) | ((hw1 & 0x3FF) << 12) | ((hw2 & 0x7FF) << 1)
        dest = (pc + sext(imm, 25)) & 0xFFFFFFFF

        if sel == 0x1000:                        # B.W
            return (DIRECT, dest, False)
        if sel == 0x5000:                        # BL
            return (DIRECT, dest, True)
        return (SKIP, None, False)               # BLX immediate does not exist in M profile, UDF.W

    # Table branches
    if (hw1 & 0xFFF0) == 0xE8D0 and (hw2 & 0xFFE0) == 0xF000:
        rn = hw1 & 0xF
        rm = hw2 & 0xF
        if rn == 13 or rm in (13, 15):
            return (SKIP, None, False)
        return (INDIRECT, None, False)

    # Load multiple
    if (hw1 & 0xFFD0) in (0xE890, 0xE910):
        rn = hw1 & 0xF
        w = bool(hw1 & 0x20)
        regs = hw2
        if rn == 15 or (regs & 0x2000) or bin(regs).count('1') < 2 or (regs & 0xC000) == 0xC000 or (w and (regs & (1 << rn))):
            return (SKIP, None, False)
        return (INDIRECT if regs & 0x8000 else NONE, None, False)

    # Load word
    if (hw1 & 0xFF70) == 0xF850:
        rn = hw1 & 0xF
        rt = hw2 >> 12
        if rt != 15:
            return (NONE if _ldrvalid(hw1, hw2) else SKIP, None, False)
        if rn == 15:                             # LDR pc, literal
            return (INDIRECT, None, False)
        if hw1 & 0x0080:                         # LDR pc, [rn, #imm12]
            return (INDIRECT, None, False)
        if (hw2 & 0x0FC0) == 0:                  # LDR pc, [rn, rm, lsl #n]
            return (SKIP if (hw2 & 0xF) in (13, 15) else INDIRECT, None, False)
        if hw2 & 0x0800:                         # LDR pc, [rn, #imm8] with indexing
            puw = (hw2 >> 8) & 7
            if puw in (0, 2):
                return (SKIP, None, False)
            if puw == 6:                         # LDRT
                return (SKIP, None, False)
            if (puw & 1) and rn == 15:
                return (SKIP, None, False)
            return (INDIRECT, None, False)
        return (SKIP, None, False)

    return (None, None, False)                   # Not something this reference has a view on


def _ldrvalid(hw1, hw2):
    rn = hw1 & 0xF
    if rn == 15 or (hw1 & 0x0080):
        return True
    if (hw2 & 0x0FC0) == 0:
        return (hw2 & 0xF) not in (13, 15)
    if hw2 & 0x0800:
        puw = (hw2 >> 8) & 7
        rt = hw2 >> 12
        if puw in (0, 2):
            return False
        if (puw & 1) and rn == rt:
            return False
        return True
    return False
