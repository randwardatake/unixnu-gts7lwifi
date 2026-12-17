"""G7S1 framing used by the gts7lwifi USB shell.

Mirrors kernel/Gts7UsbFrame.c exactly:

    0..3   magic b"G7S1"
    4      type
    5      flags
    6..7   payload length, little endian
    8..    payload
    ...    CRC-32/IEEE over everything before it, little endian

Standard library only so it runs on macOS and Linux.
"""

import zlib

MAGIC = b"G7S1"
HEADER_LEN = 8
CRC_LEN = 4
MAX_PAYLOAD = 64
MAX_FRAME = HEADER_LEN + MAX_PAYLOAD + CRC_LEN

TYPE_DATA = 1        # host -> device
TYPE_DATA_OUT = 2    # device -> host
TYPE_RESET = 4       # host -> device
TYPE_CLOSE = 5       # host -> device
TYPE_STATUS = 6      # device -> host


def crc32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def encode(frame_type: int, payload: bytes = b"", flags: int = 0) -> bytes:
    if len(payload) > MAX_PAYLOAD:
        raise ValueError("payload too large")
    head = MAGIC + bytes((frame_type & 0xFF, flags & 0xFF)) + \
        len(payload).to_bytes(2, "little")
    body = head + payload
    return body + crc32(body).to_bytes(4, "little")


class Demux:
    """Incremental stream splitter: console bytes out, G7S1 frames out."""

    def __init__(self):
        self._frame = bytearray()
        self._magic = bytearray()
        self._need = 0

    def feed(self, data: bytes):
        console = bytearray()
        frames = []
        for b in data:
            if not self._frame:
                if b == MAGIC[len(self._magic)]:
                    self._magic.append(b)
                    if len(self._magic) == len(MAGIC):
                        self._frame = bytearray(self._magic)
                        self._magic.clear()
                    continue
                console += self._magic
                self._magic.clear()
                if b == MAGIC[0]:
                    self._magic.append(b)
                    continue
                console.append(b)
                continue

            self._frame.append(b)
            if len(self._frame) == HEADER_LEN:
                length = int.from_bytes(self._frame[6:8], "little")
                if length > MAX_PAYLOAD:
                    self._frame.clear()
                    self._need = 0
                    continue
                self._need = HEADER_LEN + length + CRC_LEN
            if self._need and len(self._frame) == self._need:
                want = int.from_bytes(self._frame[-CRC_LEN:], "little")
                if crc32(bytes(self._frame[:-CRC_LEN])) == want:
                    frames.append((self._frame[4], self._frame[5],
                                   bytes(self._frame[HEADER_LEN:-CRC_LEN])))
                self._frame.clear()
                self._need = 0
        return bytes(console), frames
