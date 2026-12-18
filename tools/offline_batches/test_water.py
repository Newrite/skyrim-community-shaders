"""Synthetic tests for the UW tile layout and mesh compiler."""
import math
from struct import pack, unpack_from
import unittest

import water


def cache(*rows):
    return pack("<4s7i", b"WTCH", 64, 64, -32, -32, 31, 31, len(rows)) + b"".join(
        pack("<I4xI4xiiIf", *r) for r in rows)


class WaterTests(unittest.TestCase):
    def test_incomplete_overlap_crossing_and_bad_data(self):
        tile = (8, 24, 0, 0, 2, -14000.0)
        for data in (cache(tile)[:-1], cache(tile, (8, 24, 1, 0, 1, 1)), cache((8, 24, -1, 0, 2, 1)),
                     cache((8, 0, 1, 0, 1, 1)), cache((*tile[:-1], math.nan))):
            with self.assertRaises(ValueError):
                list(water.parse_cache(data))

    def test_split_boundaries_and_shared_templates(self):
        data = cache((4, 24, 0, 1, 1, 10), (8, 24, -8, 0, 2, 10), (8, 24, -6, 0, 1, 10),
                     (8, 24, 0, 0, 2, 10), (8, 24, 2, 0, 1, 10), (8, 25, 3, 0, 1, 10),
                     (8, 24, 4, 0, 1, 11), (8, 24, 8, 0, 1, 10))
        rows = list(water.parse_cache(data))
        patterns, groups = water.plan(rows, 8)
        self.assertEqual(len(rows), 7)
        self.assertEqual([g["chunk"] for g in groups], [[8, -8, 0], [8, 0, 0]])
        self.assertEqual(len(patterns), 1)
        self.assertEqual([g["origin"] for g in groups], [[-7, 1], [1, 1]])
        self.assertEqual(patterns[0], ((-1, -1, 2), (1, -1, 1)))
        self.assertEqual([g["index"] for g in groups], [0, 0])
        self.assertEqual(water.plan(reversed(rows), 8), (patterns, groups))

    def test_minimum_two_even_with_small_budget(self):
        rows = [(16, 24, i, 0, 1, 1) for i in range(16)]
        for width, expected in ((4, 4), (8, 2), (16, 1), (32, 1)):
            patterns, groups = water.plan(rows, width)
            self.assertEqual(len(groups), expected)
            self.assertEqual(sum(len(patterns[g["index"]]) for g in groups), 16)
        with self.assertRaises(ValueError):
            water.plan(rows[:1], 8)

    def test_world_and_flow_coordinates(self):
        for size in range(1, 33):
            for x, y in ((-48, -17), (1, 2), (-32, 5)):
                for u, v in ((0, 0), (1, 0), (0, 1), (1, 1)):
                    ax, ay = -19, 9
                    px, py = 4096 * (u - .5), 4096 * (.5 - v)
                    src = pack("<4f2e", px, py, 1, 0, u, v) + b"unchange"
                    b = water.vertex(src, x - ax, y - ay, size)
                    vx, vy, z, w, su, sv = unpack_from("<4f2e", b)
                    self.assertEqual((z, w, b[20:]), (1, 0, b"unchange"))
                    self.assertEqual(vx + (ax + .5) * 4096, (x + .5 * size) * 4096 + px * size)
                    self.assertEqual(vy + (ay + .5) * 4096, (y + .5 * size) * 4096 + py * size)
                    self.assertEqual(ax + su, x + size // 2 + u * size - math.floor(size / 2))
                    self.assertEqual(-ay + sv, -(y + size // 2) + v * size - math.floor((size - 1) / 2))

    def test_indices_and_bounds(self):
        quad = bytes(116) + b"".join(pack("<4f2e8x", x, y, 0, 0, 0, 0)
                                     for x in (-2048, 2048) for y in (-2048, 2048))
        indices = (0, 1, 2, 2, 1, 3)
        out = water.shape(quad + pack("<6H4x", *indices), [(-1, -1, 1), (1, 0, 2)], 3)
        self.assertEqual(unpack_from("<HHI", out, 108), (4, 8, 248))
        self.assertEqual(unpack_from("<12H", out, 340), indices + tuple(i + 4 for i in indices))
        cx, cy, cz, r = unpack_from("<4f", out, 72)
        for i in range(8):
            self.assertLess(math.dist((cx, cy, cz), unpack_from("<3f", out, 116 + 28 * i)), r)
        with self.assertRaises(ValueError):
            water.library(quad, [])

    def test_hash(self):
        self.assertEqual(water.digest(b"hello"), {"size": 5, "fnv": 0xa430d84680aabd0b})


if __name__ == "__main__":
    unittest.main()
