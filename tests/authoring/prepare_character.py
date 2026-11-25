#!/usr/bin/env python3
"""Prepare a local, textured, single-skin GLB/VRM body for the authoring test."""

import argparse
from io import BytesIO
import json
from pathlib import Path
from struct import unpack_from

import numpy as np
from PIL import Image


class Glb:
    def __init__(self, path):
        blob = path.read_bytes()
        if unpack_from("<4sII", blob) != (b"glTF", 2, len(blob)):
            raise ValueError("expected a glTF 2.0 binary")
        json_bytes, json_type = unpack_from("<I4s", blob, 12)
        bin_start = 20 + json_bytes
        bin_bytes, bin_type = unpack_from("<I4s", blob, bin_start)
        if (json_type, bin_type) != (b"JSON", b"BIN\x00"):
            raise ValueError("expected embedded glTF JSON and BIN chunks")
        self.data = json.loads(blob[20:bin_start])
        self.payload = memoryview(blob)[bin_start + 8 : bin_start + 8 + bin_bytes]

    def buffer_view(self, view):
        if view["buffer"] != 0:
            raise ValueError("expected an embedded glTF buffer")
        start = view.get("byteOffset", 0)
        return self.payload[start : start + view["byteLength"]]

    def accessor(self, index):
        accessor = self.data["accessors"][index]
        if "sparse" in accessor:
            raise ValueError("sparse accessors are outside this fixture format")
        view = self.data["bufferViews"][accessor["bufferView"]]
        dtype = np.dtype({5121: "u1", 5123: "<u2", 5125: "<u4", 5126: "<f4"}[accessor["componentType"]])
        columns = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT4": 16}[accessor["type"]]
        values = np.ndarray(
            (accessor["count"], columns), dtype, buffer=self.buffer_view(view),
            offset=accessor.get("byteOffset", 0),
            strides=(view.get("byteStride", columns * dtype.itemsize), dtype.itemsize),
        )
        if accessor.get("normalized", False):
            return values.astype(np.float32) / np.iinfo(dtype).max
        return values

    def texture(self, material):
        texture = self.data["textures"][material["pbrMetallicRoughness"]["baseColorTexture"]["index"]]
        image = self.data["images"][texture["source"]]
        with Image.open(BytesIO(self.buffer_view(self.data["bufferViews"][image["bufferView"]]))) as decoded:
            return decoded.convert("RGBA")


def unit(vectors):
    return vectors / np.linalg.norm(vectors, axis=1, keepdims=True)


def tangents(normals):
    # The fixture uses base color only. Supply an orthonormal frame for the deformation ABI.
    axes = np.eye(3, dtype=np.float32)[np.argmin(np.abs(normals), axis=1)]
    return np.column_stack((unit(np.cross(axes, normals)), np.ones(len(normals)))).astype("<f4")


def prepare(glb, output, node_name, joint_name, morph_name):
    data = glb.data
    node = next(node for node in data["nodes"] if node.get("name") == node_name and "skin" in node)
    skin = data["skins"][node["skin"]]
    joint = next(i for i, index in enumerate(skin["joints"]) if data["nodes"][index].get("name") == joint_name)
    bind_inverse = glb.accessor(skin["inverseBindMatrices"])[joint].reshape((4, 4), order="F")
    pivot = np.linalg.inv(bind_inverse)[:3, 3]
    mesh = data["meshes"][node["mesh"]]
    morph = mesh["extras"]["targetNames"].index(morph_name)
    primitives = mesh["primitives"]
    attributes = primitives[0]["attributes"]
    target = primitives[0]["targets"][morph]

    positions = glb.accessor(attributes["POSITION"])
    normals = unit(glb.accessor(attributes["NORMAL"]))
    uv = glb.accessor(attributes["TEXCOORD_0"])
    joint_weights = glb.accessor(attributes["WEIGHTS_0"]).astype("<f4")
    joint_weights /= joint_weights.sum(axis=1, keepdims=True)
    influence = np.empty(len(positions), dtype=[("joints", "<u2", 4), ("weights", "<f4", 4)])
    influence["joints"] = glb.accessor(attributes["JOINTS_0"])
    influence["weights"] = joint_weights

    morphed_positions = positions + glb.accessor(target["POSITION"])
    morphed_normals = unit(normals + glb.accessor(target["NORMAL"])) if "NORMAL" in target else normals
    with (output / "vertices.bin").open("wb") as file:
        for stream in (np.column_stack((positions, uv)), normals, tangents(normals), influence,
                       morphed_positions, morphed_normals, tangents(morphed_normals)):
            file.write(stream.tobytes())

    records = []
    # Infer which direction the face points from the vertices moved by the jaw.
    moved = np.linalg.norm(morphed_positions - positions, axis=1) > 0.001
    if not np.any(moved):
        raise ValueError("expected the selected morph to move visible geometry")
    front = 1 if np.mean(positions[moved, 2]) > np.median(positions[:, 2]) else -1
    best_patch = None
    for i, primitive in enumerate(primitives):
        if (primitive.get("mode", 4) != 4 or primitive["attributes"] != attributes
                or primitive["targets"][morph] != target):
            raise ValueError("expected indexed triangles with shared body vertex streams")
        triangles = glb.accessor(primitive["indices"]).reshape((-1, 3))
        indices = triangles[:, [0, 2, 1]].astype("<u4")  # Godot's front-face winding.
        indices.tofile(output / f"indices-{i}.bin")
        material = data["materials"][primitive["material"]]
        rgba = glb.texture(material)
        alpha_mode = material.get("alphaMode", "OPAQUE")
        if alpha_mode not in ("OPAQUE", "MASK"):
            raise ValueError("expected opaque or cutout body materials")
        (output / f"texture-{i}.rgba").write_bytes(rgba.tobytes())
        records.append({"indices": int(indices.size), "size": rgba.size,
                        "alpha_cutoff": material.get("alphaCutoff", 0.5) if alpha_mode == "MASK" else None})

        # Find an outward-facing opaque triangle above the head pivot for the visible paint test.
        centers = positions[triangles].mean(axis=1)
        directions = normals[triangles].mean(axis=1)
        center_uv = uv[triangles].mean(axis=1)
        visible = (centers[:, 1] > pivot[1] + 0.04) & (front * directions[:, 2] > 0.65)
        inside = np.all((center_uv >= 0.05) & (center_uv <= 0.95), axis=1)
        if alpha_mode == "OPAQUE" and np.any(visible & inside) and min(rgba.size) >= 32:
            scores = np.where(visible & inside, front * centers[:, 2], -np.inf)
            selected = int(np.argmax(scores))
            xy = np.clip(center_uv[selected] * rgba.size - 16, 0, np.asarray(rgba.size) - 32)
            if best_patch is None or scores[selected] > best_patch[0]:
                best_patch = (scores[selected], [i, *xy.astype(int).tolist()])
    if best_patch is None:
        raise ValueError("could not place the visible test patch on the character")

    (output / "fixture.json").write_text(json.dumps({
        "vertices": len(positions), "joints": len(skin["joints"]), "head_joint": joint,
        "head_pivot": pivot.tolist(), "min": positions.min(axis=0).tolist(),
        "max": positions.max(axis=0).tolist(), "front": front,
        "primitives": records, "patch": best_patch[1],
    }))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("character", type=Path)
    parser.add_argument("output", type=Path, help="new directory for private fixture data")
    parser.add_argument("--body", default="Body")
    parser.add_argument("--joint", default="head")
    parser.add_argument("--morph", default="jawOpen")
    args = parser.parse_args()
    args.output.mkdir(mode=0o700)
    prepare(Glb(args.character), args.output, args.body, args.joint, args.morph)


if __name__ == "__main__":
    main()
