"""Generate the progress card from docs/progress.json.

Outputs:
  docs/progress-light.svg, docs/progress-dark.svg   the card (README shows the
                                                     one matching the viewer's theme)
  README.md, between the progress markers           the card plus a table of the
                                                     same data (the text version)

Usage:  python -I tools/gen_progress.py
"""

import html
import json
import os
import re

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DATA = os.path.join(ROOT, "docs", "progress.json")
README = os.path.join(ROOT, "README.md")
START, END = "<!-- progress:start -->", "<!-- progress:end -->"

# One hue (blue) for every meter: the track is a lighter (light mode) or
# darker (dark mode) step of the same ramp. Text stays in the neutral inks.
THEMES = {
    "light": {"surface": "#ffffff", "tile": "#f9f9f9", "border": "rgba(11,11,11,0.10)", "rule": "#e7e7e7",
              "ink": "#191919", "ink2": "#666666", "fill": "#257de0", "track": "#cce3fd"},
    "dark": {"surface": "#191919", "tile": "#0b0b0b", "border": "rgba(255,255,255,0.10)", "rule": "#303030",
             "ink": "#efefef", "ink2": "#9c9c9c", "fill": "#338ced", "track": "#1f3248"},  # track: the fill at 22% over the surface
}
FONT = "system-ui, -apple-system, 'Segoe UI', Roboto, 'Helvetica Neue', Arial, sans-serif"
W = 880
PAD = 28


def load():
    with open(DATA, encoding="utf-8") as f:
        data = json.load(f)
    credit = data["credit"]
    total_weight = sum(m["weight"] for m in data["milestones"])
    overall = 0.0
    for m in data["milestones"]:
        states = [s["state"] for s in m["steps"]]
        m["fraction"] = sum(credit[s] for s in states) / len(states)
        if all(s == "done" for s in states):
            m["status"] = "done"
        elif any(s != "todo" for s in states):
            m["status"] = "in progress"
        else:
            m["status"] = "not started"
        overall += m["weight"] * m["fraction"]
    data["overall"] = overall / total_weight
    done = sum(1 for m in data["milestones"] if m["status"] == "done")
    for st in data["stats"]:
        st["value"] = st["value"].replace("{milestones_done}", f"{done} of {len(data['milestones'])}")
    return data


def pct(x):
    return f"{round(100 * x)}%"


def esc(s):
    return html.escape(s, quote=True)


def meter(x, y, w, frac, t, h=8):
    out = [f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="{h // 2}" fill="{t["track"]}"/>']
    fw = round(w * frac)
    if fw > 0:
        out.append(f'<rect x="{x}" y="{y}" width="{max(fw, h)}" height="{h}" rx="{h // 2}" fill="{t["fill"]}"/>')
    return out


GLYPH = {"done": "✓", "in progress": "◐", "not started": "○"}


def svg(data, theme):
    t = THEMES[theme]
    ms = data["milestones"]
    rows_top = 316
    row_h = 30
    footer_y = rows_top + row_h * len(ms) + 26
    H = footer_y + 24
    o = []
    title = f"Progress: about {pct(data['overall'])} of the roadmap (estimate)"
    o.append(f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}" '
             f'role="img" aria-labelledby="t d" font-family="{FONT}">')
    o.append(f'<title id="t">{esc(title)}</title>')
    desc = "; ".join(f"Milestone {m['id']}, {m['name']}: {pct(m['fraction'])}, {m['status']}" for m in ms)
    o.append(f'<desc id="d">{esc(desc)}</desc>')
    o.append(f'<rect x="0.5" y="0.5" width="{W - 1}" height="{H - 1}" rx="12" fill="{t["surface"]}" '
             f'stroke="{t["border"]}"/>')

    # header
    o.append(f'<text x="{PAD}" y="44" font-size="18" font-weight="600" fill="{t["ink"]}">Progress</text>')
    o.append(f'<text x="{PAD}" y="66" font-size="13" fill="{t["ink2"]}">Out-of-process rendering for GTA IV '
             f'· updated {esc(data["updated"])}</text>')

    # hero figure and its meter
    o.append(f'<text x="{PAD}" y="148" font-size="56" font-weight="600" fill="{t["ink"]}">'
             f'{pct(data["overall"])}</text>')
    o.append(f'<text x="{PAD}" y="174" font-size="13" fill="{t["ink2"]}">of the roadmap (estimate)</text>')
    o += meter(PAD, 190, 240, data["overall"], t)

    # stat tiles, 2 x 2
    tx0, tw, th, gap = 300, (W - PAD - 300 - 16) // 2, 66, 16
    for i, s in enumerate(data["stats"][:4]):
        x = tx0 + (i % 2) * (tw + gap)
        y = 92 + (i // 2) * (th + gap)
        o.append(f'<rect x="{x}" y="{y}" width="{tw}" height="{th}" rx="8" fill="{t["tile"]}" '
                 f'stroke="{t["border"]}"/>')
        o.append(f'<text x="{x + 16}" y="{y + 30}" font-size="22" font-weight="600" fill="{t["ink"]}">'
                 f'{esc(s["value"])}</text>')
        o.append(f'<text x="{x + 16}" y="{y + 52}" font-size="12.5" fill="{t["ink2"]}">{esc(s["label"])}</text>')

    # milestones: a meter list
    o.append(f'<line x1="{PAD}" y1="262" x2="{W - PAD}" y2="262" stroke="{t["rule"]}"/>')
    o.append(f'<text x="{PAD}" y="294" font-size="14" font-weight="600" fill="{t["ink"]}">Milestones</text>')
    bar_x, bar_w = 372, 300
    for i, m in enumerate(ms):
        cy = rows_top + i * row_h
        o.append(f'<text x="{PAD}" y="{cy + 5}" font-size="13" fill="{t["ink2"]}">{esc(m["id"])}</text>')
        o.append(f'<text x="{PAD + 22}" y="{cy + 5}" font-size="14" fill="{t["ink"]}">{esc(m["name"])}</text>')
        o += meter(bar_x, cy - 4, bar_w, m["fraction"], t)
        o.append(f'<text x="{bar_x + bar_w + 52}" y="{cy + 5}" font-size="13" text-anchor="end" '
                 f'style="font-variant-numeric: tabular-nums" fill="{t["ink"]}">{pct(m["fraction"])}</text>')
        o.append(f'<text x="{bar_x + bar_w + 68}" y="{cy + 5}" font-size="13" fill="{t["ink2"]}">'
                 f'{GLYPH[m["status"]]} {m["status"]}</text>')

    o.append(f'<text x="{PAD}" y="{footer_y}" font-size="11.5" fill="{t["ink2"]}">Estimate: a step tested in the '
             f'game counts fully, a step built but not yet tested in it counts ¾. Milestones are weighted by '
             f'size. Data: docs/progress.json</text>')
    o.append("</svg>")
    return "\n".join(o) + "\n"


STATE_CELL = {"done": "✅ done", "in progress": "\U0001f6a7 in progress", "not started": "⬜ not started"}


def readme_section(data):
    lines = [START,
             "<!-- Generated by tools/gen_progress.py from docs/progress.json. Edit the JSON, not this section. -->",
             "<picture>",
             '  <source media="(prefers-color-scheme: dark)" srcset="docs/progress-dark.svg">',
             f'  <img alt="Progress: about {pct(data["overall"])} of the roadmap (estimate). '
             f'Milestone details are in the table below." src="docs/progress-light.svg" width="880">',
             "</picture>",
             "",
             "| Milestone | State | What works | Next |",
             "|---|---|---|---|"]
    for m in data["milestones"]:
        state = STATE_CELL[m["status"]]
        if m["status"] == "in progress":
            state += f" ({pct(m['fraction'])})"
        lines.append(f"| **{m['id']}. {m['name']}** | {state} | {m['works']} | {m['next']} |")
    lines += ["", f"*Updated {data['updated']}. How the estimate works: `docs/progress.json`.*", END]
    return "\n".join(lines)


def main():
    data = load()
    for theme in THEMES:
        path = os.path.join(ROOT, "docs", f"progress-{theme}.svg")
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write(svg(data, theme))
    with open(README, encoding="utf-8") as f:
        readme = f.read()
    section = readme_section(data)
    if START in readme and END in readme:
        readme = re.sub(re.escape(START) + ".*?" + re.escape(END), lambda _: section, readme, flags=re.S)
    else:
        # first run: after the opening paragraph
        head, sep, rest = readme.partition("\n## ")
        readme = head.rstrip("\n") + "\n\n" + section + "\n" + sep + rest
    with open(README, "w", encoding="utf-8", newline="\n") as f:
        f.write(readme)
    print(f"overall {pct(data['overall'])}: " + ", ".join(f"{m['id']} {pct(m['fraction'])}" for m in data["milestones"]))


if __name__ == "__main__":
    main()
