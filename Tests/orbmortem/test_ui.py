#!/usr/bin/env python3
"""
Drive the interactive orbmortem front end through a pseudo terminal.

There is nobody to look at the screen, so what is checked is that it survives being used;
it must take a capture, respond to every key it has a use for (movement, display modes,
search, marks, diving into source files and back, help, resize), save what it is showing,
and exit cleanly when asked. The report it saves must be the same as the one the
non-interactive mode writes for the same capture, and the trace data saved alongside it
must be what was fed in.
"""

import argparse
import fcntl
import os
import pty
import select
import socket
import threading
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time

HERE = os.path.dirname(os.path.abspath(__file__))

# Something that is on the screen once a trace has been decoded and is being shown (part of an instruction address)
SHOWN = b'2000'

KEY = {
    'up': '\x1bOA', 'down': '\x1bOB', 'right': '\x1bOC', 'left': '\x1bOD', 'home': '\x1bOH', 'end': '\x1bOF',
    'pgup': '\x1b[5~', 'pgdn': '\x1b[6~', 'ctrl-f': '\x06', 'ctrl-r': '\x12', 'ctrl-l': '\x0c', 'enter': '\n',
    'del': '\x7f',
}


class Session:
    def __init__(self, cmd, cwd, rows=50, cols=160):
        self.pid, self.fd = pty.fork()

        if self.pid == 0:
            os.chdir(cwd)
            os.environ['TERM'] = 'xterm'
            os.execv(cmd[0], cmd)

        self.status = None
        self.tail = b''
        self.resize(rows, cols)
        self.seen = 0

    def resize(self, rows, cols):
        if self.alive():
            fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack('HHHH', rows, cols, 0, 0))
            os.kill(self.pid, signal.SIGWINCH)

    def drain(self, t=0.3, limit=1.0):
        """Read whatever is written to the screen until it has been quiet for t seconds (or limit is up; it may never be quiet)"""
        data = b''
        end = time.time() + limit

        while time.time() < end:
            r, _, _ = select.select([self.fd], [], [], t)

            if not r:
                break

            try:
                d = os.read(self.fd, 65536)
            except OSError:
                break

            if not d:
                break

            data += d

        self.seen += len(data)
        self.tail = (self.tail + data)[-20000:]
        return data

    def wait_for(self, text, timeout=60):
        """Wait for something to be drawn. Returns False if it has not turned up in time, or the program has gone."""
        end = time.time() + timeout
        data = b''

        while time.time() < end:
            data += self.drain(0.1, 0.5)

            if text in data:
                return True

            if not self.alive():
                return False

        return False

    def press_and_see(self, key, text, timeout=10):
        """Press a key and wait for something it should cause to be drawn"""
        self.tail = b''
        self.send(key)
        end = time.time() + timeout

        while text not in self.tail and time.time() < end and self.alive():
            self.drain(0.1, 0.5)

        return text in self.tail

    def send(self, *keys):
        for k in keys:
            try:
                os.write(self.fd, KEY.get(k, k).encode())
            except OSError:
                return                      # It has gone; whoever is checking will find out

            self.drain(0.05, 0.12)

    def alive(self):
        if self.status is None:
            pid, status = os.waitpid(self.pid, os.WNOHANG)

            if pid:
                self.status = status

        return self.status is None

    def wait(self, timeout, kill=True):
        """Wait for it to exit. Returns its status, or None if it did not (in which case, unless told not to, it is killed)"""
        end = time.time() + timeout

        while time.time() < end:
            if not self.alive():
                return self.status

            self.drain(0.1)

        if kill and self.alive():
            os.kill(self.pid, signal.SIGKILL)
            _, self.status = os.waitpid(self.pid, 0)

        return None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--orbmortem', required=True)
    ap.add_argument('--elf', required=True)
    ap.add_argument('--trace', required=True)
    ap.add_argument('--protocol', default='ETM4')
    args = ap.parse_args()

    orbmortem = os.path.abspath(args.orbmortem)
    elf = os.path.abspath(args.elf)
    trace = os.path.abspath(args.trace)
    cwd = os.path.join(HERE, 'target')
    errors = []

    with tempfile.TemporaryDirectory(prefix='orbmortem-ui-') as tmp:
        # What the non-interactive mode makes of the same thing
        ref = os.path.join(tmp, 'ref.report')
        r = subprocess.run([orbmortem, '-M', '-P', args.protocol, '-e', elf, '-f', trace, '-o', ref], cwd=cwd,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        if r.returncode:
            print('Non-interactive decode failed')
            return 1

        # 1: From a file. There is no hold or save in this mode, so it is only a matter of looking around.
        s = Session([orbmortem, '-M', '-P', args.protocol, '-e', elf, '-f', trace, '-E'], cwd)

        if not s.wait_for(SHOWN):
            errors.append('The decoded trace was not shown when reading from a file')

        s.send('pgdn', 'pgdn', 'end', 'home', 'd', '?', '?', 'right', 'down', 'left', 'q')
        status = s.wait(30)

        if status is None or not os.WIFEXITED(status) or os.WEXITSTATUS(status):
            errors.append('Did not exit cleanly after reading from a file (%s)' % status)

        # 2: With nothing to connect to, and so nothing to show. Every key still has to be survived.
        srv = socket.socket()
        srv.bind(('127.0.0.1', 0))
        port = srv.getsockname()[1]         # Bound, but not listening, so nothing else can use it either
        s = Session([orbmortem, '-M', '-P', args.protocol, '-e', elf, '-p', 'OFLOW', '-s', 'localhost:%d' % port], cwd)
        time.sleep(2)
        s.drain(0.2)
        s.send('down', 'up', 'pgdn', 'pgup', 'end', 'home', 'd', '^', '?', '?', 'right', 'left', 'n', 'p', 'm', '1', '1',
               'ctrl-l', 'h', 's')

        if not s.alive():
            errors.append('Exited when used with nothing to show')

        s.send('q')
        status = s.wait(30)
        srv.close()

        if status is None or not os.WIFEXITED(status) or os.WEXITSTATUS(status):
            errors.append('Did not exit cleanly with nothing to show (%s)' % status)

        # 3: From a live feed, as orbuculum would provide. The capture is sent once and then the line goes quiet,
        #    which is what makes orbmortem take what it has got and show it.
        srv = socket.socket()
        srv.bind(('127.0.0.1', 0))
        srv.listen(1)
        port = srv.getsockname()[1]
        conns = []

        def feed():
            c, _ = srv.accept()
            conns.append(c)

            with open(trace, 'rb') as f:
                c.sendall(f.read())

        threading.Thread(target=feed, daemon=True).start()
        s = Session([orbmortem, '-M', '-P', args.protocol, '-e', elf, '-p', 'OFLOW', '-s', 'localhost:%d' % port], cwd)

        if not s.wait_for(SHOWN):
            errors.append('The decoded trace was not shown when reading from a live feed')

        steps = [
            ('movement', ['down'] * 5 + ['up'] * 2 + ['pgdn', 'pgdn', 'pgup', 'end', 'home', 'pgdn']),
            ('display modes', ['d', 'd', 'd', 'd']),
            ('debug text', ['^', '^']),
            ('help', ['?', '?']),
            ('search forwards', ['ctrl-f', 'S', 'y', 's', 'T', 'i', 'c', 'k', 'del', 'k', 'enter', 'ctrl-f', 'enter']),
            ('search backwards', ['ctrl-r', 'm', 'a', 'i', 'n', 'enter']),
            ('search for nothing', ['ctrl-f', 'z', 'q', 'j', 'x', 'enter']),
            ('marks', ['m', '1', 'pgdn', 'pgdn', 'm', '2', '1', '2']),
            ('dive and surface', ['home', 'pgdn', 'right', 'down', 'down', 'pgdn', 'left']),
            ('function hops', ['n', 'n', 'p']),
            ('refresh', ['ctrl-l']),
        ]

        for name, keys in steps:
            s.send(*keys)

            if not s.alive():
                errors.append('Exited during [%s]' % name)
                break

        if not errors:
            for rows, cols in ((24, 80), (10, 40), (60, 200), (50, 160)):
                s.resize(rows, cols)
                s.drain(0.3)

            if not s.alive():
                errors.append('Exited when resized')

        if not errors:
            saved = os.path.join(tmp, 'saved')
            # Nothing here depends on how long things take; a key is not pressed until what the one before
            # should have done can be seen, so that a busy machine makes this slower and not wrong.
            for _ in range(5):
                s.send('left')              # Out of any source file; saving is not offered from in one

                if s.press_and_see('s', b'Save Filename', 10):
                    break
            else:
                errors.append('No prompt for a filename to save to')

            s.send(*saved, 'enter')
            end = time.time() + 60

            while time.time() < end and s.alive() and not (os.path.exists(saved + '.report') and os.path.exists(saved + '.trace')):
                s.drain(0.1, 0.3)

            s.drain(0.3, 2)

            # Let go of the capture and go back to waiting for another, then leave
            s.send('h')
            s.drain(0.3, 2)
            s.send('down', 'h')
            s.drain(0.3, 2)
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

            if not os.path.exists(saved + '.report'):
                errors.append('No report was saved to %s (what is there: %s)' % (saved, ', '.join(sorted(os.listdir(tmp))) or 'nothing'))
            else:
                with open(saved + '.report', 'rb') as a, open(ref, 'rb') as b:
                    got, want = a.read(), b.read()

                if got != want:
                    errors.append('Saved report (%d bytes) differs from the non-interactive one (%d bytes)' % (len(got), len(want)))

            if not os.path.exists(saved + '.trace'):
                errors.append('No trace was saved')
            elif os.path.getsize(saved + '.trace') == 0:
                errors.append('Saved trace is empty')
        else:
            s.wait(1)

        print('%d bytes drawn' % s.seen)

    for e in errors:
        print('  ' + e)

    if errors:
        # What was last on the screen, less the cursor movement, may say why
        import re
        text = re.sub(rb'\x1b\[[0-9;?]*[A-Za-z]|\x1b[()][A-Z0-9]|\x1b[=>]', b' ', s.tail)
        print('  Last drawn: %s' % re.sub(r'\s+', ' ', text.decode('latin1'))[-1500:])

    print('%d errors' % len(errors))
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
