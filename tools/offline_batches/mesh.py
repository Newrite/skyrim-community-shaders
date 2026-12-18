"""Narrow SSE stream-100 codec for opaque WRFenceBase statics, not a general NIF writer."""
from dataclasses import dataclass
from io import BytesIO
from struct import pack, unpack, unpack_from

import numpy as np


MAGIC = b"Gamebryo File Format, Version 20.2.0.7\n"
TYPES = (b"NiNode", b"BSTriShape", b"BSLightingShaderProperty", b"BSShaderTextureSet")
INPUT = (b"BSFadeNode", b"BSXFlags", b"bhkCompressedMeshShapeData", b"bhkCompressedMeshShape",
         b"bhkMoppBvTreeShape", b"bhkRigidBody", b"bhkCollisionObject", *TYPES[1:])
IDENTITY = pack("<13f", 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 1)
LAYOUTS = {0x3B00007650408: 32, 0x1B00000650407: 28}


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def blocks(raw, types):
    stream = BytesIO(raw)

    def read(n):
        buf = stream.read(n)
        require(len(buf) == n, "truncated NIF")
        return buf

    def uint():
        return int.from_bytes(read(4), "little")

    count = len(types)
    require(read(len(MAGIC)) == MAGIC and
            read(17) == pack("<IBIII", 0x14020007, 1, 12, count, 100), "unsupported NIF")
    for _ in range(3):
        read(read(1)[0])
    require(unpack("<H", read(2))[0] == count, "block types")
    names = [read(uint()) for _ in types]
    ids = unpack(f"<{count}H", read(count * 2))
    require(all(i < count for i in ids) and tuple(names[i] for i in ids) == types, "block layout")
    sizes = [uint() for _ in types]
    strings, _ = unpack("<II", read(8))
    require(strings <= 64, "string count")
    for _ in range(strings):
        read(uint())
    require(uint() == 0, "block groups")
    result = [read(n) for n in sizes]
    require(stream.read() == pack("<II", 1, 0), "root footer")
    return result


@dataclass
class Mesh:
    vertices: np.ndarray
    indices: np.ndarray
    material: tuple
    radius: float


def decode(raw):
    root, *_, shape, shader, textures = blocks(raw, INPUT)
    # Skyrim assigns the placement rotation to the root (End01 has a nonidentity
    # authoring rotation). Never discard a transform below the root.
    require(len(root) == 88 and root[4:32] == pack("<IIiI3f", 1, 1, -1, 0x8000E, 0, 0, 0)
            and root[68:] == pack("<fiIII", 1, 6, 1, 7, 0), "unsupported root")
    require(shape[4:72] == pack("<IiI", 0, -1, 0) + IDENTITY + pack("<i", -1), "shape transform/flags")
    skin, prop, alpha, desc, nt, nv, size = unpack_from("<iiiQHHI", shape, 88)
    require((skin, prop, alpha) == (-1, 8, -1) and desc in LAYOUTS, "unsupported geometry")
    stride = LAYOUTS[desc]
    require(nv and nt and size == nv * stride + nt * 6 and len(shape) == size + 120
            and shape[-4:] == bytes(4), "geometry size")
    require(len(shader) == 100 and shader[:24] == pack("<IiIiII", 0, -1, 0, -1, 0x82400301, 0x00808001)
            and unpack_from("<i", shader, 40)[0] == 9 and unpack_from("<f", shader, 64)[0] == 1,
            "unsupported shader")
    require(textures[:4] == pack("<I", 9), "unsupported texture set")
    offset = 4
    for _ in range(9):
        require(offset + 4 <= len(textures), "truncated texture set")
        n, = unpack_from("<I", textures, offset)
        offset += 4 + n
    require(offset == len(textures), "texture lengths")
    vertices = np.frombuffer(shape, "u1", nv * stride, 116).reshape(nv, stride)
    indices = np.frombuffer(shape, "<u2", nt * 3, 116 + nv * stride).reshape(nt, 3)
    require(indices.max() < nv, "index overflow")
    xyzw = vertices[:, :16].view("<f4")
    require(np.isfinite(xyzw).all(), "non-finite vertex data")
    radius = float(np.linalg.norm(xyzw[:, :3], axis=1).max())
    return Mesh(vertices, indices, (desc, shader, textures), radius)


def transform(vertices, rotation, offset, scale):
    out = vertices.copy()
    xyzw = out[:, :16].view("<f4")
    xyzw[:, :3] = (xyzw[:, :3] @ rotation.T) * scale + offset
    # SSE stores the bitangent in position.w, normal.w and tangent.w.
    basis = out[:, 20:28].astype(np.float64) / 127.5 - 1
    bitangent = np.column_stack((xyzw[:, 3], basis[:, 3], basis[:, 7])) @ rotation.T
    xyzw[:, 3] = bitangent[:, 0]
    basis[:, 3], basis[:, 7] = bitangent[:, 1], bitangent[:, 2]
    for start in (0, 4):
        basis[:, start:start + 3] = basis[:, start:start + 3] @ rotation.T
    out[:, 20:28] = np.rint((basis + 1) * 127.5).clip(0, 255).astype("u1")
    return out


def encode(parts, origin, name):
    """Emit one visual shape. Never copy collision, references, or BSX flags."""
    material = parts[0].mesh.material
    desc, shader, textures = material
    vertices, indices = [], []
    nv = nt = 0
    for part in parts:
        mesh = part.mesh
        require(mesh.material == material, "different material or layout")
        vertices.append(transform(mesh.vertices, part.rotation, part.position - origin, part.scale))
        indices.append(mesh.indices.astype("<u4") + nv)
        nv += len(mesh.vertices)
        nt += len(mesh.indices)
    require(max(nv, nt) <= 65535, "16-bit shape limit")
    data = np.concatenate(vertices)
    xyz = data[:, :12].view("<f4")
    center = (xyz.min(axis=0) + xyz.max(axis=0)) / 2
    radius = float(np.linalg.norm(xyz - center, axis=1).max()) + 0.05
    payload = data.tobytes() + np.concatenate(indices).astype("<u2").tobytes()
    # A standalone BSFadeNode lacks the game's reference-specific fade setup.
    # Use an ordinary node and let CS manage visibility with the source cell.
    root = pack("<iIiI", 0, 0, -1, 0xE) + IDENTITY + pack("<iIII", -1, 1, 1, 0)
    shape = (pack("<iIiI", 1, 0, -1, 0) + IDENTITY + pack("<i4f", -1, *center, radius)
             + pack("<iiiQHHI", -1, 2, -1, desc, nt, nv, len(payload)) + payload + bytes(4))
    shader = shader[:40] + pack("<i", 3) + shader[44:]
    body = (root, shape, shader, textures)
    names = (name.encode("ascii"), (name + ":0").encode("ascii"))

    def sized(items):
        return b"".join(pack("<I", len(s)) + s for s in items)

    header = (MAGIC + pack("<IBIII", 0x14020007, 1, 12, 4, 100) + b"\x01\0" * 3
              + pack("<H", 4) + sized(TYPES) + pack("<4H", 0, 1, 2, 3)
              + pack("<4I", *map(len, body)) + pack("<II", 2, max(map(len, names)))
              + sized(names) + bytes(4))
    return header + b"".join(body) + pack("<II", 1, 0)
