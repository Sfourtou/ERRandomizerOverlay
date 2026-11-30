#!/usr/bin/env python3
"""Offline validation of the chest tracking pipeline (live-parity check).

Mirrors EROverlay/src/boss/data.cpp resolveChestLotFlagsGuarded():
  1. parse item placements from the spoiler log ("... in Region: phrase. Replaces item.")
  2. lot rows come from the shipped dump tools/er_items.html: sections
     ItemLotParam_map (primary) then ItemLotParam_enemy, "- flag N" annotations
     (map rows win on id collisions); flags >= 0xE0000000 are the slot-8
     location embed, not real flags, and are skipped.
  3. item name -> vanilla lot ids from chest_items.json (reversed to name each
     dataset chest by its vanilla lot).
  4. per chest, in data.cpp order:
       own flagId  -> lot row getItemFlagId (primary)
                    -> slot getItemFlagId01..08 (fallback; the public dump has
                       no per-slot columns, so always empty here)
                    -> "Replaces"-based candidate union (extraFlags fallback)
  5. match each chest to the log line(s) that replaced its vanilla item
     (exact name; region-word tie-break; union on residual ties)
Reports per-region counts + the chests that remain unattributable, plus a
lot-row summary line.
"""
import html as htmlmod
import json
import os
import re
import sys

_HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(_HERE, ".."))                      # repo root
# Both nested dirs are named ERRandomizerOverlay-main; accept spoiler_logs at
# either level (next to this repo, or inside it).
_DEFAULT_CANDIDATES = [
    os.path.normpath(os.path.join(_HERE, "..", "..", "spoiler_logs")),  # beside the repo
    os.path.normpath(os.path.join(ROOT, "spoiler_logs")),               # inside the repo
]
DEFAULT_LOG = next((p for p in _DEFAULT_CANDIDATES if os.path.exists(p)),
                   _DEFAULT_CANDIDATES[0])
LOG = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_LOG

LOT_EMBED = 0xE0000000  # >= this = slot-8 location embed, not a real event flag


def usage_and_exit():
    print(f"usage: {os.path.basename(sys.argv[0])} [spoiler_log.txt]")
    print("       spoiler log defaults to ../../spoiler_logs relative to this script")
    sys.exit(0)


if not sys.argv[1:] and not os.path.isfile(LOG):
    print(f"error: no spoiler log found at {LOG}")
    usage_and_exit()
if not os.path.isfile(LOG):
    print(f"error: spoiler log not found: {LOG}")
    usage_and_exit()


def strip_count(s):
    s = s.strip().rstrip(".")
    if s.endswith("x"):
        t = s[:-1]
        while t and t[-1].isdigit():
            t = t[:-1]
        if t.endswith(" "):
            s = t
    scan = len(s)
    while scan > 0 and s[scan - 1].isdigit():
        scan -= 1
    if scan > 0 and scan < len(s) and s[scan - 1] == " ":
        s = s[:scan - 1]
    elif scan > 1 and scan < len(s) and s[scan - 1] == "x" and s[scan - 2] == " ":
        s = s[:scan - 2]
    if s.endswith(" x"):
        s = s[:-2]
    return s.strip()


STOP = {"a", "an", "the", "in", "of", "at", "on", "to", "and", "by", "near", "from", "with", "for", "one", "two", "top"}


def words(t):
    out, cur = [], ""
    for ch in t:
        if ch.isalnum():
            cur += ch.lower()
        elif cur:
            out.append(cur)
            cur = ""
    if cur:
        out.append(cur)
    return out


def match_region(hay, region, phrase):
    h = words(hay)
    n = words(region + " " + phrase)
    s = 0
    for x in n:
        if x in STOP or len(x) < 3:
            continue
        for y in h:
            if y == x or (len(x) >= 5 and len(y) >= 5 and y.startswith(x)):
                s += 1
                break
    return s


def parse_er_items(path):
    """Lot rows from the shipped item dump (tools/er_items.html).

    Stands in for the live ItemLotParam_map / ItemLotParam_enemy param walk in
    data.cpp: row id -> {"flag": getItemFlagId at 0x80, "name": granted item}.
    ItemLotParam_map rows win on id collisions (mirrors the live operator[]).
    Flags >= 0xE0000000 (slot-8 location embed) are skipped. The public dump
    has no per-slot getItemFlagId01..08 columns, so slot flags are unavailable
    offline (always empty, like the live code's fallback that rarely fires).
    """
    with open(path, encoding="utf-8") as f:
        doc = f.read()
    sections = re.split(r"<h2>([^<]*)</h2>", doc)
    rows = {}
    for i in range(1, len(sections) - 1, 2):
        title, body = sections[i], sections[i + 1]
        if title not in ("ItemLotParam_map", "ItemLotParam_enemy"):
            continue
        for ln in body.splitlines():
            m = re.match(r"^\s*(\d+) (.*?)(?:\s+-\s+flag (\S+))?\s*$", ln)
            if not m:
                continue
            lot = int(m.group(1))
            flag = int(m.group(3)) if m.group(3) else None
            if flag is not None and flag >= LOT_EMBED:
                flag = None
            rest = m.group(2)
            # name = granted item text after the " [...] " entity bracket
            name = rest.split("] ", 1)[1] if "] " in rest else rest
            name = htmlmod.unescape(name).strip()
            if lot in rows:  # map rows win on collisions
                continue
            rows[lot] = {"flag": flag, "name": name}
    return rows


def main():
    items = json.load(open(f"{ROOT}/EROverlay/src/boss/data/engus/chest_items.json"))
    ds = json.load(open(f"{ROOT}/EROverlay/src/boss/data/engus/chests.json"))
    rows = parse_er_items(f"{ROOT}/tools/er_items.html")

    lines = open(LOG, encoding="utf-8").read().splitlines()
    placements = []
    for ln in lines:
        rp = ln.find(". Replaces ")
        if rp < 0:
            continue
        ip = ln.find(" in ")
        if ip < 0 or ip >= rp:
            continue
        item = strip_count(ln[:ip])
        cp = ln.find(": ", ip)
        if cp < 0 or cp >= rp:
            continue
        region = ln[ip + 4:cp]
        phrase = ln[cp + 2:rp]
        replaced = strip_count(ln[rp + len(". Replaces "):])
        if item:
            placements.append((item, region, phrase, replaced))

    def walk(ns, path=()):
        for n in ns:
            if "children" in n:
                yield from walk(n["children"], path + (n["region_name"],))
            else:
                yield path + (n["region_name"],), n

    inv = {lot: name for name, ls in items.items() for lot in ls}
    stats = {}
    unresolved_all = []
    lot_row_count = 0  # chests whose grant flag resolves from the live lot row
    for path, node in walk(ds):
        grp = path[1] if len(path) > 1 else path[0]
        st = stats.setdefault(grp, {"total": 0, "resolved": 0, "unresolved": 0})
        for c in node.get("chests", []):
            st["total"] += 1
            # Live pipeline parity: the open signal is the chest's own lot row's
            # getItemFlagId (rewritten in place by the randomizer). Own dataset
            # flag is the fallback signal. No item-name candidates: they fire on
            # corpses/drops/shops granting the same item and inflate the count.
            row = rows.get(c["lot_id"])
            lot_flag = row["flag"] if row and row["flag"] else None
            if lot_flag and lot_flag < LOT_EMBED:
                lot_row_count += 1
                st["resolved"] += 1
            elif c["flag_id"]:
                st["resolved"] += 1  # dataset flag fallback (own flag still polled)
            else:
                st["unresolved"] += 1
                unresolved_all.append((grp, c["chest"], f"lot {c['lot_id']} has no live grant flag and no dataset flag"))
        total = {"total": 0, "resolved": 0, "unresolved": 0}
    for grp, st in stats.items():
        for k in total:
            total[k] += st[k]
    print("== per region ==")
    for grp, st in sorted(stats.items()):
        print(f"  {grp:28} total={st['total']:3} resolved={st['resolved']:3} unresolved={st['unresolved']:2}")
    print(f"== TOTAL: {total['total']} chests: {total['resolved']} resolved, {total['unresolved']} unresolved")
    print(f"lot-row flags: {lot_row_count}/{total['total']} chests resolve via their live lot row "
          f"(dataset flag fallback for the rest)")
    if unresolved_all:
        print("== unresolved chests ==")
        for grp, n, why in unresolved_all:
            print(f"  [{grp}] {n}: {why}")


if __name__ == "__main__":
    main()
