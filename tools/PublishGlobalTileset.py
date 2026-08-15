#!/usr/bin/env python3
"""Publish a FullProxyRunner output as one global 3D Tiles tileset.

This is intentionally a post-run tool: FullProxyRunner owns OSGB decoding;
this program owns global indexing, the city overview, and publication checks.
"""
from __future__ import annotations

import argparse
import json
import struct
import subprocess
from pathlib import Path


PROFILE = {
    "transform": [-0.931010858005, -0.364991482472, 0, 0,
                  0.186305031609, -0.475222068619, 0.859915356704, 0,
                  -0.313861780844, 0.800590534056, 0.510436655526, 0,
                  -2003601.5318628252, 5110735.101672168, 3236664.3740257598, 1],
    "gltfUpAxis": "Z",
    "rootGeometricError": 28.0,
    "externalGeometricError": 6.0,
    # The overview remains available as the distant fallback.  Coarse tiles are
    # above it, so depth testing hides the overview exactly where coarse data is
    # available instead of removing the complete city when one child is ready.
    "rootRefine": "ADD",
}


def box_union(boxes):
    mn = [min(b[0][i] for b in boxes) for i in range(3)]
    mx = [max(b[1][i] for b in boxes) for i in range(3)]
    return mn, mx


def box_json(bounds, pad_z=0.0):
    mn, mx = bounds
    mn, mx = list(mn), list(mx)
    mn[2] -= pad_z
    mx[2] += pad_z
    return [(mn[0] + mx[0]) / 2, (mn[1] + mx[1]) / 2, (mn[2] + mx[2]) / 2,
            (mx[0] - mn[0]) / 2, 0, 0, 0, (mx[1] - mn[1]) / 2, 0, 0, 0,
            max((mx[2] - mn[2]) / 2, 1.0)]


def load_tiles(out: Path):
    items = []
    for report in sorted(out.glob("Tiles/*/content-report.json")):
        data = json.loads(report.read_text())
        b = data["box"]
        bounds = ([b[0] - b[3], b[1] - b[7], b[2] - b[11]],
                  [b[0] + b[3], b[1] + b[7], b[2] + b[11]])
        items.append((bounds, report.parent.name))
    if not items:
        raise RuntimeError("No Tiles/*/content-report.json files found")
    return items


def normalize_external_tiles(out: Path, profile):
    """Make every FullProxyRunner leaf use the published coarse/detail error."""
    changed = 0
    for path in out.glob("Tiles/*/tileset.json"):
        data = json.loads(path.read_text())
        if data.get("geometricError") != profile["externalGeometricError"]:
            data["geometricError"] = profile["externalGeometricError"]
            changed += 1
        root = data.get("root", {})
        if root.get("geometricError") != profile["externalGeometricError"]:
            root["geometricError"] = profile["externalGeometricError"]
            changed += 1
        root["refine"] = "REPLACE"
        data.setdefault("asset", {})["gltfUpAxis"] = profile["gltfUpAxis"]
        data["asset"]["tilesetVersion"] = "full-proxy-coarse-detail-v1"
        path.write_text(json.dumps(data, separators=(",", ":")))
    return changed


def index_tree(items, error):
    """Create a compact spatial hierarchy, with <= 48 external tiles per leaf."""
    bounds = box_union([x[0] for x in items])
    if len(items) <= 48:
        return {"boundingVolume": {"box": box_json(bounds)}, "geometricError": error,
                "refine": "REPLACE", "children": [
                    {"boundingVolume": {"box": box_json(b)}, "geometricError": error,
                     "refine": "REPLACE", "content": {"uri": f"Tiles/{name}/tileset.json"}}
                    for b, name in items]}
    cx = (bounds[0][0] + bounds[1][0]) / 2
    cy = (bounds[0][1] + bounds[1][1]) / 2
    groups = [[], [], [], []]
    for item in items:
        b, _ = item
        i = (1 if (b[0][0] + b[1][0]) / 2 >= cx else 0) + (2 if (b[0][1] + b[1][1]) / 2 >= cy else 0)
        groups[i].append(item)
    # Degenerate ranges must still terminate.
    if any(len(g) == len(items) for g in groups):
        ordered = sorted(items, key=lambda x: (x[0][0][0] + x[0][1][0], x[0][0][1] + x[0][1][1]))
        groups = [ordered[i::4] for i in range(4)]
    return {"boundingVolume": {"box": box_json(bounds)}, "geometricError": error,
            "refine": "REPLACE", "children": [index_tree(g, error) for g in groups if g]}


def write_root(out: Path, profile, with_overview: bool, items=None):
    items = load_tiles(out) if items is None else items
    bounds = box_union([x[0] for x in items])
    root = {"boundingVolume": {"box": box_json(bounds, 1.0 if with_overview else 0.0)},
            "geometricError": profile["rootGeometricError"], "refine": profile["rootRefine"],
            "transform": profile["transform"],
            "children": [index_tree(items, profile["externalGeometricError"])]}
    if with_overview:
        root["content"] = {"uri": "overview.b3dm"}
    data = {"asset": {"version": "1.0", "gltfUpAxis": profile["gltfUpAxis"],
                       "tilesetVersion": "full-proxy-global-v1"},
            "geometricError": profile["rootGeometricError"], "root": root}
    (out / "tileset.json").write_text(json.dumps(data, separators=(",", ":")))
    return bounds, len(items)


def make_overview_b3dm(out: Path, bounds):
    image = (out / "overview-real-2048.jpg").read_bytes()
    mn, mx = bounds
    # Keep the overview underneath every coarse parent mesh.  This gives the
    # intended visual ladder: whole-city image -> coarse mesh -> detail mesh.
    z = mn[2] - 0.5
    positions = struct.pack("<12f", mn[0], mn[1], z, mx[0], mn[1], z, mx[0], mx[1], z, mn[0], mx[1], z)
    normals = struct.pack("<12f", *([0.0, 0.0, 1.0] * 4))
    uv = struct.pack("<8f", 0, 0, 1, 0, 1, 1, 0, 1)
    indices = struct.pack("<6H", 0, 1, 2, 0, 2, 3)
    # glTF requires each subsequent buffer view to start at a four-byte boundary.
    image_padded = image + b"\0" * ((4 - len(image) % 4) % 4)
    offsets = [0, len(image_padded)]
    offsets.append(offsets[-1] + len(positions))
    offsets.append(offsets[-1] + len(normals))
    offsets.append(offsets[-1] + len(uv))
    binary = image_padded + positions + normals + uv + indices
    gltf = {"asset": {"version": "2.0", "generator": "FullProxyRunner global publisher"},
            "extensionsUsed": ["KHR_materials_unlit"], "buffers": [{"byteLength": len(binary)}],
            "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": len(image)},
                {"buffer": 0, "byteOffset": offsets[1], "byteLength": len(positions), "target": 34962},
                {"buffer": 0, "byteOffset": offsets[2], "byteLength": len(normals), "target": 34962},
                {"buffer": 0, "byteOffset": offsets[3], "byteLength": len(uv), "target": 34962},
                {"buffer": 0, "byteOffset": offsets[4], "byteLength": len(indices), "target": 34963}],
            "accessors": [{"bufferView": 1, "componentType": 5126, "count": 4, "type": "VEC3", "min": [mn[0], mn[1], z], "max": [mx[0], mx[1], z]},
                {"bufferView": 2, "componentType": 5126, "count": 4, "type": "VEC3"},
                {"bufferView": 3, "componentType": 5126, "count": 4, "type": "VEC2"},
                {"bufferView": 4, "componentType": 5123, "count": 6, "type": "SCALAR"}],
            "images": [{"bufferView": 0, "mimeType": "image/jpeg"}], "textures": [{"source": 0}],
            "materials": [{"doubleSided": True, "extensions": {"KHR_materials_unlit": {}}, "pbrMetallicRoughness": {"baseColorTexture": {"index": 0}, "metallicFactor": 0, "roughnessFactor": 1}}],
            "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2}, "indices": 3, "material": 0}]}],
            "nodes": [{"mesh": 0}], "scenes": [{"nodes": [0]}], "scene": 0}
    binary += b"\0" * ((4 - len(binary) % 4) % 4)
    gltf["buffers"][0]["byteLength"] = len(binary)
    jb = json.dumps(gltf, separators=(",", ":")).encode(); jb += b" " * ((4 - len(jb) % 4) % 4)
    # b3dm begins with 52 bytes here. Pad the GLB binary chunk so the outer tile
    # is eight-byte aligned, as required by older Cesium/B3DM readers.
    extra = (8 - ((52 + 12 + 8 + len(jb) + 8 + len(binary)) % 8)) % 8
    if extra:
        binary += b"\0" * extra
        gltf["buffers"][0]["byteLength"] = len(binary)
        jb = json.dumps(gltf, separators=(",", ":")).encode(); jb += b" " * ((4 - len(jb) % 4) % 4)
    glb = struct.pack("<4sII", b"glTF", 2, 12+8+len(jb)+8+len(binary)) + struct.pack("<I4s", len(jb), b"JSON") + jb + struct.pack("<I4s", len(binary), b"BIN\0") + binary
    ft = b'{"BATCH_LENGTH":0}' + b" " * 6
    out_b3dm = struct.pack("<4s6I", b"b3dm", 1, 28+len(ft)+len(glb), len(ft), 0, 0, 0) + ft + glb
    if len(out_b3dm) % 8:
        raise RuntimeError("overview.b3dm alignment failure")
    (out / "overview.b3dm").write_bytes(out_b3dm)


def verify_b3dm(path: Path):
    size = path.stat().st_size
    with path.open("rb") as stream:
        header = stream.read(28)
    if len(header) != 28:
        return "truncated-header"
    magic, version, byte_length, ft_json, ft_bin, bt_json, bt_bin = struct.unpack("<4s6I", header)
    if magic != b"b3dm" or version != 1:
        return "invalid-header"
    if byte_length != size:
        return f"declared-length={byte_length},actual-length={size}"
    if size % 8:
        return f"not-8-byte-aligned={size}"
    if 28 + ft_json + ft_bin + bt_json + bt_bin >= size:
        return "missing-glb"
    return None


def validate(out: Path, expected_tiles=None):
    root = json.loads((out / "tileset.json").read_text())
    missing = [str(p.parent) for p in out.glob("Tiles/*/tileset.json") if not (p.parent / "parent.b3dm").is_file()]
    b = (out / "overview.b3dm").read_bytes()
    ok = b[:4] == b"b3dm" and struct.unpack_from("<I", b, 8)[0] == len(b)
    b3dm_files = list(out.glob("Tiles/*/*.b3dm")) + [out / "overview.b3dm"]
    invalid_b3dm = [{"path": str(path.relative_to(out)), "reason": reason}
                    for path in b3dm_files if (reason := verify_b3dm(path))]
    tile_count = len(list(out.glob("Tiles/*/tileset.json")))
    result = {"externalTiles": tile_count, "expectedTiles": expected_tiles, "missingParent": missing,
              "overviewValid": ok, "gltfUpAxis": root["asset"].get("gltfUpAxis"),
              "hasTransform": len(root["root"].get("transform", [])) == 16,
              "checkedB3dm": len(b3dm_files), "invalidB3dm": invalid_b3dm[:100]}
    (out / "publication-validation.json").write_text(json.dumps(result, indent=2))
    if missing or invalid_b3dm or not ok \
            or not result["hasTransform"] or result["gltfUpAxis"] != "Z":
        raise RuntimeError(json.dumps(result))
    return result


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--output", required=True, type=Path)
    ap.add_argument("--profile", type=Path)
    ap.add_argument("--overview-builder", type=Path, help="existing b3dm-to-orthophoto builder")
    ap.add_argument("--expected-tiles", type=int, help="source tile count, retained in publication validation")
    args = ap.parse_args(); out = args.output
    profile = dict(PROFILE)
    if args.profile: profile.update(json.loads(args.profile.read_text()))
    items = load_tiles(out)
    if not items:
        raise RuntimeError("Refusing to publish empty output")
    normalize_external_tiles(out, profile)
    bounds, count = write_root(out, profile, False, items)
    if args.overview_builder:
        subprocess.run(["python3", str(args.overview_builder), "--root", str(out)], check=True)
    if not (out / "overview-real-2048.jpg").is_file():
        raise RuntimeError("overview-real-2048.jpg missing; provide --overview-builder")
    make_overview_b3dm(out, bounds)
    write_root(out, profile, True, items)
    print(json.dumps({"tiles": count, "validation": validate(out, args.expected_tiles)}))

if __name__ == "__main__": main()
