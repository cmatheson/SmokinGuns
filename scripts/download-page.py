#!/usr/bin/env python3
"""Serve the release builds in dist/ with a small download page.

usage: download-page.py [--port PORT] [DIST_DIR]
"""

import argparse
import html
import http.server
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
</style>
</head>
<body>
<main>
<h1>Smokin' Guns</h1>
<p class="lead">Each download is the whole game in a single file.</p>
{builds}
</main>
</body>
</html>
"""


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
        body = PAGE.format(builds="\n".join(rows) or '<p class="none">No builds yet.</p>').encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("dist", nargs="?", default=os.path.join(os.path.dirname(__file__), "..", "dist"))
    args = ap.parse_args()
    os.makedirs(args.dist, exist_ok=True)
    handler = lambda *a, **kw: Handler(*a, directory=os.path.abspath(args.dist), **kw)
    http.server.ThreadingHTTPServer(("0.0.0.0", args.port), handler).serve_forever()


if __name__ == "__main__":
    main()
