"""Pure-stdlib PNG encoder for atari800 indexed frames (shared by MCP and tools)."""
import struct, zlib


def _chunk(tag: bytes, data: bytes) -> bytes:
    body = tag + data
    return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)


def indexed_png(pixels: bytes, width: int, height: int, palette_rgb: bytes, scale: int = 1) -> bytes:
    """8-bit palette PNG. pixels = width*height palette indexes; palette_rgb = 768 bytes."""
    assert len(pixels) == width * height and len(palette_rgb) == 768
    if scale > 1:  # nearest-neighbour integer upscale
        rows = []
        for y in range(height):
            row = b"".join(bytes([p]) * scale for p in pixels[y * width:(y + 1) * width])
            rows.extend([row] * scale)
        width, height = width * scale, height * scale
    else:
        rows = [pixels[y * width:(y + 1) * width] for y in range(height)]
    raw = b"".join(b"\x00" + r for r in rows)  # filter type 0 per scanline
    return (b"\x89PNG\r\n\x1a\n"
            + _chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 3, 0, 0, 0))
            + _chunk(b"PLTE", palette_rgb)
            + _chunk(b"IDAT", zlib.compress(raw, 6))
            + _chunk(b"IEND", b""))
