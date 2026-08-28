#!/usr/bin/env python3
import argparse
import json
import math
import re
import struct
from pathlib import Path


def bounds(box):
    return ([box[0] - abs(box[3]), box[1] - abs(box[7]), box[2] - abs(box[11])],
            [box[0] + abs(box[3]), box[1] + abs(box[7]), box[2] + abs(box[11])])


LADDER_RUNG = re.compile(r"^(?:middle|L(\d+))\.b3dm$")
LEGACY_MIDDLE_LEVEL = 19


def rung_level(uri: str):
    """Native LOD level a Tile ladder rung represents, or None if not a rung."""
    match = LADDER_RUNG.match(uri.replace("\\", "/").rsplit("/", 1)[-1])
    if match is None:
        return None
    return LEGACY_MIDDLE_LEVEL if match.group(1) is None else int(match.group(1))


def ladder_levels(node):
    """Walk the single-child chain below a Tile root and list its rung levels."""
    levels = []
    children = node.get("children", [])
    while len(children) == 1:
        level = rung_level(children[0].get("content", {}).get("uri", ""))
        if level is None:
            break
        levels.append(level)
        children = children[0].get("children", [])
    return levels


def inspect_b3dm(path: Path, require_top_model=True):
    data = path.read_bytes()
    if len(data) < 60 or data[:4] != b"b3dm" or struct.unpack_from("<I", data, 4)[0] != 1:
        raise AssertionError(f"invalid b3dm header: {path}")
    declared, ftj, ftb, btj, btb = struct.unpack_from("<5I", data, 8)
    if declared != len(data) or len(data) % 8:
        raise AssertionError(f"invalid b3dm length/alignment: {path}")
    offset = 28 + ftj + ftb + btj + btb
    feature_table = {}
    if ftj:
        feature_table = json.loads(data[28:28 + ftj].decode("utf-8").rstrip(" \0"))
    rtc = feature_table.get("RTC_CENTER", [0.0, 0.0, 0.0])
    if not isinstance(rtc, list) or len(rtc) != 3:
        raise AssertionError(f"invalid RTC_CENTER: {path}")
    if data[offset:offset + 4] != b"glTF":
        raise AssertionError(f"missing glb: {path}")
    json_length, json_kind = struct.unpack_from("<I4s", data, offset + 12)
    if json_kind != b"JSON":
        raise AssertionError(f"missing glb json: {path}")
    gltf = json.loads(data[offset + 20:offset + 20 + json_length].decode("utf-8").rstrip(" \0"))
    bin_header = offset + 20 + json_length
    if data[bin_header + 4:bin_header + 8] != b"BIN\0":
        raise AssertionError(f"missing glb binary chunk: {path}")
    bin_length = struct.unpack_from("<I", data, bin_header)[0]
    binary = data[bin_header + 8:bin_header + 8 + bin_length]
    positions = 0
    indices = 0
    actual_min = [math.inf, math.inf, math.inf]
    actual_max = [-math.inf, -math.inf, -math.inf]
    for mesh in gltf.get("meshes", []):
        for primitive in mesh.get("primitives", []):
            accessor = primitive.get("attributes", {}).get("POSITION")
            if accessor is not None:
                position = gltf["accessors"][accessor]
                if "min" not in position or "max" not in position:
                    raise AssertionError(f"POSITION min/max missing: {path}")
                if position.get("componentType") != 5126 or position.get("type") != "VEC3":
                    raise AssertionError(f"unsupported POSITION encoding: {path}")
                view = gltf["bufferViews"][position["bufferView"]]
                stride = view.get("byteStride", 12)
                start = view.get("byteOffset", 0) + position.get("byteOffset", 0)
                measured_min = [math.inf, math.inf, math.inf]
                measured_max = [-math.inf, -math.inf, -math.inf]
                for index in range(position["count"]):
                    xyz = struct.unpack_from("<3f", binary, start + index * stride)
                    for axis in range(3):
                        measured_min[axis] = min(measured_min[axis], xyz[axis])
                        measured_max[axis] = max(measured_max[axis], xyz[axis])
                        actual_min[axis] = min(actual_min[axis], xyz[axis] + rtc[axis])
                        actual_max[axis] = max(actual_max[axis], xyz[axis] + rtc[axis])
                if any(abs(measured_min[axis] - position["min"][axis]) > 1e-3 or
                       abs(measured_max[axis] - position["max"][axis]) > 1e-3 for axis in range(3)):
                    raise AssertionError(f"POSITION min/max do not match binary data: {path}")
                positions += position["count"]
            if primitive.get("indices") is not None:
                indices += gltf["accessors"][primitive["indices"]]["count"]
    if positions == 0 or indices == 0:
        raise AssertionError(f"empty model content: {path}")
    if require_top_model and (positions <= 4 or indices <= 6):
        raise AssertionError(f"top content is a plane, not a model: {path} positions={positions} indices={indices}")
    if require_top_model and any(actual_max[axis] - actual_min[axis] <= 0.1 for axis in range(3)):
        raise AssertionError(f"top content is not three-dimensional: {path}")
    return positions, indices, (actual_min, actual_max)


def validate(root: Path, expected_tiles: int, expect_ladder=None):
    tileset = json.loads((root / "tileset.json").read_text(encoding="utf-8"))
    if tileset.get("asset", {}).get("tilesetVersion") != "full-proxy-model-pyramid-v1":
        raise AssertionError("model-pyramid asset marker missing")
    if len(tileset.get("root", {}).get("transform", [])) != 16:
        raise AssertionError("root transform missing")
    external_count = 0
    model_count = 0
    position_count = 0
    index_count = 0
    rung_count = 0
    output_root = root.resolve()

    def resolve_content(base: Path, uri: str):
        content = (base / uri).resolve()
        try:
            content.relative_to(output_root)
        except ValueError as exc:
            raise AssertionError(f"content escapes output root: {uri}") from exc
        if not content.is_file() or content.stat().st_size == 0:
            raise AssertionError(f"missing content: {uri}")
        return content

    def visit_external(node, base: Path, parent_box=None, parent_error=None):
        if node.get("refine") != "REPLACE":
            raise AssertionError("external Tile nodes must use REPLACE")
        box = node.get("boundingVolume", {}).get("box")
        if not isinstance(box, list) or len(box) != 12:
            raise AssertionError("invalid external Tile bounding box")
        current = bounds(box)
        error = node.get("geometricError")
        if not isinstance(error, (int, float)) or not math.isfinite(error) or error < 0:
            raise AssertionError("invalid external Tile geometric error")
        if parent_error is not None and error > parent_error + 1e-9:
            raise AssertionError("external Tile geometric error increases toward a child")
        if parent_box is not None and any(
                current[0][axis] < parent_box[0][axis] - 1e-6 or
                current[1][axis] > parent_box[1][axis] + 1e-6 for axis in range(3)):
            raise AssertionError("external Tile parent box does not contain child")
        uri = node.get("content", {}).get("uri")
        if uri:
            content = resolve_content(base, uri)
            if content.suffix.lower() != ".b3dm":
                raise AssertionError(f"unexpected external content: {uri}")
            inspect_b3dm(content, require_top_model=False)
        for child in node.get("children", []):
            visit_external(child, base, current, error)

    def visit(node, parent_box=None, parent_error=None):
        nonlocal external_count, model_count, position_count, index_count, rung_count
        if node.get("refine") != "REPLACE":
            raise AssertionError("all model-pyramid nodes must use REPLACE")
        box = node.get("boundingVolume", {}).get("box")
        if not isinstance(box, list) or len(box) != 12:
            raise AssertionError("invalid bounding box")
        current = bounds(box)
        error = node.get("geometricError")
        if not isinstance(error, (int, float)) or not math.isfinite(error) or error < 0:
            raise AssertionError("invalid geometric error")
        if parent_error is not None and error > parent_error + 1e-9:
            raise AssertionError("geometric error increases toward a child")
        if parent_box is not None:
            if any(current[0][axis] < parent_box[0][axis] - 1e-6 or
                   current[1][axis] > parent_box[1][axis] + 1e-6 for axis in range(3)):
                raise AssertionError("parent bounding box does not contain child")
        uri = node.get("content", {}).get("uri")
        if uri:
            content = resolve_content(root, uri)
            if content.suffix.lower() == ".json":
                if "/External/" not in uri.replace("\\", "/"):
                    raise AssertionError(f"external Tile is not staged in the versioned build: {uri}")
                external_count += 1
                external = json.loads(content.read_text(encoding="utf-8"))
                # Carry this node's box and error into the Tile so a break at the
                # pyramid/Tile boundary is caught, not just breaks inside each.
                visit_external(external["root"], content.parent, current, error)
                levels = ladder_levels(external["root"])
                rung_count += len(levels)
                if expect_ladder is not None and levels != expect_ladder:
                    raise AssertionError(
                        f"Tile ladder mismatch in {uri}: expected {expect_ladder}, found {levels}")
            elif uri.startswith("TopModels/") and uri.endswith(".b3dm"):
                model_count += 1
                positions, indices, model_box = inspect_b3dm(content)
                if any(model_box[0][axis] < current[0][axis] - 0.5 or
                       model_box[1][axis] > current[1][axis] + 0.5 for axis in range(3)):
                    raise AssertionError(f"top model escapes its node bounding box: {uri}")
                position_count += positions
                index_count += indices
            else:
                raise AssertionError(f"unexpected content URI: {uri}")
        for child in node.get("children", []):
            visit(child, current, error)

    visit(tileset["root"])
    if external_count != expected_tiles:
        raise AssertionError(f"expected {expected_tiles} external tiles, found {external_count}")
    if expected_tiles > 1 and model_count == 0:
        raise AssertionError("no real top model was generated")
    root_uri = tileset.get("root", {}).get("content", {}).get("uri", "")
    if expected_tiles > 1 and not (root_uri.startswith("TopModels/") and root_uri.endswith(".b3dm")):
        raise AssertionError("root does not contain a complete real top model")
    report = json.loads((root / "model-pyramid-report.json").read_text(encoding="utf-8"))
    publication = json.loads((root / "publication-validation.json").read_text(encoding="utf-8"))
    build_id = report.get("buildId")
    if not build_id or f"TopModels/{build_id}/" not in root_uri:
        raise AssertionError("published root does not match report buildId")
    if publication.get("buildId") != build_id or publication.get("valid") is not True:
        raise AssertionError("publication report does not match the active build")
    if report.get("sourceTiles") != external_count or external_count != expected_tiles:
        raise AssertionError("source/external Tile counts do not match")
    expected_source = report.get("expectedSourceTiles", 0)
    expected_partial = bool(report.get("failures")) or (expected_source > report["sourceTiles"])
    if report.get("partial") is not expected_partial or publication.get("partial") is not expected_partial:
        raise AssertionError("partial-success status is inconsistent")
    serialized = json.dumps(tileset)
    if "overview.b3dm" in serialized:
        raise AssertionError("legacy overview is still referenced")
    return {"externalTiles": external_count, "modelTiles": model_count,
            "positions": position_count, "indices": index_count,
            "ladderRungs": rung_count}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("output", type=Path)
    parser.add_argument("--expected-tiles", type=int, required=True)
    parser.add_argument("--expect-ladder",
                        help="comma-separated native LOD levels every Tile must publish, "
                             "coarse to fine (e.g. 16,17,18,19)")
    args = parser.parse_args()
    ladder = None
    if args.expect_ladder:
        ladder = [int(value) for value in args.expect_ladder.split(",") if value.strip()]
    print(json.dumps(validate(args.output.resolve(), args.expected_tiles, ladder),
                     separators=(",", ":")))


if __name__ == "__main__":
    main()
