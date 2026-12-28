#!/usr/bin/env python3
"""
Validate an orbmortem report.

orbmortem turns a trace into the list of instructions that were executed. This checks that
list makes sense, without needing to know anything about the trace protocol;

  1. Flow      : Every instruction must be reachable from the one before it; fallthrough,
                 the destination of a taken direct branch, or (for a return) the address a
                 shadow call stack says we should be going back to. Exception entry and
                 return are followed through the same stack. Returns that unwind more than
                 one level (as longjmp does) are followed. An exception handler that changes
                 where it returns to (a fault handler stepping over an instruction, a context
                 switch) is accepted, and counted; after anything more than a step over the
                 faulting instruction the shadow stack is started afresh.
  2. Coverage  : No more than a given number of places where flow left the image, and
                 optionally a list of mnemonics that must have been seen executing.
  3. Ground    : If the image was built with -finstrument-functions and the hook from
     truth       Tests/orbmortem/target/asmflow.S, the sequence of function entries seen in
                 the report must match the log the target itself recorded while running.

Use --make-calls to turn a memory dump of that log into the text form used for (3).
"""

import argparse
import bisect
import re
import struct
import sys

CONDS = ('eq', 'ne', 'cs', 'hs', 'cc', 'lo', 'mi', 'pl', 'vs', 'vc', 'hi', 'ls', 'ge', 'lt', 'gt', 'le', 'al')

ASM_RE = re.compile(r'^(\(\*\*)?\s*([0-9a-f]{1,8}):\s+([0-9a-f]{4})( [0-9a-f]{4})?\s+(\S+)\s*(.*?)( \*\*\))?$')
CYCLES_RE = re.compile(r'^\(Cycle Count (\d+|unknown)\)$')
EXC_RE = re.compile(r'^=+ Exception Entry \((\d+) \((.*?)\) at 0x([0-9a-f]+) return to 0x([0-9a-f]+) \) =+$')
DEST_RE = re.compile(r'#0x([0-9a-f]+)$')

EXC_DEBUG_HALT = 24
FAULTS = (3, 4, 5, 6)            # HardFault, MemManage, BusFault, UsageFault
EXC_UNKNOWN_RE = re.compile(r'^=+ Exception Entry \((\d+) \((.*?)\), return address not known\) =+$')
EXC_TAILCHAIN = 0xfffffffe      # Preferred return address reported for a tail-chained exception


class Symbols:
    """Function and label addresses, from 'nm -n -S' output"""

    def __init__(self, filename):
        self.byname = {}
        self.funcs = []

        with open(filename) as f:
            for line in f:
                p = line.split()

                if len(p) == 4:
                    addr, size, kind, name = int(p[0], 16), int(p[1], 16), p[2], p[3]
                elif len(p) == 3:
                    addr, size, kind, name = int(p[0], 16), 0, p[1], p[2]
                else:
                    continue

                if kind in 'Tt':
                    addr &= ~1
                    self.byname.setdefault(name, addr)

                    if size and not name.startswith('$'):
                        self.funcs.append((addr, size, name))

        self.funcs.sort()
        self.starts = [f[0] for f in self.funcs]

    def function_at(self, addr):
        i = bisect.bisect_right(self.starts, addr) - 1

        if i >= 0 and addr < self.funcs[i][0] + self.funcs[i][1]:
            return self.funcs[i][2]

        return None

    def is_function_start(self, addr):
        i = bisect.bisect_left(self.starts, addr)
        return i < len(self.starts) and self.starts[i] == addr


def classify(mnemonic, operands):
    """Return (kind, destination) where kind is one of None, 'jump', 'call', 'return', 'indirect'"""
    m = mnemonic.split('.')[0]
    base = None

    for b in ('blx', 'bl', 'bx', 'b'):
        if m == b or (m.startswith(b) and m[len(b):] in CONDS):
            base = b
            break

    dest = DEST_RE.search(operands)
    dest = int(dest.group(1), 16) if dest else None

    if base == 'b':
        return 'jump', dest

    if base in ('bl', 'blx'):
        return 'call', dest

    if base == 'bx':
        return ('return', None) if operands.strip() == 'lr' else ('indirect', None)

    if m in ('cbz', 'cbnz'):
        return 'jump', dest

    if m in ('tbb', 'tbh'):
        return 'indirect', None

    if m.startswith('pop') and re.search(r'\bpc\b', operands):
        return 'return', None

    if m.startswith('ldm') and re.search(r'\bpc\b', operands):
        # Whatever the base register is this is how a function goes back to its caller
        return 'return', None

    if m.startswith('add') and operands.startswith('pc'):
        return 'indirect', None

    if m.startswith('ldr') and operands.startswith('pc'):
        return ('return', None) if '[sp]' in operands else ('indirect', None)

    if m.startswith('mov') and operands.startswith('pc'):
        return ('return', None) if operands.replace(' ', '') == 'pc,lr' else ('indirect', None)

    return None, None


class Checker:
    def __init__(self, syms, strict, max_errors, switchers=()):
        self.switchers = set(switchers)
        self.syms = syms
        self.strict = strict
        self.max_errors = max_errors
        self.errors = 0
        self.instructions = 0
        self.exceptions = {}
        self.mnemonics = set()
        self.unknown_returns = 0    # Exceptions for which the trace could not say where they will return to
        self.stack = []             # Shadow stack of ('call'|'exc', return address)
        self.prev = None            # (addr, size, kind, dest, executed, text)
        self.hook = syms.byname.get('__cyg_profile_func_enter') if syms else None
        self.store = syms.byname.get('calllog_store') if syms else None
        self.sites = []             # Functions that have called the hook, but not yet reached the store
        self.entered = []           # Function entries, in the order they were recorded
        self.unmatched = 0
        self.overflows = 0
        self.lost = 0               # Places where the flow left the image, or could not be followed
        self.unwound = 0            # Returns that went back more than one level of call
        self.stepped = 0            # Exception returns to just after the preferred return address
        self.redirected = 0         # Exception returns to somewhere else entirely
        self.after_indirect = set() # Addresses following indirect branches, where a hand made call returns to
        self.cycles = 0             # Cycle counts with a value
        self.last_cycles = None

    def error(self, lineno, msg):
        self.errors += 1

        if self.errors <= self.max_errors:
            print('  line %d: %s' % (lineno, msg))

    def _arrive(self, lineno, addr, what):
        """Check that arriving at addr is consistent with the previous instruction"""
        p = self.prev

        if p is None:
            return

        paddr, psize, kind, dest, executed, text = p
        fallthrough = paddr + psize

        if kind is None or not executed:
            if addr != fallthrough:
                self.error(lineno, '%s 0x%x does not follow on from [%s]' % (what, addr, text))

        elif kind == 'jump':
            if dest is not None and addr != dest:
                self.error(lineno, '%s 0x%x is not the destination of [%s]' % (what, addr, text))

        elif kind == 'call':
            self.stack.append(('call', fallthrough))

            if dest is not None and addr != dest:
                self.error(lineno, '%s 0x%x is not the destination of [%s]' % (what, addr, text))
            elif dest is None and self.syms and self.syms.function_at(addr) and not self.syms.is_function_start(addr):
                # (A call to somewhere that is not in a function at all is the program's problem, not the decoder's)
                self.error(lineno, '%s 0x%x after [%s] is not the start of a function' % (what, addr, text))

        elif kind == 'return':
            self._returned(lineno, addr, what, text, paddr)

        else:
            # 'indirect' can go anywhere, there is nothing to check it against
            self.after_indirect.add(fallthrough)

    def _returned(self, lineno, addr, what, text, paddr):
        if not self.stack:
            self.unmatched += 1

            if self.strict:
                self.error(lineno, 'Return [%s] with nothing to return to' % text)

            return

        kind, expected = self.stack[-1][:2]

        if addr == expected and kind != 'exc':
            self.stack.pop()
            return

        if kind == 'exc' and expected is None:
            # Taken from somewhere that the trace did not give, so there is nothing to hold this to
            self.stack.pop()
            return

        if kind == 'exc':
            number = self.stack.pop()[2]
            switch = self.syms and self.syms.function_at(paddr) in self.switchers

            if addr == expected and not switch:
                pass
            elif not switch and number not in FAULTS:
                # Only fault handlers and context switchers have any business changing where they go back to
                self.error(lineno, '%s 0x%x after [%s], but the exception was taken from 0x%x' % (what, addr, text, expected))
            elif 0 < addr - expected <= 4 and not switch:
                self.stepped += 1
            else:
                # Could be a different thread altogether, with its own calls in progress
                self.redirected += 1
                self.stack = []
                self.strict = False

            return

        # Going back further than the most recent call is fine, so long as it is to somewhere that was called from
        for i in range(len(self.stack) - 2, -1, -1):
            if self.stack[i][0] == 'exc':
                break

            if self.stack[i][1] == addr:
                del self.stack[i:]
                self.unwound += 1
                return

        # A call can be made without a branch and link, by setting the link register up and jumping
        if addr in self.after_indirect:
            self.unmatched += 1
            return

        self.stack.pop()
        self.error(lineno, '%s 0x%x after [%s], but the return address was 0x%x' % (what, addr, text, expected))

    def instruction(self, lineno, addr, size, mnemonic, operands, executed, text):
        self._arrive(lineno, addr, 'Instruction at')
        self.instructions += 1
        kind, dest = classify(mnemonic, operands)

        if executed or kind is None:
            self.mnemonics.add(mnemonic.split('.')[0])

        if self.hook is not None:
            if kind == 'call' and executed and dest == self.hook:
                self.sites.append(self.syms.function_at(addr) or ('0x%x' % addr))

            if addr == self.store:
                if self.sites:
                    self.entered.append(self.sites.pop())
                elif not self.overflows:
                    self.error(lineno, 'Call log written with no caller identified')

        self.prev = (addr, size, kind, dest, executed, text)

    def exception(self, lineno, number, name, retaddr):
        self.exceptions[name] = self.exceptions.get(name, 0) + 1

        if retaddr == EXC_TAILCHAIN:
            # Tail-chained straight from the previous handler, without going back to what it interrupted. The
            # entry already on the shadow stack for that is still where we will end up, so leave things alone.
            if self.prev is not None and self.prev[2] != 'return':
                self.error(lineno, 'Tail-chained exception, but not from a return [%s]' % self.prev[5])

            self.prev = None
            return

        if retaddr is None:
            # ETMv3, taken straight after an indirect branch; the trace never says where that went. Wherever it
            # was is where the handler will go back to, and that is all that can be said.
            p = self.prev

            if p is not None and not (p[4] and (p[2] in ('return', 'indirect') or (p[2] in ('jump', 'call') and p[3] is None))):
                self.error(lineno, 'Exception with no return address, but not after an indirect branch [%s]' % p[5])

            if p is not None and p[2] == 'return' and self.stack and self.stack[-1][0] == 'call':
                # That return happened, whatever its destination
                self.stack.pop()

            self.prev = None
            self.unknown_returns += 1
            self.stack.append(('exc', None, number))
            return

        # The preferred return address is where the flow had reached when the exception was taken
        self._arrive(lineno, retaddr, 'Exception return address')
        self.prev = None

        if number != EXC_DEBUG_HALT:
            self.stack.append(('exc', retaddr, number))

    def discontinuity(self):
        self.prev = None

    def overflow(self):
        """Trace was lost; calls and returns we never saw mean the shadow stack is no longer to be trusted"""
        self.overflows += 1
        self.prev = None
        self.stack = []
        self.sites = []
        self.strict = False

    def flow_lost(self):
        """Flow went somewhere that could not be followed; as for an overflow, calls and returns will have been missed"""
        self.lost += 1
        self.prev = None
        self.stack = []
        self.sites = []
        self.strict = False

    def run(self, filename):
        with open(filename, errors='replace') as f:
            for lineno, line in enumerate(f, 1):
                line = line.rstrip('\r\n')

                if 'ASSEMBLY NOT FOUND' in line:
                    self.flow_lost()
                    continue

                if line.startswith('====='):
                    m = EXC_RE.match(line)

                    if m:
                        self.exception(lineno, int(m.group(1)), m.group(2), int(m.group(4), 16))
                    elif EXC_UNKNOWN_RE.match(line):
                        m = EXC_UNKNOWN_RE.match(line)
                        self.exception(lineno, int(m.group(1)), m.group(2), None)
                    elif 'Exception Exit' in line:
                        pass
                    elif 'Overflow' in line:
                        self.overflow()
                    elif 'No code at this address' in line:
                        # Already counted, when the address concerned was reported
                        self.discontinuity()
                    elif 'Flow not known' in line:
                        self.flow_lost()
                    else:
                        self.discontinuity()

                    continue

                m = CYCLES_RE.match(line)

                if m:
                    # The count is cumulative, so can only go up, until something makes it unknown
                    if m.group(1) == 'unknown':
                        self.last_cycles = None
                    else:
                        n = int(m.group(1))
                        self.cycles += 1

                        if self.last_cycles is not None and n < self.last_cycles:
                            self.error(lineno, 'Cycle count went backwards, from %d to %d' % (self.last_cycles, n))

                        self.last_cycles = n

                    continue

                m = ASM_RE.match(line)

                if m:
                    self.instruction(lineno, int(m.group(2), 16), 4 if m.group(4) else 2, m.group(5), m.group(6),
                                     not m.group(1), line.strip())


def make_calls(binfile, syms):
    with open(binfile, 'rb') as f:
        data = f.read()

    for (addr,) in struct.iter_unpack('<I', data[:len(data) & ~3]):
        print(syms.function_at(addr & ~1) or ('0x%x' % addr))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('report', nargs='?', help='orbmortem report file to check')
    ap.add_argument('--sym', help="'nm -n -S' output for the image the report is about")
    ap.add_argument('--calls', help='Function entry log recorded by the target, one name per line')
    ap.add_argument('--expect', help='Comma separated list of mnemonics that must have been executed')
    ap.add_argument('--expect-exceptions', help='Comma separated list of exception names that must have been taken')
    ap.add_argument('--min-instructions', type=int, default=1, help='Fewest instructions an acceptable report can have')
    ap.add_argument('--max-overflows', type=int, default=0, help='Number of trace overflows to tolerate')
    ap.add_argument('--max-lost', type=int, default=0,
                    help='Number of times the flow may leave the image, or otherwise be unable to be followed')
    ap.add_argument('--switcher', action='append', default=[], metavar='FUNCTION',
                    help='Exception handler that switches between threads, so that what it returns to has a call stack '
                         'of its own. May be repeated.')
    ap.add_argument('--min-cycle-counts', type=int, default=0, help='Fewest cycle counts, with values, that must be reported')
    ap.add_argument('--max-loss', type=float, default=10, help='Percentage of function entries that may be lost to overflows')
    ap.add_argument('--strict', action='store_true', help='The trace starts with an empty call stack, so every return must be matched')
    ap.add_argument('--max-errors', type=int, default=20, help='Number of errors to print in detail')
    ap.add_argument('--make-calls', metavar='BINFILE', help='Convert a dump of callLog[] to names on stdout, and exit')
    args = ap.parse_args()

    syms = Symbols(args.sym) if args.sym else None

    if args.make_calls:
        if not syms:
            ap.error('--make-calls needs --sym')

        make_calls(args.make_calls, syms)
        return 0

    if not args.report:
        ap.error('No report file given')

    c = Checker(syms, args.strict, args.max_errors, args.switcher)
    c.run(args.report)

    if c.instructions < args.min_instructions:
        c.error(0, 'Only %d instructions in the report, expected at least %d' % (c.instructions, args.min_instructions))

    for want in filter(None, (args.expect or '').split(',')):
        if want not in c.mnemonics:
            c.error(0, "No '%s' instruction was seen to execute" % want)

    for want in filter(None, (args.expect_exceptions or '').split(',')):
        if want not in c.exceptions:
            c.error(0, "No '%s' exception was seen" % want)

    if args.calls:
        with open(args.calls) as f:
            expected = [l.strip() for l in f if l.strip()]

        if c.overflows or c.lost:
            # Trace was lost in places, so the best that can be asked is that everything that was seen
            # happened, and in the right order
            it = iter(expected)
            missing = next((i for i, e in enumerate(c.entered) if not any(e == x for x in it)), None)

            if missing is not None:
                c.error(0, 'Function entry %d [%s] in the report is out of order with those the target recorded' %
                        (missing, c.entered[missing]))
            elif len(c.entered) < len(expected) * (1 - args.max_loss / 100.0):
                c.error(0, 'Only %d of the %d function entries the target recorded are in the report' %
                        (len(c.entered), len(expected)))
        elif c.entered != expected:
            n = next((i for i, (a, b) in enumerate(zip(c.entered, expected)) if a != b), min(len(c.entered), len(expected)))
            c.error(0, 'Function entries differ from those the target recorded (report has %d, target %d), first at entry %d: '
                    'report [%s] target [%s]' % (len(c.entered), len(expected), n,
                                                 ' '.join(c.entered[max(0, n - 2):n + 3]), ' '.join(expected[max(0, n - 2):n + 3])))

    if c.overflows > args.max_overflows:
        c.error(0, '%d trace overflows, at most %d allowed' % (c.overflows, args.max_overflows))

    if c.cycles < args.min_cycle_counts:
        c.error(0, 'Only %d cycle counts with values in the report, expected at least %d' % (c.cycles, args.min_cycle_counts))

    if c.lost > args.max_lost:
        c.error(0, 'Flow could not be followed in %d places, at most %d allowed' % (c.lost, args.max_lost))

    print('%s: %d instructions, %d function entries, exceptions %s, %d overflows, %d flow losses, %d unmatched returns, '
          '%d multi-level returns, %d/%d exception returns stepped/redirected, %d errors' %
          (args.report, c.instructions, len(c.entered),
           ', '.join('%s x%d' % kv for kv in sorted(c.exceptions.items())) or 'none', c.overflows, c.lost, c.unmatched,
           c.unwound, c.stepped, c.redirected, c.errors))

    return 1 if c.errors else 0


if __name__ == '__main__':
    sys.exit(main())
