import struct
import zlib

_SIGNATURE = b"\x89PNG\r\n\x1a\n"
_COLOUR_CHUNKS = frozenset({b"sRGB", b"iCCP", b"cHRM", b"gAMA"})
_LINEAR_GAMMA = 100000


def _chunk(kind: bytes, payload: bytes) -> bytes:
    crc = zlib.crc32(kind + payload) & 0xFFFFFFFF
    return struct.pack(">I", len(payload)) + kind + payload + struct.pack(">I", crc)


def mark_png_linear(path: str) -> None:
    """Rewrite a PNG to read as linear data: WolvenKit's gAMA of 1.0 in place of any colour profile"""
    with open(path, "rb") as stream:
        data = stream.read()
    if data[:8] != _SIGNATURE:
        raise ValueError(f"{path} is not a PNG")
    parts, offset = [_SIGNATURE], 8
    while offset < len(data):
        if offset + 12 > len(data):
            raise ValueError(f"{path} ends inside a chunk")
        (length,) = struct.unpack(">I", data[offset : offset + 4])
        kind = data[offset + 4 : offset + 8]
        end = offset + 12 + length
        if end > len(data):
            raise ValueError(f"{path} ends inside its {kind!r} chunk")
        if kind not in _COLOUR_CHUNKS:
            parts.append(data[offset:end])
        if kind == b"IHDR":
            parts.append(_chunk(b"gAMA", struct.pack(">I", _LINEAR_GAMMA)))
        offset = end
    with open(path, "wb") as stream:
        stream.write(b"".join(parts))
