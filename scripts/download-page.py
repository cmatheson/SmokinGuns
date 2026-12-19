#!/usr/bin/env python3
"""Serve the release builds in dist/ with a small download page.

usage: download-page.py [--port PORT] [--training FILE] [--evals FILE] [DIST_DIR]

With --training (the log from scripts/train-br-policy.py) and --evals (a
JSON list written by bot-arena.py --eval-file) the page also shows
how the bots are doing; both files are read on every request.
"""

import argparse
import html
import http.server
import json
import os
import time

NOTES = {
    "linux": "Make it executable, then run it: <code>chmod +x {name} &amp;&amp; ./{name}</code>. "
             "Needs a 64-bit distribution from 2020 or later (glibc 2.29).",
    "windows": "Double-click to run. Windows may warn that the app is unrecognized: "
               "choose <em>More info</em>, then <em>Run anyway</em>.",
    "macos": "Unzip and open <em>Smokin' Guns</em>. The first time, right-click it and "
             "choose <em>Open</em>, since it isn't notarized.",
}

PAGE = """<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Smokin' Guns downloads</title>
<style>
  body {{ font: 16px/1.5 system-ui, sans-serif; margin: 0; background: #2b1d12; color: #f3e6d0; }}
  main {{ max-width: 46rem; margin: 0 auto; padding: 2rem 1.25rem; }}
  h1 {{ font-family: Georgia, serif; font-size: 2.4rem; margin: 0 0 .25rem; letter-spacing: .02em; }}
  p.lead {{ margin-top: 0; color: #d9c4a3; }}
  .build {{ background: #3d2a1b; border: 1px solid #5a412c; border-radius: 10px;
            padding: 1rem 1.25rem; margin: 1rem 0; }}
  .build h2 {{ margin: 0 0 .25rem; font-size: 1.2rem; }}
  .meta {{ color: #bfa784; font-size: .9rem; }}
  a.button {{ display: inline-block; margin: .6rem 0 .4rem; padding: .5rem 1rem; border-radius: 6px;
              background: #c8862e; color: #1d130b; font-weight: 600; text-decoration: none; }}
  a.button:hover {{ background: #e09a3a; }}
  code {{ background: #1d130b; padding: .1rem .35rem; border-radius: 4px; }}
  .none {{ color: #d9c4a3; font-style: italic; }}
  h2.section {{ font-family: Georgia, serif; margin: 2.5rem 0 .25rem; }}
  table {{ border-collapse: collapse; width: 100%; font-size: .9rem; font-variant-numeric: tabular-nums; }}
  th, td {{ text-align: right; padding: .3rem .5rem; border-bottom: 1px solid #5a412c; }}
  th:first-child, td:first-child {{ text-align: left; }}
  th {{ color: #bfa784; font-weight: 600; }}
  .chart {{ position: relative; }}
  .chart svg {{ width: 100%; height: auto; display: block; }}
  .legend {{ display: flex; gap: 1.25rem; font-size: .9rem; color: #d9c4a3; margin: .5rem 0; }}
  .legend span::before {{ content: ""; display: inline-block; width: 14px; height: 3px; border-radius: 2px;
                          background: var(--c); vertical-align: middle; margin-right: .4rem; }}
  .tip {{ position: absolute; pointer-events: none; background: #1d130b; border: 1px solid #5a412c;
          border-radius: 6px; padding: .35rem .55rem; font-size: .85rem; white-space: nowrap; display: none; }}
  details {{ margin-top: .75rem; }}
  summary {{ cursor: pointer; color: #d9c4a3; }}
</style>
</head>
<body>
<main>
<h1>Smokin' Guns</h1>
<p class="lead">Each download is the whole game in a single file.</p>
{builds}
{stats}
</main>
</body>
</html>
"""


SERIES = [("robbers_won", "Robbers won", "#3987e5"), ("gold", "Gold taken", "#d95926")]


def pct(v):
    return f"{100 * v:.1f}%"


def training_chart(rows):
    """Robbers' win rate and gold rate per training iteration, as an SVG."""
    w, h, left, right, top, bottom = 720, 260, 44, 16, 12, 32
    n = len(rows)
    top_val = max(0.5, max(max(r.get(k, 0) for k, _, _ in SERIES) for r in rows))
    top_val = (int(top_val * 10) + 1) / 10
    x = lambda i: left + (w - left - right) * (i / max(n - 1, 1))
    y = lambda v: top + (h - top - bottom) * (1 - v / top_val)
    parts = [f'<svg viewBox="0 0 {w} {h}" role="img" aria-label="Robbers won and gold taken per training iteration">']
    step = 0.1
    v = 0.0
    while v <= top_val + 1e-9:
        parts.append(f'<line x1="{left}" x2="{w - right}" y1="{y(v):.1f}" y2="{y(v):.1f}" stroke="#5a412c" stroke-width="1"/>')
        parts.append(f'<text x="{left - 6}" y="{y(v) + 4:.1f}" fill="#bfa784" font-size="11" text-anchor="end">{int(round(v * 100))}%</text>')
        v += step
    for i in range(0, n, max(1, n // 10)):
        parts.append(f'<text x="{x(i):.1f}" y="{h - 10}" fill="#bfa784" font-size="11" text-anchor="middle">{i}</text>')
    for key, label, color in SERIES:
        pts = " ".join(f"{x(i):.1f},{y(r.get(key, 0)):.1f}" for i, r in enumerate(rows))
        parts.append(f'<polyline points="{pts}" fill="none" stroke="{color}" stroke-width="2" stroke-linejoin="round"/>')
    parts.append(f'<line class="cross" x1="0" x2="0" y1="{top}" y2="{h - bottom}" stroke="#bfa784" stroke-width="1" visibility="hidden"/>')
    parts.append(f'<rect x="{left}" y="{top}" width="{w - left - right}" height="{h - top - bottom}" fill="transparent" class="hit"/>')
    parts.append("</svg>")
    data = json.dumps([[r.get(k, 0) for k, _, _ in SERIES] + [r.get("rounds", 0)] for r in rows])
    script = f"""<script>
(() => {{
  const box = document.currentScript.parentElement, svg = box.querySelector('svg');
  const hit = svg.querySelector('.hit'), cross = svg.querySelector('.cross'), tip = box.querySelector('.tip');
  const data = {data}, n = data.length, L = {left}, R = {w - right}, W = {w};
  hit.addEventListener('mousemove', e => {{
    const r = svg.getBoundingClientRect(), sx = (e.clientX - r.left) * W / r.width;
    const i = Math.max(0, Math.min(n - 1, Math.round((sx - L) / (R - L) * (n - 1))));
    const cx = L + (R - L) * (n > 1 ? i / (n - 1) : 0);
    cross.setAttribute('x1', cx); cross.setAttribute('x2', cx); cross.setAttribute('visibility', 'visible');
    const d = data[i];
    tip.innerHTML = `Iteration ${{i}} &middot; ${{d[2]}} rounds<br>Robbers won ${{(d[0] * 100).toFixed(1)}}%<br>Gold taken ${{(d[1] * 100).toFixed(1)}}%`;
    tip.style.display = 'block';
    const px = cx * r.width / W;
    tip.style.left = Math.min(px + 12, r.width - tip.offsetWidth) + 'px';
    tip.style.top = '8px';
  }});
  hit.addEventListener('mouseleave', () => {{ tip.style.display = 'none'; cross.setAttribute('visibility', 'hidden'); }});
}})();
</script>"""
    legend = "".join(f'<span style="--c:{c}">{html.escape(l)}</span>' for _, l, c in SERIES)
    return f'<div class="legend">{legend}</div><div class="chart">{"".join(parts)}<div class="tip"></div>{script}</div>'


def bot_stats(training, evals):
    out = []
    if evals and os.path.exists(evals):
        try:
            rows = json.load(open(evals))
        except ValueError:
            rows = []
        if rows:
            out.append('<h2 class="section">Bank Robbery bots</h2>')
            out.append('<p class="lead">Bot-only games on all 18 Bank Robbery maps, three bots a side. '
                       'A round counts as won by the robbers if they escape with the gold or shoot every defender.</p>')
            out.append("<table><tr><th>Bots</th><th>Rounds</th><th>Robbers won</th><th>Vault blown</th>"
                       "<th>Gold taken</th><th>Escaped with it</th></tr>")
            for r in rows:
                out.append(f"<tr><td>{html.escape(r['name'])}</td><td>{r['rounds']}</td><td>{pct(r['robbers_won'])}</td>"
                           f"<td>{pct(r['breach'])}</td><td>{pct(r['gold'])}</td><td>{pct(r['robbed'])}</td></tr>")
            out.append("</table>")
    if training and os.path.exists(training):
        rows = []
        for line in open(training):
            try:
                rows.append(json.loads(line))
            except ValueError:
                pass
        if rows:
            out.append('<h2 class="section">Self-play training</h2>')
            out.append(f'<p class="lead">{len(rows)} iterations so far. In each, both teams pick their options '
                       'from the current policy (with some randomness to explore), then the policy learns from how '
                       'the rounds went. Since both sides learn at once, the robbers\' win rate here measures balance, '
                       'not skill; the table above compares against the scripted bots.</p>')
            out.append(training_chart(rows))
            out.append("<details><summary>Every iteration</summary><table><tr><th>Iteration</th><th>Rounds</th>"
                       "<th>Robbers won</th><th>Gold taken</th><th>Escaped with it</th></tr>")
            for r in rows:
                out.append(f"<tr><td>{r['iteration']}</td><td>{r['rounds']}</td><td>{pct(r['robbers_won'])}</td>"
                           f"<td>{pct(r['gold'])}</td><td>{pct(r['robbed'])}</td></tr>")
            out.append("</table></details>")
    return "\n".join(out)


def platform_of(name):
    for key in NOTES:
        if key in name:
            return key
    return None


def size_text(n):
    return f"{n / 1e6:.0f} MB"


class Handler(http.server.SimpleHTTPRequestHandler):
    def do_GET(self):
        if self.path in ("/", "/index.html"):
            self.send_page()
        else:
            super().do_GET()

    def send_page(self):
        rows = []
        for name in sorted(os.listdir(self.directory)):
            path = os.path.join(self.directory, name)
            plat = platform_of(name)
            if not os.path.isfile(path) or not plat:
                continue
            st = os.stat(path)
            title = {"linux": "Linux", "windows": "Windows", "macos": "macOS"}[plat]
            built = time.strftime("%Y-%m-%d %H:%M", time.localtime(st.st_mtime))
            rows.append(
                f'<div class="build"><h2>{title}</h2>'
                f'<div class="meta">{html.escape(name)} &middot; {size_text(st.st_size)} &middot; built {built}</div>'
                f'<a class="button" href="/{html.escape(name)}" download>Download</a>'
                f'<div>{NOTES[plat].format(name=html.escape(name))}</div></div>')
        body = PAGE.format(builds="\n".join(rows) or '<p class="none">No builds yet.</p>',
                           stats=bot_stats(self.server.training, self.server.evals)).encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--training", help="training log from scripts/train-br-policy.py")
    ap.add_argument("--evals", help="JSON list of arena results to show")
    ap.add_argument("dist", nargs="?", default=os.path.join(os.path.dirname(__file__), "..", "dist"))
    args = ap.parse_args()
    os.makedirs(args.dist, exist_ok=True)
    handler = lambda *a, **kw: Handler(*a, directory=os.path.abspath(args.dist), **kw)
    server = http.server.ThreadingHTTPServer(("0.0.0.0", args.port), handler)
    server.training = args.training
    server.evals = args.evals
    server.serve_forever()


if __name__ == "__main__":
    main()
