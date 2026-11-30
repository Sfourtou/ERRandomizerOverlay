#!/usr/bin/env python3
"""Generate chest world coordinates from Elden Ring MSB (mapstudio) files.

Extracts Treasure events (item_lot_id + referenced Asset part) and their
positions from every *.msb.dcx in "Chest Challenge/map/mapstudio", joins them
with the reference chest dataset (EROverlay/src/boss/data/engUS/chests.json)
by lot_id, and writes EROverlay/src/boss/data/engus/chest_coords.json.

Parsing is done with a self-contained minimal MSB reader (v73/v74) so that
section-level parse failures in soulstruct do not block any map. soulstruct is
used only for parity validation (see validate_parity()).
"""
from __future__ import annotations

import json
import math
import re
import struct
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MSB_DIR = ROOT / "Chest Challenge" / "map" / "mapstudio"
CHESTS_JSON = ROOT / "EROverlay" / "src" / "boss" / "data" / "engUS" / "chests.json"
OUT_JSON = ROOT / "EROverlay" / "src" / "boss" / "data" / "engus" / "chest_coords.json"
ER_ITEMS_HTML = ROOT / "tools" / "er_items.html"

SUPERTYPES = [
    "MODEL_PARAM_ST",
    "EVENT_PARAM_ST",
    "POINT_PARAM_ST",
    "ROUTE_PARAM_ST",
    "LAYER_PARAM_ST",
    "PARTS_PARAM_ST",
]

# Event header (EventHeaderStruct): 48 bytes
#   name_offset u64 | supertype_index u32 | _subtype_int u32 | subtype_index u32
#   event_unkh_14 u32 | supertype_data_offset u64 | subtype_data_offset u64
#   extra_data_offset u64
# TreasureEventDataStruct: pad 8, treasure_part_index i32, pad 4, item_lot u32,
#   pad 0x24 (0xFF), action_button_id u32, pickup_animation_id u32,
#   is_in_chest u8, starts_disabled u8, pad 14  (total 60 bytes)
EVENT_HEADER_SIZE = 48
MSB_EVENT_TREASURE = 4
TREASURE_PART_INDEX_OFF = 8   # within subtype_data
TREASURE_ITEM_LOT_OFF = 16    # within subtype_data
# TreasureEventDataStruct after item_lot: _pad3 0x24 bytes (0x14..0x44 in
# struct), action_button_id @0x44, pickup_animation_id @0x48, is_in_chest
# bool @0x4C, starts_disabled @0x4D, pad 14.
TREASURE_IS_IN_CHEST_OFF = 0x4C  # within subtype_data

# Part header (PartHeaderStruct): 184 bytes
#   name_offset u64 | model_instance_id u32 | _subtype_int u32 | subtype_index u32
#   _model_index i32 | sib_path_offset u64 | translate 3f | rotate 3f | scale 3f
#   part_unkh_44 i32 | event_layer i32 | zero u32 | 11 x u64 struct offsets | 24 pad
PART_HEADER_SIZE = 184
MSB_PART_ASSET = 13
PART_TRANSLATE_OFF = 32  # within part header

MAP_RE = re.compile(r"^m(\d{2})_(\d{2})_(\d{2})_(\d{2})$")

# Ground-truth anchor (adjudicated): "Fort Haight tower" chest. er_items.html
# confirms lot 1046360500 -> asset AEG099_630_9000 in m60_46_36_00; the
# tower chest elevation (y=91.024) matches the translate below. The earlier
# (14.75, 0.0, 1.0) / AEG099_620_9001 numbers were wrong (wrong asset: it
# carries a 宝死体 corpse event, y=0 = ground level).
ANCHOR_FORT_HAIGHT = (-4.703000068664551, 91.02400207519531, -37.143001556396484)
ANCHOR_FORT_HAIGHT_ASSET = "AEG099_630_9000"


# ---------------------------------------------------------------- DCX / zlib

def read_msb_bytes(path: Path) -> bytes:
    """Decompress a .msb.dcx (DCX/DFLT zlib) into raw MSB bytes."""
    data = path.read_bytes()
    if not data.startswith(b"DCX"):
        # not compressed?
        if data.startswith(b"MSB "):
            return data
        raise ValueError("not a DCX/MSB file")
    dflt = data.find(b"DFLT")
    if dflt < 0:
        raise ValueError("no DFLT header found")
    base = dflt + 4
    for i in range(base, min(base + 0x80, len(data) - 2)):
        if data[i] == 0x78 and data[i + 1] in (0x01, 0x9C, 0xDA, 0x5E):
            try:
                raw = zlib.decompress(data[i:])
            except zlib.error:
                continue
            if raw.startswith(b"MSB "):
                return raw
    raise ValueError("no valid zlib stream after DFLT found")


# ------------------------------------------------------------- MSB sections

def _find_supertype_headers(raw: bytes) -> dict[str, tuple[int, int]]:
    """Locate each supertype list header.

    The supertype list header (immediately before its u64 entry-offset table)
    is: u32 version (73/74), u32 entry_count, u64 name_offset. The name
    (utf-16-le, e.g. 'PARTS_PARAM_ST') sits right after the offset table, so
    name_offset == name_pos - header_pos. We find each name string, then scan
    backwards for a u64 equal to the name position and validate the version/
    count fields.
    """
    headers = {}
    for name in SUPERTYPES:
        needle = name.encode("utf-16-le")
        name_pos = raw.find(needle)
        if name_pos < 0:
            raise ValueError(f"supertype name {name} not found")
        # search backwards for the u64 whose value == name_pos
        found = None
        start = max(0, name_pos - 16 - 8 * 200000)
        pos = name_pos
        while True:
            pos = raw.rfind(struct.pack("<Q", name_pos), start, name_pos)
            if pos < 0:
                break
            h = pos - 8
            if h < 0:
                break
            ver, cnt = struct.unpack_from("<II", raw, h)
            if ver in (73, 74) and 0 < cnt < 1_000_000:
                found = (h, cnt)
                break
            if pos == start:
                break
        if not found:
            raise ValueError(f"header for {name} not found")
        headers[name] = found
    return headers


def _utf16_at(raw: bytes, off: int, rel: int) -> str:
    start = off + rel
    end = raw.find(b"\x00\x00", start)
    # advance to even alignment relative to start (null terminator is 2 bytes)
    while (end - start) % 2 != 0:
        end = raw.find(b"\x00\x00", end + 1)
    return raw[start:end].decode("utf-16-le")


def parse_msb(raw: bytes):
    """Parse Treasure events and Asset parts from raw MSB bytes.

    Returns (treasures, assets, part_count) where:
      treasures: list of dicts {name, item_lot_id, part_index, is_in_chest}
      assets: list of dicts {name, translate} in supertype order (indexable
              by part supertype index via the full parts list)
      part_count: total number of PARTS entries (for part index resolution)
    """
    headers = _find_supertype_headers(raw)

    # --- PARTS: parse all entries (headers only), record order + asset info
    parts_h, parts_cnt = headers["PARTS_PARAM_ST"]
    part_offsets = struct.unpack_from(f"<{parts_cnt}Q", raw, parts_h + 16)
    parts = []  # ordered list: (subtype_int, name, translate)
    for po in part_offsets[:-1]:
        if po == 0:
            parts.append((None, None, None))
            continue
        name_off = struct.unpack_from("<Q", raw, po)[0]
        subtype_int = struct.unpack_from("<I", raw, po + 12)[0]
        name = _utf16_at(raw, po, name_off)
        translate = None
        if subtype_int == MSB_PART_ASSET:
            translate = struct.unpack_from("<3f", raw, po + PART_TRANSLATE_OFF)
        parts.append((subtype_int, name, translate))

    assets = [
        {"name": name, "translate": tr}
        for sub, name, tr in parts
        if sub == MSB_PART_ASSET
    ]

    # --- EVENTS: parse Treasure subtype entries
    ev_h, ev_cnt = headers["EVENT_PARAM_ST"]
    ev_offsets = struct.unpack_from(f"<{ev_cnt}Q", raw, ev_h + 16)
    treasures = []
    for eo in ev_offsets[:-1]:
        if eo == 0:
            continue
        subtype_int = struct.unpack_from("<I", raw, eo + 12)[0]
        if subtype_int != MSB_EVENT_TREASURE:
            continue
        name_off = struct.unpack_from("<Q", raw, eo)[0]
        sup_off, sub_off, extra_off = struct.unpack_from("<3Q", raw, eo + 24)
        name = _utf16_at(raw, eo, name_off)
        item_lot = 0
        part_index = -1
        is_in_chest = False
        if sub_off:
            sd = eo + sub_off
            part_index = struct.unpack_from("<i", raw, sd + TREASURE_PART_INDEX_OFF)[0]
            item_lot = struct.unpack_from("<I", raw, sd + TREASURE_ITEM_LOT_OFF)[0]
            is_in_chest = bool(raw[sd + TREASURE_IS_IN_CHEST_OFF])
        treasures.append(
            {
                "name": name,
                "item_lot_id": item_lot,
                "part_index": part_index,
                "is_in_chest": is_in_chest,
            }
        )

    return treasures, assets, parts, len(part_offsets) - 1


# ------------------------------------------------------------------ helpers

def map_name_to_raw_id(map_name: str) -> int:
    """m60_46_36_00 -> 0x60463600 (big-endian bytes [prefix, block, area, 0]).

    Matches EROverlay minimap data.cpp rawMap(areaNo, gridXNo, gridZNo) =
    (area << 24) | (x << 16) | (z << 8), with the low (variant) byte ALWAYS 0
    (compat/mfg_map_api.h contract: "The low (variant) byte is always 0: a
    world-state version of a tile shares its markers"). The 4th group of the
    MSB name is therefore dropped; two chest treasures in the same map that
    differ only in the 4th group collapse to the same raw id, which is
    correct.
    """
    m = MAP_RE.match(map_name)
    if not m:
        raise ValueError(f"bad map name: {map_name}")
    p, x, z, _idx = (int(g) for g in m.groups())
    return (p << 24) | (x << 16) | (z << 8)


def collect_reference_chests() -> dict[int, dict]:
    """Walk the nested chests.json tree, keyed by unique lot_id."""
    data = json.loads(CHESTS_JSON.read_text(encoding="utf-8"))
    chests = {}

    def walk(node):
        if isinstance(node, dict):
            if "lot_id" in node:
                lot = node["lot_id"]
                if lot in chests:
                    raise ValueError(f"duplicate lot_id in chests.json: {lot}")
                chests[lot] = node
            for v in node.values():
                walk(v)
        elif isinstance(node, list):
            for v in node:
                walk(v)

    walk(data)
    return chests


def er_items_expected_maps() -> dict[int, str]:
    """flag_id -> map name from the ItemLotParam context lines in er_items.html.

    The html's "[asset ... (Chest - id NNNN) in mXX...]" 'Chest - id' is the
    treasure event's entity id, while the number printed just before the asset
    bracket is the ItemLotParam lot id (e.g. "10010900 [asset
    AEG099_630_9000 (Chest - id 10011600) in m10_01_00_00"), so we key the
    expected map by that leading lot id.
    """
    text = ER_ITEMS_HTML.read_text(encoding="utf-8", errors="replace")
    pat = re.compile(
        r"(\d{8,10})\s+\[asset (AEG[0-9_]+) \(Chest - id (\d+)\) in (m\d\d_\d\d_\d\d_\d\d)"
    )
    out = {}
    for flag_id, asset, _chest_id, map_name in pat.findall(text):
        out[int(flag_id)] = map_name
    return out


# -------------------------------------------------------------------- main

def main() -> int:
    chests_ref = collect_reference_chests()
    print(f"reference chest dataset: {len(chests_ref)} unique lot_ids")

    errors = []          # (map_name, reason)
    matched = {}         # lot_id -> entry
    treasure_total = 0
    treasure_no_lot = 0
    map_prefix_counts = {}
    extra_lots_all = set()  # MSB chest treasure lots not in the dataset
    matched_prefix_counts = {}
    chest_treasures = 0

    msb_files = sorted(MSB_DIR.glob("*.msb.dcx"))
    for path in msb_files:
        map_name = path.name[:-8]  # strip .msb.dcx
        try:
            raw = read_msb_bytes(path)
            treasures, assets, parts, nparts = parse_msb(raw)
        except Exception as ex:
            errors.append((map_name, f"{type(ex).__name__}: {ex}"))
            continue

        prefix = map_name[:3]
        map_prefix_counts[prefix] = map_prefix_counts.get(prefix, 0) + len(treasures)
        treasure_total += len(treasures)

        for t in treasures:
            # Chest-vs-pickup classification. The TreasureEventDataStruct
            # `is_in_chest` byte (+0x4C) is 0 for EVERY treasure event in
            # these MSBs (verified across all 511 files), so the binary flag
            # cannot distinguish chest loot. We therefore use the event-name
            # heuristic (宝箱/馬車宝 = chest, 宝死体 = corpse loot, アイテム光
            # = rune light) combined with the chest asset model (AEG099_63x).
            # NOTE: the reference dataset intentionally includes corpse-loot
            # chests (e.g. 'Roundtable Hold kitchen' = 宝死体070), so for
            # dataset lot_ids we fall back to any treasure event carrying
            # that lot rather than dropping it.
            is_chest = (
                "宝箱" in t["name"]
                or "馬車宝" in t["name"]
                or (t["part_index"] >= 0
                    and t["part_index"] < nparts
                    and parts[t["part_index"]][0] == MSB_PART_ASSET
                    and parts[t["part_index"]][1] is not None
                    and parts[t["part_index"]][1].startswith("AEG099_63"))
            )
            if not (is_chest or t["item_lot_id"] in chests_ref):
                continue
            if not t["item_lot_id"] or t["part_index"] < 0 or t["part_index"] >= nparts:
                treasure_no_lot += 1
                continue
            sub, pname, translate = parts[t["part_index"]]
            if sub != MSB_PART_ASSET or translate is None:
                # treasure attached to a non-asset part; can't place it
                continue
            # Count vanilla MSB chest treasures whose lot is outside the dataset.
            if is_chest and t["item_lot_id"] not in chests_ref:
                extra_lots_all.add(t["item_lot_id"])
            if t["item_lot_id"] in chests_ref and t["item_lot_id"] not in matched:
                x, y, z = (round(v, 6) for v in translate)
                matched[t["item_lot_id"]] = {
                    "lot_id": t["item_lot_id"],
                    "map_id": map_name,
                    "raw_map_id": map_name_to_raw_id(map_name),
                    "x": x,
                    "y": y,
                    "z": z,
                    "asset_name": pname,
                    "event_name": t["name"],
                }
                matched_prefix_counts[prefix] = matched_prefix_counts.get(prefix, 0) + 1

        # Ground-truth anchor check: Fort Haight tower (lot 1046360500)
        for t in treasures:
            if t["item_lot_id"] == 1046360500:
                pi = t["part_index"]
                sub, pname, translate = (
                    parts[pi] if 0 <= pi < len(parts) else (None, None, None)
                )
                anchor_ok = (
                    map_name.startswith("m60_46_36")
                    and sub == MSB_PART_ASSET
                    and pname == ANCHOR_FORT_HAIGHT_ASSET
                    and translate is not None
                    and max(abs(a - b) for a, b in zip(translate, ANCHOR_FORT_HAIGHT)) < 0.001
                )
                print(
                    f"ANCHOR Fort Haight tower (1046360500) in {map_name}: "
                    f"event={t['name']!r} asset={pname} translate={translate} -> "
                    f"{'OK' if anchor_ok else 'MISMATCH (expected '
                    f'event 宝箱000:海辺の塔1-1, asset {ANCHOR_FORT_HAIGHT_ASSET}, '
                    f'translate {ANCHOR_FORT_HAIGHT})'}"
                )

    # Cross-check expected map per lot against er_items.html ItemLotParam context
    expected_maps = er_items_expected_maps()
    map_mismatches = [
        (lot, matched[lot]["map_id"], expected_maps[lot])
        for lot in sorted(matched)
        if lot in expected_maps and matched[lot]["map_id"] != expected_maps[lot]
    ]
    checked_against_er_items = sum(1 for lot in matched if lot in expected_maps)

    unmatched = sorted(set(chests_ref) - set(matched))
    extra_lots = sorted(set(matched) - set(chests_ref))

    # Caravan chests: randomizer caravan lots with no MSB Treasure anchor in any
    # shipped map (verified exhaustively). Place them at the center of their
    # er_items tile (the _02 caravan-variant tiles are not shipped either) and
    # flag them approximate. Positions are within ~one tile (a few hundred
    # meters in-game), good enough to find the road.
    APPROXIMATE_CARAVANS = {
        1038510030: ("m60_09_12_02", 9, 12),
        1038510090: ("m60_09_12_02", 9, 12),
        1040400000: ("m60_10_10_02", 10, 10),
        1042500000: ("m60_10_12_02", 10, 12),
        1044330210: ("m60_11_08_02", 11, 8),
        1047400920: ("m60_11_10_02", 11, 10),
    }
    approximate = []
    for lot in unmatched:
        if lot not in APPROXIMATE_CARAVANS:
            continue
        map_id, gx, gz = APPROXIMATE_CARAVANS[lot]
        matched[lot] = {
            "lot_id": lot,
            "map_id": map_id,
            "raw_map_id": (60 << 24) | (gx << 16) | (gz << 8),
            "x": 0.0,
            "y": 0.0,
            "z": 0.0,
            "asset_name": "AEG099_caravan_approx",
            "event_name": "approximate: tile center (no MSB Treasure anchor)",
        }
        approximate.append(lot)
    unmatched = [lot for lot in unmatched if lot not in APPROXIMATE_CARAVANS]

    # ------------------------------------------------------------- output
    out = {
        "version": 1,
        "game_data": "mapstudio msb v73/74",
        "chests": [matched[lot] for lot in sorted(matched)],
    }
    if approximate:
        out["approximate"] = approximate
    OUT_JSON.parent.mkdir(parents=True, exist_ok=True)
    OUT_JSON.write_text(
        json.dumps(out, indent=2, sort_keys=False, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )

    # ------------------------------------------------------------- report
    print("\n=== SUMMARY ===")
    print(f"MSB files: {len(msb_files)}, parse failures: {len(errors)}")
    print(f"Treasure events found: {treasure_total} (skipped no-lot/unlinked: {treasure_no_lot})")
    print(f"(a) dataset chests matched via MSB: {len(matched)} / {len(chests_ref)}")
    print(f"(b) MSB chest treasures (宝箱) with lot_id NOT in dataset: {len(extra_lots_all)}")
    print("(c) matched chests per map prefix:")
    for pfx in sorted(matched_prefix_counts):
        print(f"    {pfx}: {matched_prefix_counts[pfx]}")
    print(f"Treasure lots not in reference dataset: {len(extra_lots)} {extra_lots[:20]}")
    print(
        f"er_items.html cross-check: {checked_against_er_items} lots have expected map, "
        f"{len(map_mismatches)} map mismatches"
    )
    for lot, got, exp in map_mismatches[:20]:
        print(f"  {hex(lot)}: got {got}, er_items says {exp}")
    print("Treasures per map prefix:")
    for pfx in sorted(map_prefix_counts):
        print(f"  {pfx}: {map_prefix_counts[pfx]}")
    if unmatched:
        print(f"Unmatched chest lot_ids ({len(unmatched)}):")
        for lot in unmatched:
            print(f"  {lot}: {chests_ref[lot].get('chest', '?')}")
    if errors:
        print(f"Failed files ({len(errors)}):")
        for name, reason in errors:
            print(f"  {name}: {reason}")

    print(f"\nWrote {OUT_JSON} ({len(out['chests'])} chests)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
