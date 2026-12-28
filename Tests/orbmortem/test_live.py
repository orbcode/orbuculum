#!/usr/bin/env python3
"""
Run the interactive orbmortem against a live feed from orbuculum while a target is traced, and save what it shows.

orbmortem is started (on a pseudo terminal) when the file given with --arm appears, and is expected to have a
connection by the time the file given with --ready has been written, which is what the caller waits for before it
lets the target go. Once the trace stops arriving orbmortem shows what it got; that is saved to <save>.report and
<save>.trace, and orbmortem is told to leave. Checking the report is for the caller to do.
"""

import argparse
import os
import sys
import time

from test_ui import Session, SHOWN

HERE = os.path.dirname(os.path.abspath(__file__))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--orbmortem', required=True)
    ap.add_argument('--elf', required=True)
    ap.add_argument('--protocol', default='ETM4')
    ap.add_argument('--server', default='localhost:3402', help='Where orbuculum is serving ORBFLOW')
    ap.add_argument('--spec-depth', type=int, default=0)
    ap.add_argument('--arm', required=True, help='Start when this file appears')
    ap.add_argument('--ready', required=True, help='File to write once orbmortem is up')
    ap.add_argument('--save', required=True, help='Where to have orbmortem save to (it adds .report and .trace)')
    ap.add_argument('--timeout', type=float, default=120, help='How long to wait for a trace to be shown')
    args = ap.parse_args()

    end = time.time() + args.timeout

    while not os.path.exists(args.arm):
        if time.time() > end:
            print('Never told to start')
            return 1

        time.sleep(0.05)

    cmd = [os.path.abspath(args.orbmortem), '-M', '-P', args.protocol, '-e', os.path.abspath(args.elf),
           '-p', 'OFLOW', '-s', args.server]

    if args.spec_depth:
        cmd += ['-S', str(args.spec_depth)]

    for f in (args.save + '.report', args.save + '.trace'):
        if os.path.exists(f):
            os.unlink(f)

    # From the image source directory, so that the source files can be found
    s = Session(cmd, os.path.join(HERE, 'target'))
    s.drain(0.3, 1.5)
    errors = []

    if not s.alive():
        print('orbmortem did not start')
        return 1

    with open(args.ready, 'w') as f:
        f.write('%d\n' % s.pid)

    if not s.wait_for(SHOWN, args.timeout):
        errors.append('No decoded trace was shown')
    else:
        s.drain(0.3, 2)

        for _ in range(5):
            s.send('left')

            if s.press_and_see('s', b'Save Filename', 10):
                break
        else:
            errors.append('No prompt for a filename to save to')

        s.send(*os.path.abspath(args.save), 'enter')
        end = time.time() + 60

        while time.time() < end and s.alive() and not (os.path.exists(args.save + '.report') and os.path.exists(args.save + '.trace')):
            s.drain(0.1, 0.3)

        s.drain(0.3, 2)

        if not os.path.exists(args.save + '.report'):
            errors.append('No report was saved')

    status = None

    for _ in range(5):
        s.send('q')
        status = s.wait(10, kill=False)

        if status is not None:
            break
    else:
        status = s.wait(1)

    if status is None:
        errors.append('Did not exit when asked to')
    elif not os.WIFEXITED(status) or os.WEXITSTATUS(status):
        errors.append('Exit status %s' % (os.WEXITSTATUS(status) if os.WIFEXITED(status) else 'signal %d' % os.WTERMSIG(status)))

    for e in errors:
        print('  ' + e)

    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
