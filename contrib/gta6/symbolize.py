#!/usr/bin/env python3
"""Symbolizes a KytyPS5 GTA6 run log against the emulator's linker map.

Usage:
    python symbolize.py [--map MAP] [--log STDOUT_LOG] [--base HEX]

Reads the "Guest threads at fault" dump (including "ret_emu+0x..." tokens) and
the "Condvar diagnostics" section from the run's stdout.log, resolves emulator
return addresses to the nearest linked symbol, and prints a condensed report:
which HLE function each parked thread is inside and which condvars were starved.
"""

import argparse
import re
import sys

DEFAULT_MAP = r"D:\Projects\KytyPS5-GTAV\_Build\gta6\kyty_emulator_clang_lld_link.map"
DEFAULT_LOG = r"E:\Games\PS5\GTA6-Kyty-run\stdout.log"


def load_map(path):
    entries = []
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = re.match(r"^\s*([0-9a-fA-F]{6,8})\s+[0-9a-f]+\s+\d+\s+(.*)$", line)
            if not m:
                continue
            addr = int(m.group(1), 16)
            sym = m.group(2).strip()
            if sym:
                entries.append((addr, sym))
    entries.sort()
    return entries


def nearest(entries, rva):
    lo, hi, best = 0, len(entries) - 1, None
    while lo <= hi:
        mid = (lo + hi) // 2
        if entries[mid][0] <= rva:
            best = entries[mid]
            lo = mid + 1
        else:
            hi = mid - 1
    if best is None:
        return None
    return best[1], rva - best[0]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--map", default=DEFAULT_MAP)
    ap.add_argument("--log", default=DEFAULT_LOG)
    ap.add_argument("--base", default="140000000",
                    help="preferred image base of kyty_emulator.exe")
    args = ap.parse_args()

    base = int(args.base, 16)
    entries = load_map(args.map)

    text = open(args.log, encoding="utf-8", errors="replace").read()

    threads = []
    for m in re.finditer(r"^  tid=(\d+) id=(\d+) name=(\S*) (.*?)$",
                         text, re.MULTILINE):
        line = m.group(0)
        rip = re.search(r"rip=0x([0-9a-f]+)", line)
        emu = [int(x, 16) for x in
               re.findall(r"ret_emu\+0x([0-9a-f]+)", line)]
        cond = re.search(r"waiting on condvar: (.+)$",
                          text[m.end():m.end() + 400], re.DOTALL)
        threads.append({
            "tid": m.group(1), "id": m.group(2), "name": m.group(3),
            "rip": rip.group(1) if rip else "?",
            "emu": emu,
            "cond": cond.group(1).strip() if cond else None,
        })

    conds = []
    for m in re.finditer(r"^  waits=(\d+)\s+signals=(\d+)\s+name=(.+)$",
                         text, re.MULTILINE):
        conds.append((int(m.group(1)), int(m.group(2)), m.group(3)))

    print(f"=== threads at fault ({len(threads)}) ===")
    for t in threads:
        where = []
        for rva in t["emu"][:4]:
            hit = nearest(entries, rva)
            if hit:
                where.append(f"{hit[0]}+0x{hit[1]:x}")
            else:
                where.append(f"?+0x{rva:x}")
        note = ""
        if t["cond"]:
            note = f" | waits on condvar {t['cond']}"
        print(f"  tid={t['tid']:>6} id={t['id']:>3} name={t['name']:<10} "
              f"rip=0x{t['rip']}{' -> ' + ' ; '.join(where) if where else ''}{note}")

    print(f"\n=== condvars ({len(conds)}) ===")
    for waits, signals, name in sorted(conds, key=lambda c: c[1]):
        flag = "  <-- STARVED" if waits > 0 and signals < waits / 10 else ""
        print(f"  waits={waits:<8} signals={signals:<8} {name}{flag}")

    return 0


if __name__ == "__main__":
    sys.exit(main())