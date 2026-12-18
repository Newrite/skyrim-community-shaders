"""Attach alternate static index sets as one NiBinaryExtraData in an SSE NIF.

Development writer. It only accepts one unambiguous supported shape and emits
bytes, leaving the choice of a separate staging path to the calling generator.
"""
from dataclasses import dataclass
import math
import struct
from zlib import crc32

HEADER = b"Gamebryo File Format, Version 20.2.0.7\n"
TAG = b"CSViewLOD"
EXTRA = b"NiBinaryExtraData"
MAGIC = b"CSVLOD01"
PAYLOAD = struct.Struct("<8sIIIIIII")  # tag, stride, vertex count, index count, VB/IB CRC32, levels, name bytes
LEVEL = struct.Struct("<IfI")  # allowed pass mask, object-space error estimate, index count
SHADOW, REFLECTION = 1, 2


class Reader:
    def __init__(self, data):
        self.data, self.pos = data, 0

    def take(self, n):
        if not 0 <= n <= len(self.data)-self.pos:
            raise ValueError("truncated stream")
        self.pos += n
        return self.data[self.pos-n:self.pos]

    def read(self, fmt="I"):
        parser = struct.Struct("<" + fmt)
        return parser.unpack(self.take(parser.size))

    def length(self, maximum=16384):
        n, = self.read()
        if n > maximum:
            raise ValueError("unexpected size")
        return n

    def strings(self, n):
        return [self.take(self.length(1 << 20)) for _ in range(n)]


@dataclass(frozen=True)
class Shape:
    name: bytes
    stride: int
    vertices: bytes
    indices: bytes

    @property
    def signature(self):
        return self.stride, len(self.vertices)//self.stride, len(self.indices)//2, crc32(self.vertices), crc32(self.indices)


def encode(shape, levels):
    if not 1 <= len(levels) <= 8 or not 1 <= len(shape.name) <= 255 or b"\0" in shape.name:
        raise ValueError("bad level count or shape name")
    payload = bytearray(PAYLOAD.pack(MAGIC, *shape.signature, len(levels), len(shape.name)))
    payload += shape.name
    nv = shape.signature[1]
    prev_count, prev_error = len(shape.indices), 0
    for passes, error, indices in levels:
        if not (passes in (SHADOW, REFLECTION, SHADOW | REFLECTION)
                and math.isfinite(error) and error > 0 and error >= prev_error
                and 0 < len(indices) < prev_count and len(indices) % 6 == 0):
            raise ValueError("levels must simplify progressively")
        for a,b,c in struct.iter_unpack("<HHH", indices):
            if max(a,b,c) >= nv or len({a,b,c}) != 3:
                raise ValueError("bad proxy triangle")
        payload += LEVEL.pack(passes, error, len(indices)//2)
        payload += indices
        prev_count, prev_error = len(indices), error
    return bytes(payload) + struct.pack("<I", crc32(payload))


def decode(shape, payload):
    if len(payload) < PAYLOAD.size + 4 or crc32(payload[:-4]) != struct.unpack("<I", payload[-4:])[0]:
        raise ValueError("damaged payload")
    r = Reader(payload[:-4])
    magic, *signature, levels, size = r.read("8s7I")
    if magic != MAGIC or tuple(signature) != shape.signature or not 1 <= levels <= 8 or r.take(size) != shape.name:
        raise ValueError("wrong source geometry")
    decoded = []
    for _ in range(levels):
        passes, error, count = r.read("IfI")
        decoded.append((passes, error, r.take(2*count)))
    if r.pos != len(r.data) or encode(shape, decoded) != payload:
        raise ValueError("unrecognized extension")
    return decoded


class StaticNif:
    def __init__(self, data):
        r = Reader(data)
        if r.take(len(HEADER)) != HEADER or r.read("IBI") != (0x14020007, 1, 12):
            raise ValueError("expected little-endian Gamebryo SSE")
        n = r.length()
        if not n or r.read() != (100,):
            raise ValueError("expected Skyrim SE stream")
        for _ in range(3):
            r.take(r.read("B")[0])
        self.prefix = data[:r.pos]
        count, = r.read("H")
        if not 1 <= count < 0x7fff:
            raise ValueError("unexpected type table")
        self.types = r.strings(count)
        self.ids = list(r.read(f"{n}H"))
        if max(self.ids) >= count:
            raise ValueError("unsafe block type")
        sizes = r.read(f"{n}I")
        num_strings, self.maxlen = r.read("II")
        if num_strings > 65535:
            raise ValueError("unexpected string table")
        self.strings = r.strings(num_strings)
        if r.read() != (0,):
            raise ValueError("unsupported NIF groups")
        self.blocks = [r.take(size) for size in sizes]
        self.footer = r.take(8)
        if self.footer != struct.pack("<II", 1, 0) or r.pos != len(data):
            raise ValueError("expected one root at block zero")
        if self.types[self.ids[0]] not in (b"NiNode", b"BSFadeNode"):
            raise ValueError("unsupported root")
        root = Reader(self.blocks[0])
        root.take(4)
        self.extra = root.read(f"{root.length(255)}I")
        if any(i >= n for i in self.extra) or root.read("i") != (-1,):
            raise ValueError("invalid or animated root")

    def shape(self, name):
        matches = []
        for i, body in zip(self.ids, self.blocks):
            if self.types[i] != b"BSTriShape":
                continue
            r = Reader(body)
            index, = r.read()
            if index >= len(self.strings) or self.strings[index] != name:
                continue
            if r.read("Ii") != (0, -1):
                raise ValueError("unexpected shape extras or controller")
            r.take(76)
            skin, material, alpha, desc, nt, nv, size = r.read("iiiQHHI")
            stride = {0x3B00007650408:32, 0x1B00000650407:28}.get(desc)
            if (not stride or not nt or not nv or skin != -1 or alpha != -1 or size != nv*stride + nt*6
                    or not 0 <= material < len(self.ids) or self.types[self.ids[material]] != b"BSLightingShaderProperty"):
                raise ValueError("unsupported leaf")
            vertices, indices = r.take(nv*stride), r.take(nt*6)
            if max(v for (v,) in struct.iter_unpack("<H", indices)) >= nv:
                raise ValueError("invalid native indices")
            matches.append(Shape(name, stride, vertices, indices))
        if len(matches) != 1:
            raise ValueError("expected one matching leaf")
        return matches[0]

    def payload(self):
        found = []
        for index in self.extra:
            r = Reader(self.blocks[index])
            key, = r.read()
            if key < len(self.strings) and self.strings[key] == TAG:
                if self.types[self.ids[index]] != EXTRA:
                    raise ValueError("reserved extra name collision")
                found.append(r.take(r.length(4 << 20)))
                if r.pos != len(r.data):
                    raise ValueError("trailing bytes in NiBinaryExtraData")
        if len(found) > 1:
            raise ValueError("duplicate view LOD metadata")
        return found[0] if found else None

    def attach(self, name, levels):
        if self.payload() is not None or len(self.extra) >= 255:
            raise ValueError("metadata already present or root full")
        shape = self.shape(name)
        payload = encode(shape, levels)
        types, strings, blocks = self.types.copy(), self.strings.copy(), self.blocks.copy()
        if EXTRA not in types:
            types.append(EXTRA)
        if TAG not in strings:
            strings.append(TAG)
        ids = self.ids + [types.index(EXTRA)]
        n = len(ids)
        root = blocks[0]
        cut = 8 + len(self.extra)*4
        blocks[0] = root[:4]+struct.pack("<I", len(self.extra)+1)+root[8:cut]+struct.pack("<I", n-1)+root[cut:]
        blocks.append(struct.pack("<II", strings.index(TAG), len(payload))+payload)
        out = bytearray(self.prefix)
        struct.pack_into("<I", out, len(HEADER)+9, n)
        put_strings = lambda items: b"".join(struct.pack("<I", len(s))+s for s in items)
        out += struct.pack("<H", len(types))+put_strings(types)
        out += struct.pack(f"<{n}H{n}I", *ids, *map(len, blocks))
        out += struct.pack("<II", len(strings), max(self.maxlen, len(TAG)))+put_strings(strings)
        out += struct.pack("<I", 0)+b"".join(blocks)+self.footer
        reread = StaticNif(bytes(out))
        if reread.blocks[1:-1] != self.blocks[1:] or reread.shape(name) != shape or reread.payload() != payload:
            raise ValueError("round trip failed")
        decode(shape, reread.payload())
        return bytes(out)
