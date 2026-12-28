#!/usr/bin/env python3
"""
Self test for check_report.py; a checker that cannot fail is not checking anything.

Small hand written reports, each with one thing wrong with it, must be rejected, and the
equivalent good report must be accepted.
"""

import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))

SYM = '''\
20000100 00000010 T main
20000200 00000008 T leaf
20000300 00000010 T __cyg_profile_func_enter
20000302 T calllog_store
20000400 00000008 T handler
'''

GOOD = '''\
20000100:   b510        push  {r4, lr}
20000102:   f000 f8fd   bl #0x20000300
20000300:   4770        nop
20000302:   6001        str  r1, [r0]
20000304:   4770        bx  lr
20000106:   2800        cmp  r0, #0
(**20000108:   d001        beq  #0x2000010e **)
2000010a:   f000 f879   bl #0x20000200
20000200:   bf00        nop
========== Exception Entry (15 (SysTick) at 0x20000202 return to 0x20000202 ) ==========
20000400:   bf00        nop
20000402:   4770        bx  lr
========== Exception Exit ==========
20000202:   4770        bx  lr
2000010e:   bd10        pop  {r4, pc}
'''


def mutate(old, new):
    assert old in GOOD, old
    return GOOD.replace(old, new)


CASES = [
    # (name, report, extra arguments, should pass)
    ('good report', GOOD, [], True),
    ('good report, strict', GOOD, ['--strict'], True),
    ('unmatched return', GOOD + '20000050:   bf00        nop\n', [], True),
    ('unmatched return, strict', GOOD + '20000050:   bf00        nop\n', ['--strict'], False),
    ('fallthrough skipped', mutate('20000106:   2800        cmp  r0, #0\n', ''), [], False),
    ('not-taken branch taken', mutate('(**20000108:   d001        beq  #0x2000010e **)\n2000010a',
                                      '(**20000108:   d001        beq  #0x2000010e **)\n2000010e:   bf00        nop\n2000010a'), [], False),
    ('taken branch to wrong place', mutate('2000010a:   f000 f879   bl #0x20000200\n20000200', '2000010a:   f000 f879   bl #0x20000200\n20000202'), [], False),
    ('return to wrong place', mutate('20000304:   4770        bx  lr\n20000106:   2800        cmp  r0, #0\n',
                                     '20000304:   4770        bx  lr\n'), [], False),
    ('exception from wrong place', mutate('return to 0x20000202 )', 'return to 0x20000204 )'), [], False),
    ('exception return to wrong place', mutate('20000202:   4770        bx  lr\n2000010e', '20000204:   4770        bx  lr\n2000010e'), [], False),
    ('fault handler steps over instruction', mutate('15 (SysTick)', '6 (UsageFault)').replace('20000202:   4770        bx  lr\n2000010e', '20000204:   bf00        nop\n20000206:   4770        bx  lr\n2000010e'), [], True),
    ('context switcher returns elsewhere', mutate('20000202:   4770        bx  lr\n2000010e', '20000050:   bf00        nop\n'), ['--switcher', 'handler'], True),
    ('ordinary handler returns elsewhere', mutate('20000202:   4770        bx  lr\n2000010e', '20000050:   bf00        nop\n'), [], False),
    ('flow left the image', GOOD + '       4:\tASSEMBLY NOT FOUND\n', [], False),
    ('flow left the image, allowed', GOOD + '       4:\tASSEMBLY NOT FOUND\n', ['--max-lost', '1'], True),
    ('flow lost, not allowed', GOOD + '========== Flow not known until next address ==========\n', [], False),
    ('overflow not allowed', mutate('20000106', '========== Trace Overflow, flow information lost ==========\n20000106'), [], False),
    ('overflow allowed', mutate('20000106', '========== Trace Overflow, flow information lost ==========\n20000106'), ['--max-overflows', '1'], True),
    ('calls match', GOOD, ['--calls', 'main'], True),
    ('calls differ', GOOD, ['--calls', 'leaf'], False),
    ('calls missing', GOOD, ['--calls', 'main main'], False),
    ('mnemonic seen', GOOD, ['--expect', 'bl,pop,nop'], True),
    ('mnemonic not seen', GOOD, ['--expect', 'tbb'], False),
    ('not-executed mnemonic does not count', GOOD, ['--expect', 'beq'], False),
    ('exception seen', GOOD, ['--expect-exceptions', 'SysTick'], True),
    ('exception not seen', GOOD, ['--expect-exceptions', 'SVC'], False),
    ('too short', GOOD, ['--min-instructions', '1000'], False),
    ('cycle counts', mutate('20000106:', '(Cycle Count unknown)\n(Cycle Count 5)\n(Cycle Count 9)\n20000106:'), ['--min-cycle-counts', '2'], True),
    ('cycle counts missing', mutate('20000106:', '(Cycle Count unknown)\n(Cycle Count 5)\n20000106:'), ['--min-cycle-counts', '2'], False),
    ('cycle count goes backwards', mutate('20000106:', '(Cycle Count 9)\n(Cycle Count 5)\n20000106:'), [], False),
]


def main():
    failures = 0

    with tempfile.TemporaryDirectory() as d:
        sym = os.path.join(d, 'sym')

        with open(sym, 'w') as f:
            f.write(SYM)

        for name, report, extra, should_pass in CASES:
            rep = os.path.join(d, 'report')

            with open(rep, 'w') as f:
                f.write(report)

            extra = list(extra)

            if '--calls' in extra:
                calls = os.path.join(d, 'calls')

                with open(calls, 'w') as f:
                    f.write('\n'.join(extra[extra.index('--calls') + 1].split()) + '\n')

                extra[extra.index('--calls') + 1] = calls

            r = subprocess.run([sys.executable, os.path.join(HERE, 'check_report.py'), rep, '--sym', sym] + extra,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
            passed = r.returncode == 0
            ok = passed == should_pass
            print('%-4s %-40s (checker %s)' % ('ok' if ok else 'FAIL', name, 'accepted' if passed else 'rejected'))

            if not ok:
                print(r.stdout)
                failures += 1

    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
