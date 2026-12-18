"""Synthetic tests. No game files or proprietary assets required."""
import unittest
from struct import pack, unpack_from

import numpy as np

from bake import Part, groups, fingerprint
from mesh import LAYOUTS, TYPES, Mesh, blocks, encode, transform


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


class MeshTests(unittest.TestCase):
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
