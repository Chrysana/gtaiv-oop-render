"""Compares the address space of two game sessions saved by tools/save-run.ps1.

    python -I tools/compare-addrspace.py captures/runs/24a captures/runs/24b

Each argument is a saved run's folder (or an AddrSpaceDiag .csv). Prints
Markdown: the peaks over each session, the moments the largest free block
first fell below a few thresholds, a minute-by-minute timeline, and SISCO's
budget and brake lines. The first session is the baseline.
"""
import csv
import os
import re
import sys

CATEGORIES = [
    ("game_mb", "Game"),
    ("driver_mb", "GPU driver"),
    ("renderer_mb", "Renderer (DXVK, or our proxy)"),
    ("unrecorded_mb", "Unrecorded"),
    ("mods_mb", "Mods"),
    ("other_mb", "Other (Steam, Social Club)"),
    ("windows_code_mb", "Windows code"),
]
THRESHOLDS = [1500, 1000, 500]


def load(arg):
    folder, path = (arg, os.path.join(arg, "AddrSpaceDiag.csv")) if os.path.isdir(arg) else (os.path.dirname(arg), arg)
    with open(path, newline="") as f:
        rows = [{k: float(v) for k, v in r.items() if v not in ("", None)} for r in csv.DictReader(f)]
    if not rows:
        sys.exit(f"{path}: no snapshots")
    name = os.path.basename(os.path.normpath(folder)) or path
    mode = ""
    mode_txt = os.path.join(folder, "mode.txt")
    if os.path.exists(mode_txt):
        with open(mode_txt, encoding="utf-8-sig") as f:
            lines = [l.strip() for l in f if l.strip()]
        mode = "; ".join(re.sub(r"\s+", " ", l) for l in lines if l.startswith(("renderer:", "render host:")))
    sisco = []
    sisco_log = os.path.join(folder, "SISCO.log")
    if os.path.exists(sisco_log):
        with open(sisco_log, encoding="utf-8", errors="replace") as f:
            sisco = [l.rstrip() for l in f if re.search(r"brake|ceiling|budget", l)]
    return {"name": name, "rows": rows, "mode": mode, "sisco": sisco}


def first_below(rows, mb):
    for r in rows:
        if r["largest_free_mb"] < mb:
            return f"{r['elapsed_s']:.0f} s"
    return "never"


def at(rows, t):
    """The last snapshot at or before t seconds, or None past the session's end."""
    if t > rows[-1]["elapsed_s"]:
        return None
    best = rows[0]
    for r in rows:
        if r["elapsed_s"] <= t:
            best = r
    return best


def mb(v):
    return f"{v:,.0f} MB"


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    a, b = load(sys.argv[1]), load(sys.argv[2])
    ra, rb = a["rows"], b["rows"]

    print(f"## Address space: {a['name']} (baseline) against {b['name']}\n")
    for s in (a, b):
        print(f"- **{s['name']}**: {s['rows'][-1]['elapsed_s']:.0f} s, {len(s['rows'])} snapshots"
              + (f"; {s['mode']}" if s["mode"] else ""))
    print()

    print(f"| Over the session | {a['name']} | {b['name']} | Difference |")
    print("|---|---|---|---|")
    pa, pb = max(r["used_mb"] for r in ra), max(r["used_mb"] for r in rb)
    print(f"| Peak used | {mb(pa)} | {mb(pb)} | {pb - pa:+,.0f} MB |")
    la, lb = min(r["largest_free_mb"] for r in ra), min(r["largest_free_mb"] for r in rb)
    print(f"| Lowest largest free block | {mb(la)} | {mb(lb)} | {lb - la:+,.0f} MB |")
    fa, fb = min(r["free_mb"] for r in ra), min(r["free_mb"] for r in rb)
    print(f"| Lowest free | {mb(fa)} | {mb(fb)} | {fb - fa:+,.0f} MB |")
    for key, label in CATEGORIES:
        if key in ra[0] and key in rb[0]:
            ca, cb = max(r[key] for r in ra), max(r[key] for r in rb)
            print(f"| Peak: {label} | {mb(ca)} | {mb(cb)} | {cb - ca:+,.0f} MB |")
    for t in THRESHOLDS:
        print(f"| Largest free block first below {t:,} MB | {first_below(ra, t)} | {first_below(rb, t)} | |")
    print()

    print("Timeline (used / largest free block, MB):\n")
    print(f"| Minute | {a['name']} | {b['name']} |")
    print("|---|---|---|")
    end = max(ra[-1]["elapsed_s"], rb[-1]["elapsed_s"])
    minute = 0
    while minute * 60 <= end:
        cells = []
        for rows in (ra, rb):
            r = at(rows, minute * 60)
            cells.append(f"{r['used_mb']:,.0f} / {r['largest_free_mb']:,.0f}" if r else "-")
        print(f"| {minute} | {cells[0]} | {cells[1]} |")
        minute += 1
    print()

    for s in (a, b):
        print(f"SISCO, {s['name']}:")
        for line in s["sisco"] or ["(no SISCO.log saved, or no budget lines)"]:
            print(f"    {line}")
        print()


if __name__ == "__main__":
    main()
