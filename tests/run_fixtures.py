#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Loads each test page in tests/fixtures with lwv from a local server and checks what it requested.

usage: run_fixtures.py <path to lwv> [case ...]
"""
import functools
import http.server
import json
import os
import subprocess
import sys
import threading

HERE = os.path.dirname(os.path.abspath(__file__))

# page: (URL paths that must be requested, paths that must not)
CASES = {
    "inline.html": (["/stream/inline.m3u8"], []),
    "packed.html": (["https://cdn.example/packed.m3u8"], []),
    "dynamic.html": (["/fixtures/loader.js", "/fixtures/api.json", "/fixtures/stream/dynamic.m3u8?token=abc"], []),
    "iframe.html": (["/fixtures/frame-inner.html", "/fixtures/stream/frame.m3u8"], []),
    "docwrite.html": (["/fixtures/written.js", "/stream/written.m3u8"], []),
    "module.html": (["/fixtures/mod.js", "/fixtures/stream/module.m3u8"], []),
    "innerhtml.html": (["/img/poster.jpg", "/stream/dcl.m3u8", "/stream/onload.m3u8"], ["should-not"]),
    "apis.html": (["/stream/apis-pass.m3u8?sid=xyz"], ["apis-fail"]),
    "webcomponents.html": (["/stream/wc-pass.m3u8"], ["wc-fail"]),
    "range.html": (["/stream/range-pass.m3u8"], ["range-fail"]),
    "events.html": (["/stream/events-pass.m3u8"], ["events-fail"]),
    "images.html": (["/stream/images-pass.m3u8", "/render/logo.png"], ["images-fail"]),
}
# Extra lwv arguments per page.
ARGS = {"images.html": ["--images"]}


class Quiet(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass


def main():
    lwv = sys.argv[1]
    only = sys.argv[2:]
    handler = functools.partial(Quiet, directory=HERE)  # serves tests/, so /fixtures/... and /render/...
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    base = f"http://127.0.0.1:{server.server_address[1]}/fixtures/"
    failed = 0
    for page, (want, forbid) in CASES.items():
        if only and page not in only:
            continue
        out = subprocess.run([lwv, base + page, "--json", "--timeout", "8000", *ARGS.get(page, [])], capture_output=True, text=True, timeout=60)
        try:
            result = json.loads(out.stdout)
        except json.JSONDecodeError:
            print(f"FAIL {page}: no JSON (exit {out.returncode})\n{out.stdout}\n{out.stderr}")
            failed += 1
            continue
        urls = [r["url"] for r in result["requests"]]
        problems = []
        for w in want:
            if not any(u.endswith(w) or u == w for u in urls):
                problems.append(f"not requested: {w}")
        for f in forbid:
            if any(f in u for u in urls):
                problems.append(f"requested but should not be: {f}")
        if result["script_errors"]:
            problems.append("script errors: " + " | ".join(e.splitlines()[0] for e in result["script_errors"]))
        if problems:
            failed += 1
            print(f"FAIL {page}")
            for p in problems:
                print(f"     {p}")
            for r in result["requests"]:
                print(f"     {r['kind']:8} {r['status']:4} {r['url']}")
        else:
            print(f"ok   {page}")
    server.shutdown()
    print(f"{len(only or CASES) - failed} passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
