#!/usr/bin/env python3
"""Host test for host/gts7usb_proto.py (must match kernel/Gts7UsbFrame.c)."""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "host"))
import gts7usb_proto as p  # noqa: E402


def main():
    frame = p.encode(p.TYPE_DATA, b"hello")
    assert len(frame) == p.HEADER_LEN + 5 + p.CRC_LEN
    assert frame[:4] == b"G7S1"
    assert int.from_bytes(frame[-4:], "little") == p.crc32(frame[:-4])

    d = p.Demux()
    console, frames = d.feed(frame)
    assert console == b""
    assert frames == [(p.TYPE_DATA, 0, b"hello")]

    d = p.Demux()
    seen = []
    for b in frame:
        console, frames = d.feed(bytes([b]))
        assert console == b""
        seen += frames
    assert seen == [(p.TYPE_DATA, 0, b"hello")]

    text = b"SXNU1 0011223344556677 00000001 PING 0badc0de\n"
    frame2 = p.encode(p.TYPE_DATA_OUT, b"x")
    d = p.Demux()
    console, frames = d.feed(text[:10] + frame2 + text[10:])
    assert console == text
    assert frames == [(p.TYPE_DATA_OUT, 0, b"x")]

    bad = bytearray(p.encode(p.TYPE_DATA, b"1234"))
    bad[-1] ^= 0xFF
    d = p.Demux()
    console, frames = d.feed(bytes(bad))
    assert frames == []
    print("test_proto: ok")


if __name__ == "__main__":
    main()
