#!/usr/bin/env python3
"""Data-flow sanity check for the minimap chest markers.

Replicates the C++ loader logic in src/minimap/data.cpp: join
chest_coords.json (positions) with chests.json (dataset tree, flag_id per
lot_id), verify every coords lot_id resolves, and derive the marker maps
mask exactly as Data::update() does.
"""
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent / "src" / "boss" / "data" / "engus"


def walk_flags(node, flags):
    # Mirrors Data::loadChests' recursive dataset walk: chests may nest at
    # any depth; only objects carrying both lot_id and flag_id count.
    if isinstance(node, list):
        for child in node:
            walk_flags(child, flags)
    elif isinstance(node, dict):
        if isinstance(node.get("lot_id"), int) and isinstance(node.get("flag_id"), int):
            flags[node["lot_id"]] = node["flag_id"]
        for child in node.values():
            walk_flags(child, flags)


def main():
    coords = json.loads((ROOT / "chest_coords.json").read_text(encoding="utf-8"))
    dataset = json.loads((ROOT / "chests.json").read_text(encoding="utf-8"))
    flags = {}
    walk_flags(dataset, flags)

    chests = coords.get("chests", [])
    missing = [c["lot_id"] for c in chests if c["lot_id"] not in flags]
    if missing:
        print(f"FAIL: {len(missing)} coords lot_ids missing from dataset: {missing[:5]}")
        return 1

    bad_raw = [c["lot_id"] for c in chests if not (0 < c["raw_map_id"] < 1 << 32) or not c["raw_map_id"] & 0xFF000000]
    if bad_raw:
        print(f"FAIL: {len(bad_raw)} chests with unusable raw_map_id: {bad_raw[:5]}")
        return 1

    masks = {}
    for c in chests:
        area = c["raw_map_id"] >> 24
        # data.cpp: m61 -> DLC layer 2 only; everything else (m60 and legacy
        # dungeon areas) -> both base layers, so the converter's placement
        # decides the layer actually shown.
        masks[area] = masks.get(area, 0) | ((1 << 2) if area == 61 else (1 << 0) | (1 << 1))
    print(f"coords={len(chests)} dataset-lots={len(flags)} missing=0")
    print(f"areas={sorted(masks)} masks={ {hex(k): hex(v) for k, v in masks.items()} }")
    dup = len(chests) - len({c["lot_id"] for c in chests})
    print(f"visible-chests={len(chests) - len(bad_raw)} duplicate-lot-ids={dup}")
    print("PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
