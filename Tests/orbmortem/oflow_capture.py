#!/usr/bin/env python3
"""
Record the ORBFLOW stream from a running orbuculum into a file, until killed.

The result is the same thing 'orbuculum -o' would write, but the recording can be started
and stopped without disturbing the connection between orbuculum and the probe.
"""

import signal
import socket
import sys


def main():
    if len(sys.argv) != 4:
        print('Usage: %s <host> <port> <outfile>' % sys.argv[0])
        return 1

    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))

    with socket.create_connection((sys.argv[1], int(sys.argv[2]))) as s, open(sys.argv[3], 'wb', buffering=0) as f:
        while True:
            d = s.recv(65536)

            if not d:
                return 0

            f.write(d)


if __name__ == '__main__':
    sys.exit(main())
