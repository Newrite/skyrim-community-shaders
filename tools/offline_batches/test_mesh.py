"""Synthetic tests. No game files or proprietary assets required."""
import json
from pathlib import Path
from struct import pack, unpack_from
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest

import numpy as np

from bake import Part, bake, groups, fingerprint
from mesh import IDENTITY, INPUT, LAYOUTS, MAGIC, TYPES, Mesh, blocks, decode, encode, transform


def triangle(stride=32):
    v = np.zeros((3, stride), dtype="u1")
    v[:, :16].view("<f4")[:] = [[0, 0, 0, 0], [1, 0, 0, 0], [0, 1, 0, 0]]
    v[:, 16:20].view("<f2")[:] = [0.25, 0.75]
    v[:, 20:28] = [128, 128, 255, 255, 255, 128, 128, 128]
    if stride == 32:
        v[:, 28:32] = [1, 2, 3, 4]
    desc = next(k for k, s in LAYOUTS.items() if s == stride)
    return Mesh(v, np.array([[0, 1, 2]], dtype="<u2"), (desc, bytes(100), pack("<I", 0)), 1.0)


def source(ref, x=0, stride=32):
    return Part(ref, 23, "example", np.array([x, 0, 0]), np.eye(3), 1.0, triangle(stride))


def fixture():
    """One deterministic source triangle. Collision blocks are opaque to the compiler."""
    header = MAGIC + pack("<IBIII", 0x14020007, 1, 12, 10, 100) + b"\x01\0" * 3
    header += pack("<H", 10) + b"".join(pack("<I", len(s)) + s for s in INPUT) + pack("<10H", *range(10))
    root = pack("<iIIiI", -1, 1, 1, -1, 0x8000E) + IDENTITY + pack("<iIII", 6, 1, 7, 0)
    m = triangle()
    shape = (pack("<iIiI", -1, 0, -1, 0) + IDENTITY + pack("<i4f", -1, 0, 0, 0, 2)
             + pack("<iiiQHHI", -1, 8, -1, m.material[0], 1, 3, 102)
             + m.vertices.tobytes() + m.indices.tobytes() + bytes(4))
    shader = (pack("<IiIiII", 0, -1, 0, -1, 0x82400301, 0x00808001) + bytes(16)
              + pack("<I", 9) + bytes(20) + pack("<f", 1) + bytes(32))
    parts = [root, *([bytes(4)] * 6), shape, shader, pack("<I", 9) + bytes(36)]
    return header + pack("<10I", *map(len, parts)) + bytes(12) + b"".join(parts) + pack("<II", 1, 0)


class MeshTests(unittest.TestCase):
    def test_from_snapshot(self):
        path = r"Architecture\WhiteRun\WRFarmFence\WRFenceBaseExample.nif"
        base = "06EAAB:Skyrim.esm"
        absent = "(absent)"
        rows = [["00009659", f"06021{i}:Skyrim.esm", "Skyrim.esm", base, f"{i},0,0", "0,0,0", absent,
                 0, absent, absent, "[list: 0 item(s)]", "False"] for i in range(5)]
        rows[2][8] = "parent"
        rows[3][9] = "script"
        rows[4][5] = "0.1,0,0"
        doc = dict(epoch="one", refs=rows, models={path: ["Example", 1, []]},
                   bases={base: ["WRFenceBaseExample", "Static", "Skyrim.esm", path,
                                 absent, 0, "(not on Static)", "False"]})
        with TemporaryDirectory() as temp:
            root = Path(temp)
            mesh = root / "Example" / "meshes" / Path(*path.split("\\"))
            mesh.parent.mkdir(parents=True)
            mesh.write_bytes(fixture())
            args = SimpleNamespace(snapshot=root / "input.json", extra=[root / "extra.json"],
                                   mods=root, out=root / "out", distance=900, price=16000, diagnostics=False)
            args.snapshot.write_text(json.dumps(doc))
            args.extra[0].write_text(json.dumps(dict(epoch="two", refs=rows)))
            with self.assertRaisesRegex(ValueError, "mixed load orders"):
                bake(args)
            self.assertFalse(args.out.exists())
            args.extra[0].write_text(json.dumps(dict(epoch="one", refs=rows)))
            bake(args)
            manifest = json.loads((args.out / "SKSE/Plugins/CommunityShaders/OfflineBatches.json").read_text())
            group, = manifest["groups"]
            self.assertEqual([s["ref"] for s in group["sources"]], [0x060210, 0x060211])
            blob = (args.out / "meshes" / Path(*group["mesh"].split("\\"))).read_bytes()
            self.assertEqual(group["fnv"], fingerprint(blob)["fnv"])
            self.assertEqual(unpack_from("<HH", blocks(blob, TYPES)[1], 108), (2, 6))
            with self.assertRaisesRegex(ValueError, "new output"):
                bake(args)

    def test_reject_unsafe_input(self):
        raw = fixture()
        with self.assertRaisesRegex(ValueError, "index overflow"):
            decode(raw.replace(pack("<3H", 0, 1, 2) + bytes(4) + pack("<Ii", 0, -1),
                               pack("<3H", 0, 1, 3) + bytes(4) + pack("<Ii", 0, -1)))
        with self.assertRaisesRegex(ValueError, "unsupported shader"):
            decode(raw.replace(pack("<I", 0x82400301), bytes(4)))

    def test_hash(self):
        self.assertEqual(fingerprint(b"hello")["fnv"], 0xA430D84680AABD0B)

    def test_rotation(self):
        for stride in (28, 32):
            src = triangle(stride).vertices
            r = np.array([[0, 1, 0], [-1, 0, 0], [0, 0, 1]])
            out = transform(src, r, np.array([10, 4, 3]), 2)
            np.testing.assert_equal(out[:, :16].view("<f4"),
                                    [[10, 4, 3, 1], [10, 2, 3, 1], [12, 4, 3, 1]])
            np.testing.assert_equal(out[:, 16:20], src[:, 16:20])
            np.testing.assert_equal(out[:, 28:], src[:, 28:])
            np.testing.assert_allclose(out[0, 20:28], [128, 127, 255, 128, 128, 0, 128, 128], atol=1)

    def test_output(self):
        raw = encode([source(2), source(4, 10)], np.array([5, 0, 0]), "test")
        root, shape, shader, _ = blocks(raw, TYPES)
        self.assertEqual(TYPES[0], b"NiNode")
        self.assertNotIn(b"BSFadeNode", raw)
        self.assertEqual(unpack_from("<iIII", root, 68), (-1, 1, 1, 0))
        self.assertEqual(unpack_from("<i", shader, 40), (3,))
        self.assertEqual(unpack_from("<iii", shape, 88), (-1, 2, -1))
        self.assertEqual(unpack_from("<HHI", shape, 108), (2, 6, 204))
        self.assertEqual(unpack_from("<6H", shape, 116 + 6 * 32), tuple(range(6)))
        center = np.array(unpack_from("<3f", shape, 72))
        xyz = np.ndarray((6, 3), "<f4", shape, 116, (32, 4))
        np.testing.assert_equal(xyz[:, 0], [-5, -4, -5, 5, 6, 5])
        self.assertGreater(unpack_from("<f", shape, 84)[0], np.linalg.norm(xyz - center, axis=1).max())
        with self.assertRaises(ValueError):
            blocks(raw[:-1], TYPES)

    def test_limits(self):
        a, b = source(3), source(4)
        for key in ("vertices", "indices"):
            a.mesh = triangle()
            setattr(a.mesh, key, np.repeat(getattr(a.mesh, key)[:1], 65535, axis=0))
            self.assertEqual(len(list(groups([a, b], 1000, 16000))), 2)
            with self.assertRaises(ValueError):
                encode([a, b], np.zeros(3), "test")

    def test_partition(self):
        parts = [source(2, 100), source(1, 110), source(3, 130, 28), source(4, 2000)]
        result = [[p.ref for p in group] for group in groups(parts, 900, 16000)]
        self.assertEqual(result, [[1, 2], [3], [4]])
        with self.assertRaises(ValueError):
            encode(parts, np.zeros(3), "mixed")


if __name__ == "__main__":
    unittest.main()
