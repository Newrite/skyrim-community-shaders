"""Build a new, standalone MO2 mod from a resolved placement snapshot and loose NIFs."""
import argparse
from collections import Counter, defaultdict
from dataclasses import dataclass
from itertools import combinations, product
import json
import math
from pathlib import Path
import re

import numpy as np

from mesh import Mesh, decode, encode, require


def fingerprint(raw):
    value = 14695981039346656037
    for byte in raw:
        value = ((value ^ byte) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return dict(size=len(raw), fnv=value)


def form(key):
    require(re.fullmatch(r"[a-fA-F0-9]{6}:Skyrim\.esm", key), f"unsupported FormKey {key}")
    ident = int(key[:6], 16)
    require(ident, "null form")
    return ident


@dataclass
class Part:
    ref: int
    base: int
    model: str
    position: np.ndarray
    rotation: np.ndarray
    scale: float
    mesh: Mesh

    def record(self):
        return dict(ref=self.ref, base=self.base, model=self.model, scale=self.scale,
                    position=self.position.tolist(), rotation=self.rotation.ravel().tolist())


def load(snapshot, extra, mods, skipped):
    doc = json.loads(snapshot.read_text(encoding="utf-8-sig"))
    rows = doc["refs"].copy()
    for path in extra:
        other = json.loads(path.read_text(encoding="utf-8-sig"))
        require(doc["epoch"] and doc["epoch"] == other["epoch"], "mixed load orders")
        rows.extend(other["refs"])
    cells, models, files, seen = defaultdict(list), {}, {}, {}
    for row in rows:
        cell, key, _, base, xyz, angles, scale, flags, parent, vm, links, deleted = row
        if key.lower() in seen:
            require(seen[key.lower()] == row, f"conflicting placements for {key}")
            continue
        seen[key.lower()] = row
        edid, kind, _, model, alt, bflags, bvm, bdeleted = doc["bases"][base]
        if (kind != "Static" or not edid or not edid.startswith("WRFenceBase") or not model
                or not re.fullmatch(r"architecture\\whiterun\\wrfarmfence\\wrfencebase[a-z0-9]+\.nif",
                                    model.lower())):
            skipped["outside family"] += 1
            continue
        if (not key.endswith(":Skyrim.esm") or not base.endswith(":Skyrim.esm")
                or flags != 0 or parent != "(absent)" or vm != "(absent)" or links != "[list: 0 item(s)]"
                or deleted != "False" or bdeleted != "False" or alt != "(absent)" or bflags != 0
                or bvm != "(not on Static)"):
            skipped["record metadata"] += 1
            continue
        pitch, roll, yaw = map(float, angles.split(","))
        if pitch or roll:
            skipped["tilted"] += 1
            continue
        position = np.array(xyz.split(","), dtype=np.float64)
        scale = 1.0 if scale == "(absent)" else float(scale)
        require(position.shape == (3,) and np.isfinite(position).all() and 0 < scale < 100
                and math.isfinite(yaw) and 0 < int(cell, 16) <= 0xFFFFFF, "placement")
        c, s = math.cos(yaw), math.sin(yaw)
        rotation = np.array([[c, s, 0], [-s, c, 0], [0, 0, 1]])
        path = model.lower()
        if path not in models:
            provider, count, _ = doc["models"][model]
            require(count == 1 and re.fullmatch(r"[a-zA-Z0-9 _-]+", provider), "model provider")
            nif = (mods / provider / "meshes" / Path(*model.split("\\"))).resolve()
            require(nif.is_relative_to(mods.resolve()), "invalid path")
            require(0 < nif.stat().st_size <= 8 * 1024 * 1024, "unsupported file size")
            raw = nif.read_bytes()
            mesh = models[path] = decode(raw)
            files[path] = dict(vertices=len(mesh.vertices), triangles=len(mesh.indices), **fingerprint(raw))
        cells[int(cell, 16)].append(Part(form(key), form(base), path, position, rotation, scale, models[path]))
    return cells, files


def groups(parts, distance, price):
    """Reward common visibility, penalize submitting triangles visible in only one half."""
    parts = sorted(parts, key=lambda x: x.ref)
    xy = np.array([p.position[:2] for p in parts])
    radius = np.array([p.scale * p.mesh.radius for p in parts])
    center = np.floor(np.median(xy, axis=0) / 4096) * 4096
    probes = np.array(list(product((np.arange(3) + .5) / 3, repeat=2))) * 4096 + center
    angles = np.arange(16) * math.tau / 16
    forward = np.array([np.cos(angles), np.sin(angles)])
    delta = xy[:, None] - probes
    side = delta @ np.array([-forward[1], forward[0]])
    half = math.radians(42.5)
    views = np.abs(side) * math.cos(half) - (delta @ forward) * math.sin(half) <= radius[:, None, None]
    gap = np.linalg.norm(xy[:, None] - xy, axis=2)
    bins = [([i], views[i], len(p.mesh.indices), len(p.mesh.vertices)) for i, p in enumerate(parts)]
    while True:
        best = (0, 0)
        pair = None
        for i, j in combinations(range(len(bins)), 2):
            a, x, t, v = bins[i]
            b, y, u, w = bins[j]
            if (max(t + u, v + w) > 65535 or len(a) + len(b) > 32
                    or parts[a[0]].mesh.material != parts[b[0]].mesh.material):
                continue
            span = gap[np.ix_(a, b)].max()
            if span > distance:
                continue
            gain = price * np.count_nonzero(x & y) - u * np.count_nonzero(x & ~y) - t * np.count_nonzero(y & ~x)
            if (gain, -span) > best:
                best = (gain, -span)
                pair = i, j, (a + b, x | y, t + u, v + w)
        if pair is None:
            break
        i, j, bins_i = pair
        bins[i] = bins_i
        bins.pop(j)
    for indices, *_ in bins:
        yield [parts[i] for i in indices]


def bake(args):
    skipped = Counter()
    require(not args.out.exists(), "choose a new output directory")
    require(0 < args.distance <= 4096 and 0 < args.price <= 1000000, "invalid grouping parameters")
    cells, files = load(args.snapshot, args.extra, args.mods, skipped)
    manifest = dict(version=1, enabled=True, diagnostics=args.diagnostics, models={}, groups=[])
    output = {}
    count = 0
    for cell, parts in sorted(cells.items()):
        for members in groups(parts, args.distance, args.price):
            if len(members) == 1:
                skipped["singleton"] += 1
                continue
            origin = np.mean([p.position for p in members], axis=0).round()
            name = f"csb_{cell:08x}_{members[0].ref:06x}"
            raw = encode(members, origin, name)
            output[name + ".nif"] = raw
            count += len(members)
            for part in members:
                manifest["models"][part.model] = files[part.model]
            manifest["groups"].append(dict(cell=cell, origin=origin.tolist(), mesh=f"csbatches\\{name}.nif",
                                           sources=[p.record() for p in members], **fingerprint(raw)))
    require(0 < len(output) <= 512, "expected 1..512 groups")
    document = json.dumps(manifest, indent=2, allow_nan=False, sort_keys=True) + "\n"
    args.out.mkdir(parents=True)
    meshes = args.out / "meshes" / "csbatches"
    meshes.mkdir(parents=True)
    for file, raw in output.items():
        (meshes / file).write_bytes(raw)
    target = args.out / "SKSE" / "Plugins" / "CommunityShaders" / "OfflineBatches.json"
    target.parent.mkdir(parents=True)
    target.write_text(document, encoding="utf-8")
    print(f"{count} refs -> {len(output)} shapes, {sum(map(len, output.values())):,} bytes")
    print(f"Skipped: {dict(skipped)}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--snapshot", type=Path, required=True)
    parser.add_argument("--extra", type=Path, action="append", default=[])
    parser.add_argument("--mods", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--diagnostics", action="store_true")
    parser.add_argument("--distance", type=int, default=1200)
    parser.add_argument("--price", type=int, default=16000)
    bake(parser.parse_args())
