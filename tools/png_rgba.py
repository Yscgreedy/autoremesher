"""Shared standard-library RGBA8 PNG I/O for bake fixtures and emitted atlases."""

import struct
import zlib


def png_chunk(kind, payload):
    return (struct.pack(">I", len(payload)) + kind + payload
            + struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF))


def make_png(width, height, pixel):
    """RGBA8 PNG from a pixel(x, y) -> (r, g, b, a) callable."""
    rows = bytearray()
    for y in range(height):
        rows.append(0)
        for x in range(width):
            rows += bytes(pixel(x, y))
    return (b"\x89PNG\r\n\x1a\n"
            + png_chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0))
            + png_chunk(b"IDAT", zlib.compress(bytes(rows), 9))
            + png_chunk(b"IEND", b""))


class UnsupportedPng(ValueError):
    """The image is outside the emitted non-interlaced RGBA8 subset."""


def read_png_rgba(data):
    """Decode the RGBA8 PNG stb_image_write produces (all five filter types)."""
    if not data.startswith(b"\x89PNG\r\n\x1a\n"):
        raise UnsupportedPng("not a PNG")
    offset = 8
    width = height = None
    compressed = bytearray()
    ended = False
    while offset < len(data):
        if offset + 12 > len(data):
            raise ValueError("truncated PNG chunk header")
        length, kind = struct.unpack_from(">I4s", data, offset)
        start = offset + 8
        end = start + length
        if end + 4 > len(data):
            raise ValueError("PNG chunk exceeds image bounds")
        payload = data[start:end]
        checksum, = struct.unpack_from(">I", data, end)
        if zlib.crc32(payload, zlib.crc32(kind)) != checksum:
            raise ValueError("PNG %s CRC mismatch" % kind.decode("ascii", errors="replace"))
        if offset == 8 and kind != b"IHDR":
            raise ValueError("PNG must start with IHDR")
        offset = end + 4
        if kind == b"IHDR":
            if width is not None or length != 13:
                raise ValueError("invalid PNG IHDR")
            width, height, depth, colour, compression, filter_method, interlace = struct.unpack(">IIBBBBB", payload)
            if not width or not height:
                raise ValueError("zero PNG image dimension")
            if depth != 8 or colour != 6 or interlace != 0 or compression != 0 or filter_method != 0:
                raise UnsupportedPng("expected non-interlaced RGBA8 PNG with standard compression and filtering")
        elif kind == b"IDAT":
            compressed += payload
        elif kind == b"IEND":
            if length or offset != len(data):
                raise ValueError("invalid PNG IEND")
            ended = True
            break
        elif not kind[0] & 0x20:
            raise UnsupportedPng("unsupported critical PNG chunk")
    if width is None or not compressed or not ended:
        raise ValueError("PNG is missing IHDR, IDAT, or IEND")
    stride = width * 4
    expected_size = height * (stride + 1)
    inflate = zlib.decompressobj()
    raw = inflate.decompress(compressed, expected_size + 1)
    if len(raw) != expected_size or not inflate.eof or inflate.unused_data:
        raise ValueError("invalid PNG scanline size")
    previous = bytearray(stride)
    pixels = bytearray()
    position = 0
    for _row in range(height):
        filter_type = raw[position]
        if filter_type > 4:
            raise ValueError("invalid PNG row filter")
        position += 1
        line = bytearray(raw[position:position + stride])
        position += stride
        for index in range(stride):
            left = line[index - 4] if index >= 4 else 0
            up = previous[index]
            corner = previous[index - 4] if index >= 4 else 0
            if filter_type == 1:
                line[index] = (line[index] + left) & 0xFF
            elif filter_type == 2:
                line[index] = (line[index] + up) & 0xFF
            elif filter_type == 3:
                line[index] = (line[index] + ((left + up) >> 1)) & 0xFF
            elif filter_type == 4:
                estimate = left + up - corner
                distance_left = abs(estimate - left)
                distance_up = abs(estimate - up)
                distance_corner = abs(estimate - corner)
                if distance_left <= distance_up and distance_left <= distance_corner:
                    predictor = left
                elif distance_up <= distance_corner:
                    predictor = up
                else:
                    predictor = corner
                line[index] = (line[index] + predictor) & 0xFF
        pixels += line
        previous = line
    return width, height, bytes(pixels)
