"""Generate a small Bayer DNG with a defective pixel and an optical warp."""

import sys
from pathlib import Path
from struct import pack


def opcode(code, payload):
    return pack(">5I", 1, code, 0x01030000, 0, len(payload)) + payload


def write_fixture(path):
    width = height = 64
    pixels = [64 + (x // 8) * 112 + (y // 8) * 16 for y in range(height) for x in range(width)]
    pixels[32 * width + 32] = 0
    samples = pack(f"<{len(pixels)}H", *pixels)
    fields = {}

    def numeric(tag, kind, fmt, *values):
        fields[tag] = kind, len(values), pack("<" + fmt, *values)

    def byte_array(tag, kind, value):
        fields[tag] = kind, len(value), value

    for tag, value in ((256, width), (257, height), (273, 0), (278, height), (279, len(samples))):
        numeric(tag, 4, "I", value)
    for tag, value in ((258, 16), (259, 1), (262, 32803), (277, 1), (284, 1),
                       (50711, 1), (50714, 64), (50717, 1023), (50778, 21)):
        numeric(tag, 3, "H", value)
    numeric(33421, 3, "2H", 2, 2)
    byte_array(33422, 1, bytes((0, 1, 1, 2)))
    byte_array(50706, 1, bytes((1, 4, 0, 0)))
    byte_array(50707, 1, bytes((1, 3, 0, 0)))
    byte_array(50708, 2, b"Synthetic Bayer DNG\0")
    fields[50721] = 10, 9, pack("<18i", *(v for i in range(9) for v in (int(i % 4 == 0), 1)))
    fields[50728] = 5, 3, pack("<6I", *([1] * 6))
    byte_array(51008, 7, opcode(4, pack(">2I", 0, 0)))
    byte_array(51022, 7, opcode(1, pack(">I8d", 1, .95, .02, 0, 0, 0, 0, .5, .5)))

    data_start = 8 + 2 + 12 * len(fields) + 4
    sample_start = data_start + sum(len(value) + len(value) % 2 for _, _, value in fields.values()
                                    if len(value) > 4)
    numeric(273, 4, "I", sample_start)
    entries, data = bytearray(), bytearray()
    for tag, (kind, count, value) in sorted(fields.items()):
        entries += pack("<HHI", tag, kind, count)
        if len(value) <= 4:
            entries += value.ljust(4, b"\0")
        else:
            entries += pack("<I", data_start + len(data))
            data += value + b"\0" * (len(value) % 2)
    path.write_bytes(b"II*\0" + pack("<IH", 8, len(fields)) + entries + b"\0" * 4 + data + samples)


if __name__ == "__main__":
    write_fixture(Path(sys.argv[1]))
