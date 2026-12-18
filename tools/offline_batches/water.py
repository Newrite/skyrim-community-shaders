"""Compile identical-height Unified Water placements from the resolved Tamriel cache.

Input is the local CS runtime cache and the matching 1.5.97 CS watermesh.
Output is a separate mod. Nothing in the source installation is overwritten.
"""
import argparse
from collections import Counter, defaultdict
from hashlib import sha256
import json
import math
from pathlib import Path
from struct import iter_unpack, pack, unpack_from

from mesh import MAGIC, blocks, require

TEMPLATE = "03fd5f0a8652d5e5157caf0675b76184beadfa75f4fa03721b64f7bb6477b3fc"
TYPES = (b"BSFadeNode", b"BSMultiBoundNode", b"BSTriShape", b"BSWaterShaderProperty",
         b"BSMultiBound", b"BSMultiBoundAABB")
CELL = 4096


def parse_cache(data):
    magic, width, height, min_x, min_y, max_x, max_y, count = unpack_from("<4s7i", data)
    require(magic == b"WTCH" and width == max_x - min_x + 1 and height == max_y - min_y + 1
            and 0 < width <= 512 and 0 < height <= 512 and len(data) == 32 * (count + 1), "cache header")
    seen = set()
    for level, form, x, y, size, z in iter_unpack("<I4xI4xiiIf", data[32:]):
        require(level in (4, 8, 16, 32) and 1 <= size <= level and form and abs(z) < 50000, "tile")
        require(min_x <= x <= x + size - 1 <= max_x and min_y <= y <= y + size - 1 <= max_y,
                "out of bounds")
        require(all(p // level == (p + size - 1) // level for p in (x, y)), "cross-chunk tile")
        if level == 4:
            continue  # These tiles must toggle individually as real cells attach.
        for u in range(x, x + size):
            for v in range(y, y + size):
                require((level, u, v) not in seen, "overlapping tiles")
                seen.add((level, u, v))
        yield level, form, x, y, size, z


def plan(tiles, width):
    by_area = defaultdict(list)
    for level, form, x, y, size, z in tiles:
        # Keep each original quad, including its diagonal and vertex interpolation.
        step = min(level, width)
        by_area[level, x // level * level, y // level * level, form, z,
                x // step, y // step].append((x, y, size))

    patterns = {}
    groups = []
    for (level, cx, cy, form, z, _, _), cells in sorted(by_area.items()):
        if len(cells) < 2:
            continue
        def anchor(i):
            return (min(c[i] for c in cells) + max(c[i] + c[2] for c in cells)) // 2

        ax, ay = anchor(0), anchor(1)
        layout = tuple((x - ax, y - ay, size) for x, y, size in sorted(cells))
        index = patterns.setdefault(layout, len(patterns))
        groups.append(dict(chunk=[level, cx, cy], form=form, z=z, origin=[ax, ay], index=index))
    require(groups and len(patterns) <= 4096, "empty or oversized plan")
    return list(patterns), groups


def vertex(source, dx, dy, size):
    x, y, z, bitangent, u, v = unpack_from("<4f2e", source)
    # A group's object origin is a cell center, with local scale one.
    # SetupGeometry adds (cellX, -cellY) to the scaled UV. The same offsets
    # feed both the world-space and the worldspace-atlas coordinates.
    px = x * size + CELL * (dx + (size - 1) * 0.5)
    py = y * size + CELL * (dy + (size - 1) * 0.5)
    su = dx + u * size
    sv = -dy + v * size - (size - 1)
    return pack("<4f2e", px, py, z, bitangent, su, sv) + source[20:]


def shape(source, pattern, index):
    count = len(pattern)
    require(2 <= count <= 1024, "shape size")
    data = b"".join(vertex(source[116 + i * 28:144 + i * 28], *tile)
                    for tile in pattern for i in range(4))
    indices = unpack_from("<6H", source, 228)
    data += b"".join(pack("<6H", *(j + i * 4 for j in indices)) for i in range(count))
    xyz = [unpack_from("<3f", data, i * 28) for i in range(count * 4)]
    center = [(min(axis) + max(axis)) / 2 for axis in zip(*xyz)]
    radius = max(math.dist(center, p) for p in xyz) + 1
    return (pack("<i", index + 1) + source[4:72] + pack("<4f", *center, radius)
            + pack("<iii", -1, 2 * index + 2, -1) + source[100:108]
            + pack("<HHI", count * 2, count * 4, len(data)) + data + bytes(4))


def library(raw, patterns):
    require(sha256(raw).hexdigest() == TEMPLATE, "unexpected watermesh.nif")
    root, _, source, prop, _, _ = blocks(raw, TYPES)
    n = len(patterns)
    children = pack(f"<{n}I", *range(1, n * 2, 2))
    body = [root[:12] + pack("<I", 14) + root[16:72] + pack("<I", n) + children + bytes(4)]
    for i, pattern in enumerate(patterns):
        body.extend([shape(source, pattern, i), prop])
    names = [b"CSWaterTiles"] + [f"cswater_{i}".encode() for i in range(n)]
    types = (b"NiNode", b"BSTriShape", b"BSWaterShaderProperty")

    def strings(values):
        return b"".join(pack("<I", len(s)) + s for s in values)

    header = (MAGIC + pack("<IBIII", 0x14020007, 1, 12, len(body), 100) + b"\x01\0" * 3
              + pack("<H", len(types)) + strings(types) + pack("<H", 0) + pack("<HH", 1, 2) * n
              + pack(f"<{len(body)}I", *map(len, body)) + pack("<II", len(names), max(map(len, names)))
              + strings(names) + bytes(4))
    return header + b"".join(body) + pack("<II", 1, 0)


def digest(data):
    h = 14695981039346656037
    for byte in data:
        h = (h ^ byte) * 1099511628211 & 0xFFFFFFFFFFFFFFFF
    return dict(size=len(data), fnv=h)


def build(cache, watermesh, width, out, comparison=False):
    require(not out.exists(), "use a new directory")
    tiles = list(parse_cache(cache.read_bytes()))
    patterns, groups = plan(tiles, width)
    raw = watermesh.read_bytes()
    data = library(raw, patterns)
    manifest = dict(version=2, world="Tamriel", comparison=comparison, source=digest(raw),
                    patterns=patterns, groups=groups, **digest(data))
    target = out / "SKSE/Plugins/CommunityShaders/WaterTiles.json"
    target.parent.mkdir(parents=True)
    mesh = out / "meshes/csbatches/watertiles.nif"
    mesh.parent.mkdir(parents=True)
    mesh.write_bytes(data)
    target.write_text(json.dumps(manifest, separators=(",", ":"), allow_nan=False), encoding="utf-8")
    print(f"{len(patterns)} templates, {len(data)} bytes, {len(groups)} groups")
    total = Counter(tile[0] for tile in tiles)
    for level in sorted(total):
        merges = [len(patterns[g['index']]) for g in groups if g['chunk'][0] == level]
        print(f"LOD {level}: {total[level]} -> {total[level] - sum(merges) + len(merges)}")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--cache", type=Path, required=True)
    cli.add_argument("--watermesh", type=Path, required=True)
    cli.add_argument("--width", type=int, choices=[4, 8, 16, 32], default=8)
    cli.add_argument("--comparison", action="store_true", help="keep originals for in-game DevBench toggling")
    cli.add_argument("--out", type=Path, required=True)
    args = cli.parse_args()
    build(args.cache, args.watermesh, args.width, args.out, args.comparison)
