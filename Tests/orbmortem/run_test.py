#!/usr/bin/env python3
"""
Decode a captured flow test trace with orbmortem (non-interactively) and check the result.

Used by 'meson test' on the reference captures in data/, and by hwtest.sh on fresh ones.
"""

import argparse
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))

# What a run of the flow test image has to contain to be considered a complete test
EXPECT_MNEMONICS = ('bl,blx,bx,b,beq,bne,bhs,blo,bmi,bpl,bvs,bvc,bhi,bls,bge,blt,bgt,ble,cbz,cbnz,tbb,tbh,pop,ldm,ldmdb,ldr,'
                    'add,mov,svc,wfi,wfe,sev,yield,isb,dsb,dmb,clrex,it,ite,itt,itttt,udiv,msr,mrs,cpsid,cpsie')
EXPECT_EXCEPTIONS = 'SVC,PendSV,SysTick,NMI,HardFault,BusFault,UsageFault,IRQ3,IRQ5,IRQ6,IRQ40'
MIN_INSTRUCTIONS = 5000


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--orbmortem', required=True, help='orbmortem executable to test')
    ap.add_argument('--protocol', default='ETM4', help='Trace protocol the capture is in')
    ap.add_argument('--elf', required=True)
    ap.add_argument('--sym', required=True)
    ap.add_argument('--trace', required=True, help='Capture file, as written by orbuculum -o')
    ap.add_argument('--calls', required=True, help='Function entry log recorded by the target')
    ap.add_argument('--max-overflows', type=int, default=0, help='Number of trace overflows to tolerate')
    ap.add_argument('--max-lost', type=int, default=16,
                    help='Number of times flow may be unable to be followed (the image runs code that is not in it, once)')
    ap.add_argument('--truth', help='Reference execution of the image (from sim/armsim.py). If given, the parts of the '
                                    'run that do not depend on interrupt timing are compared with it instruction by instruction')
    ap.add_argument('--min-cover', type=float, default=0.9,
                    help='With overflows tolerated, the least fraction of the reference that must still be accounted for')
    ap.add_argument('--min-cycle-counts', type=int, default=0, help='Fewest cycle counts that must be reported (for captures with cycle counting on)')
    ap.add_argument('--spec-depth', type=int, default=0, help='Maximum speculation depth of the trace source (TRCIDR8)')
    ap.add_argument('--report', help='Where to leave the report (default is a temporary file)')
    args = ap.parse_args()

    report = args.report
    tmp = None

    if not report:
        tmp = tempfile.NamedTemporaryFile(suffix='.report', delete=False)
        tmp.close()
        report = tmp.name

    try:
        # Run from the image source directory so that orbmortem can find the source files
        cmd = [os.path.abspath(args.orbmortem), '-M', '-P', args.protocol, '-e', os.path.abspath(args.elf),
               '-f', os.path.abspath(args.trace), '-o', os.path.abspath(report)]

        if args.spec_depth:
            cmd += ['-S', str(args.spec_depth)]

        r = subprocess.run(cmd, cwd=os.path.join(HERE, 'target'), timeout=300)

        if r.returncode:
            print('orbmortem failed with exit code %d' % r.returncode)
            return 1

        rc = subprocess.run([sys.executable, os.path.join(HERE, 'check_report.py'), report, '--sym', args.sym,
                             '--calls', args.calls, '--strict', '--expect', EXPECT_MNEMONICS,
                             '--expect-exceptions', EXPECT_EXCEPTIONS,
                             '--min-instructions', str(MIN_INSTRUCTIONS),
                             '--max-overflows', str(args.max_overflows), '--max-lost', str(args.max_lost),
                             '--min-cycle-counts', str(args.min_cycle_counts),
                             '--switcher', 'CtxSw_Handler']).returncode

        # ETMv3 says whether the condition of every instruction passed, ETMv4 only of branches
        conditions = ['--conditions'] if args.protocol.upper().startswith('ETM3') else []

        if args.truth:
            # Everything up to the first use of SysTick, and everything after the last, happens the same way every time
            exact = [sys.executable, os.path.join(HERE, 'check_exact.py'), '--report', report, '--truth', args.truth,
                     '--elf', args.elf, '--min', '5000'] + conditions

            if args.max_overflows:
                exact += ['--max-breaks', str(args.max_overflows), '--min-cover', str(args.min_cover)]

            rc |= subprocess.run(exact + ['--section', 'Reset_Handler,t_systick', '--section', 't_asm:-1,t_ramcode']).returncode

            # The last thing the image does is run code that is not in it. That cannot be followed, but everything that is
            # reported around it must still be right.
            rc |= subprocess.run([sys.executable, os.path.join(HERE, 'check_exact.py'), '--report', report, '--truth', args.truth,
                                  '--elf', args.elf, '--section', 't_ramcode,', '--prefix-ok', '--min', '50'] + conditions + [
                                  '--max-breaks', str(args.max_lost + args.max_overflows)]).returncode

        return rc
    finally:
        if tmp:
            os.unlink(report)


if __name__ == '__main__':
    sys.exit(main())
