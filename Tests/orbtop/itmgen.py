#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
Make streams of Instrumentation Trace Macrocell (ITM) packets for the orbtop tests.

A stream is what the target would send with periodic Program Counter (PC) sampling switched on; a
synchronisation packet, then a packet for each sample, with timestamps at the end to flush the last of
them through. Exception trace, event counter and overflow packets can be mixed in. A stream can be left
bare, which is how it comes out of the Serial Wire Output pin, or wrapped in the frames of the Orbuculum
flow protocol (OFLOW), which is how orbuculum hands it on.
"""

import struct

SYNC = bytes([0, 0, 0, 0, 0, 0x80])
TIMESTAMP = bytes([0x10])
OVERFLOW = bytes([0x70])

EXC_ENTER = 1
EXC_EXIT = 2
EXC_RESUME = 3


def sample(pc):
    """Periodic PC sample packet (hardware source, discriminator 2, four bytes of payload)"""
    return bytes([0x17]) + struct.pack('<I', pc)


def sleep():
    """The form of the PC sample packet that says the processor was asleep"""
    return bytes([0x15, 0])


def software(channel, value):
    """Software source packet of four bytes, which is what a write of a word to a stimulus port makes"""
    return bytes([(channel << 3) | 3]) + struct.pack('<I', value & 0xffffffff)


def exception(number, what):
    """Exception trace packet; what is one of EXC_ENTER, EXC_EXIT and EXC_RESUME"""
    return bytes([0x0e, number & 0xff, ((number >> 8) & 1) | (what << 4)])


def event(flags):
    """Event counter packet; flags has a bit for each of the counters that wrapped"""
    return bytes([0x05, flags & 0x3f])


def timestamp(ticks):
    """Local timestamp packet for a number of ticks since the last one"""
    if 0 < ticks < 7:
        return bytes([ticks << 4])

    out = bytearray([0xc0])

    while True:
        b = ticks & 0x7f
        ticks >>= 7
        out.append(b | (0x80 if ticks else 0))

        if not ticks:
            return bytes(out)


def stream(items):
    """
    items is a sequence, each one of which is an address for a PC sample, None for a sample taken while
    asleep, or bytes for a packet that was made with one of the functions above.
    """
    out = bytearray(SYNC)

    for s in items:
        out += sleep() if s is None else s if isinstance(s, (bytes, bytearray)) else sample(s)

    return bytes(out + TIMESTAMP * 4)


def _cobs(data):
    out = bytearray()
    block = bytearray()

    for b in data:
        if b:
            block.append(b)

            if len(block) == 254:
                out += bytes([255]) + block
                block = bytearray()
        else:
            out += bytes([len(block) + 1]) + block
            block = bytearray()

    return bytes(out + bytes([len(block) + 1]) + block)


def oflow(data, tag=1, chunk=200):
    """Wrap a stream in OFLOW frames; a tag, the data and a byte that makes the sum of them zero, stuffed so
    that there are no zeroes in it, and then a zero to end it"""
    out = bytearray()

    for i in range(0, len(data), chunk):
        body = bytes([tag]) + data[i:i + chunk]
        body += bytes([(256 - sum(body)) & 0xff])
        out += _cobs(body) + b'\0'

    return bytes(out)
