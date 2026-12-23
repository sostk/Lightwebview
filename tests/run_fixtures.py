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
import time
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)  # -I leaves it out
import websocket_server  # noqa: E402

# page: (URL paths that must be requested, paths that must not)
CASES = {
    "inline.html": (["/stream/inline.m3u8"], []),
    "packed.html": (["https://cdn.example/packed.m3u8"], []),
    "dynamic.html": (["/fixtures/loader.js", "/fixtures/api.json", "/fixtures/stream/dynamic.m3u8?token=abc"], []),
    "iframe.html": (["/fixtures/frame-inner.html", "/fixtures/stream/frame.m3u8"], []),
    "docwrite.html": (["/fixtures/written.js", "/stream/written.m3u8"], []),
    "module.html": (["/fixtures/mod.js", "/fixtures/stream/module.m3u8"], []),
    "kept.html": (["/stream/kept-pass.m3u8"], ["kept-fail"]),
    "upgrades.html": (["/stream/upgrades-pass.m3u8"], ["upgrades-fail"]),
    "importmap.html": (["/fixtures/lib/stream.js", "/stream/importmap-pass.m3u8"], ["importmap-fail", "never.js"]),
    "innerhtml.html": (["/img/poster.jpg", "/stream/dcl.m3u8", "/stream/onload.m3u8"], ["should-not"]),
    "apis.html": (["/stream/apis-pass.m3u8?sid=xyz"], ["apis-fail"]),
    "webcomponents.html": (["/stream/wc-pass.m3u8"], ["wc-fail"]),
    "range.html": (["/stream/range-pass.m3u8"], ["range-fail"]),
    "events.html": (["/stream/events-pass.m3u8"], ["events-fail"]),
    "images.html": (["/stream/images-pass.m3u8", "/render/logo.png"], ["images-fail"]),
    "forms.html": (["/stream/form-urlencoded-pass.m3u8", "/stream/form-multipart-pass.m3u8", "/stream/form-plain-pass.m3u8"],
                   ["-fail"]),
    "redirect-cookie.html": (["/stream/redirect-cookie-pass.m3u8"], ["redirect-cookie-fail"]),
    "texttracks.html": (["/stream/texttracks-pass.m3u8"], ["texttracks-fail"]),
    "select.html": (["/stream/select-pass.m3u8"], ["select-fail"]),
    "gaps.html": (["/stream/gaps-pass.m3u8"], ["gaps-fail"]),
    "idb.html": (["/stream/idb-pass.m3u8"], ["idb-fail"]),
    "workers.html": (["/fixtures/worker.js", "/fixtures/worker-lib.js", "/stream/workers-pass.m3u8"], ["workers-fail"]),
    "streams.html": (["/stream/streams-pass.m3u8"], ["streams-fail"]),
    "decoder.html": (["/stream/decoder-pass.m3u8"], ["decoder-fail"]),
    "crypto.html": (["/stream/crypto-pass.m3u8"], ["crypto-fail"]),
    "websocket-only.html": (["/stream/websocket-only.m3u8"], []),
    "websocket.html": (["/stream/websocket-pass.m3u8"], ["websocket-fail"]),
    "shadow-frames.html": (["/fixtures/frame-in.html?plain", "/fixtures/frame-in.html?open", "/fixtures/frame-in.html?closed", "/fixtures/frame-in.html?late", "/stream/shadow-frames-pass.m3u8"], ["shadow-frames-fail"]),
    "mutations.html": (["/stream/mutations-pass.m3u8"], ["mutations-fail"]),
    "clone.html": (["/stream/clone-pass.m3u8"], ["clone-fail"]),
    "frames.html": (["/stream/frames-pass.m3u8"], ["frames-fail"]),
    "scripts.html": (["/stream/scripts-pass.m3u8"], ["scripts-fail"]),
    "wasm.html": (["/stream/wasm-pass.m3u8"], ["wasm-fail"]),
    "sites.html": (["/stream/sites-pass.m3u8"], ["sites-fail"]),
}
# Extra lwv arguments per page.
ARGS = {"images.html": ["--images"]}
# Script errors a page causes on purpose (text each must contain).
EXPECTED_ERRORS = {"workers.html": ["worker: Error: boom"], "gaps.html": ["Error: on purpose"], "websocket.html": ["(in promise) on purpose"]}


# What forms.html's forms must send (form.html): the fields of each encoding, unchecked box left out.
FORM_FIELDS = [("user", "ana b"), ("pass", "p&=1"), ("keep", "on")]


def form_ok(enc, content_type, body):
    if enc == "urlencoded":
        return content_type.startswith("application/x-www-form-urlencoded") and body == "user=ana+b&pass=p%26%3D1&keep=on"
    if enc == "plain":
        return content_type.startswith("text/plain") and body == "".join(f"{k}={v}\r\n" for k, v in FORM_FIELDS)
    if enc == "multipart":
        if not content_type.startswith("multipart/form-data; boundary="):
            return False
        boundary = content_type.split("boundary=", 1)[1]
        parts = [f'--{boundary}\r\nContent-Disposition: form-data; name="{k}"\r\n\r\n{v}\r\n' for k, v in FORM_FIELDS]
        return body == "".join(parts) + f"--{boundary}--\r\n"
    return False


class Quiet(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass

    # /login: a 302 that sets the session cookie; /account: "pass" if it came with the next request
    def do_GET(self):
        if self.path.startswith("/slow.js"):  # ?ms=DELAY&say=TEXT
            q = dict(urllib.parse.parse_qsl(self.path.partition("?")[2]))
            time.sleep(int(q["ms"]) / 1000)
            body = ("say(%s);" % json.dumps(q["say"])).encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/javascript")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if self.path == "/login":
            self.send_response(302)
            self.send_header("Set-Cookie", "sid=7; Path=/")
            self.send_header("Location", "/account")
            self.send_header("Content-Length", "0")
            self.end_headers()
        elif self.path == "/account":
            body = b"pass" if "sid=7" in self.headers.get("Cookie", "") else b"fail"
            self.send_response(200)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif self.path.startswith("/ws/"):
            websocket_server.serve(self)
        else:
            super().do_GET()

    # /post?enc=...: a form's POST; answered with a 303 to a page that reports what was found
    def do_POST(self):
        path, _, query = self.path.partition("?")
        if path != "/post":
            self.send_error(404)
            return
        enc = dict(p.split("=", 1) for p in query.split("&") if "=" in p).get("enc", "")
        body = self.rfile.read(int(self.headers.get("Content-Length", 0))).decode()
        ok = form_ok(enc, self.headers.get("Content-Type", ""), body) and self.headers.get("Origin", "").startswith("http://127.0.0.1:")
        self.send_response(303)
        self.send_header("Location", f"/fixtures/post-result.html?enc={enc}&ok={1 if ok else 0}")
        self.send_header("Content-Length", "0")
        self.end_headers()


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
        errors = [e for e in result["script_errors"] if not any(x in e for x in EXPECTED_ERRORS.get(page, []))]
        if errors:
            problems.append("script errors: " + " | ".join(e.splitlines()[0] for e in errors))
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
