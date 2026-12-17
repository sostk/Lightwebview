#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Opens pages several times with lwv and one cache folder: what is asked of the server again, and how.

usage: run_cache.py <path to lwv>
"""
import email.utils
import http.server
import json
import os
import subprocess
import sys
import tempfile
import threading
import time

PAGE = """<script>
const get = (u, o) => fetch(u, o).then((r) => r.text(), () => 'failed');
(async () => {
  const a = [];
  for (const u of ['/long', '/expires', '/etag', '/date', '/never', '/plain', '/nocache', '/old', '/vary', '/star', '/cookie', '/moved', '/big']) a.push((await get(u)).slice(0, 20));
  a.push(await get('/long', { cache: 'no-store' }), await get('/never', { cache: 'only-if-cached' }), await get('/old', { cache: 'force-cache' }));
  a.push(await get('/ranged', { headers: { Range: 'bytes=0-1' } }));
  a.push(document.cookie);
  new Image().src = '/answers?' + encodeURIComponent(JSON.stringify(a));
})();
</script>"""
log = []


class Server(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        path = self.path.split("?")[0]
        tag, since = self.headers.get("If-None-Match"), self.headers.get("If-Modified-Since")
        log.append(path + (" tag" if tag else "") + (" since" if since else ""))
        now = time.time()
        h, body = {"Content-Type": "text/plain"}, path.encode()
        stamp = email.utils.formatdate(now - 9000, usegmt=True)
        if path == "/page":
            h["Content-Type"], body = "text/html", PAGE.encode()
        elif path in ("/long", "/ranged"):
            h["Cache-Control"] = "public, max-age=600"
        elif path == "/expires":
            h["Expires"] = email.utils.formatdate(now + 600, usegmt=True)
        elif path == "/etag":
            h["ETag"] = '"1"'
        elif path == "/date":
            h["Last-Modified"] = stamp
        elif path == "/never":
            h["Cache-Control"] = "no-store, max-age=600"
        elif path == "/nocache":
            h["Cache-Control"], h["ETag"] = "no-cache, max-age=600", '"1"'
        elif path == "/old":
            h["Cache-Control"], h["Age"], h["ETag"] = "max-age=600", "700", '"1"'
        elif path == "/vary":
            h["Cache-Control"], h["Vary"] = "max-age=600", "User-Agent, Referer"
        elif path == "/star":
            h["Cache-Control"], h["Vary"] = "max-age=600", "*"
        elif path == "/cookie":
            h["Cache-Control"], h["Set-Cookie"] = "max-age=600", "seen=1"
        elif path == "/moved":
            self.send_response(302)
            self.send_header("Location", "/long")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        elif path == "/big":
            h["Cache-Control"], body = "max-age=600", b"x" * 5000000
        same = (tag == '"1"') or (since and since != "0" and path == "/date")
        self.send_response(304 if same else 200)
        for k, v in h.items():
            self.send_header(k, v)
        if not same:
            self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if not same:
            self.wfile.write(body)

    def log_message(self, *args):
        pass


server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Server)
threading.Thread(target=server.serve_forever, daemon=True).start()
base = f"http://127.0.0.1:{server.server_port}"
failed = 0


def check(what, got, want):
    global failed
    if got != want:
        failed += 1
        print(f"FAIL {what}\n  got  {got}\n  want {want}")


def visit(folder, *extra):
    log.clear()
    out = subprocess.run([sys.argv[1], base + "/page", "--json", "--timeout", "8000", *(["--cache", folder] if folder else []), *extra], capture_output=True, text=True, timeout=60)
    sent = [x for x in log if x not in ("/page", "/answers")]
    answers = [r["url"] for r in json.loads(out.stdout)["requests"] if "/answers" in r["url"]]
    return sent, answers[0].partition("?")[2] if answers else None


first = ["/long", "/expires", "/etag", "/date", "/never", "/plain", "/nocache", "/old", "/vary", "/star", "/cookie", "/moved", "/big", "/long", "/ranged"]
again = ["/etag tag", "/date since", "/never", "/plain", "/nocache tag", "/old tag", "/star", "/cookie", "/moved", "/big", "/long", "/ranged"]
with tempfile.TemporaryDirectory() as t:
    cache = os.path.join(t, "deep", "cache")
    sent, a1 = visit(cache)
    check("first visit", sent, first)
    sent, a2 = visit(cache)
    check("second visit", sent, again)
    check("answers", a2, a1)
    if not a1 or "failed" not in a1:
        failed += 1
        print("FAIL only-if-cached", a1)
    check("folder is the user's only", oct(os.stat(cache).st_mode & 0o777), "0o700")
    texts = b"".join(open(os.path.join(cache, f), "rb").read() for f in os.listdir(cache))
    check("no cookie in the files", b"seen=1" in texts, False)
    check("no file left half-written", [f for f in os.listdir(cache) if f.startswith("new-")], [])
    # Damaged files are not used.
    for f in os.listdir(cache):
        p = os.path.join(cache, f)
        data = open(p, "rb").read()
        open(p, "wb").write(data[:-1] + b"#" if len(f) % 2 == 0 else data[:-1])
    sent, a3 = visit(cache)
    check("damaged", sent, first)
    check("answers after damage", a3, a1)
    for f in os.listdir(cache):
        open(os.path.join(cache, f), "wb").close()
    sent, a4 = visit(cache)
    check("emptied files", sent, first)
    sent, _ = visit(cache, "--ua", "another")
    check("another user agent", "/vary" in sent and "/expires" not in sent, True)
    visit(cache)
    # Several at once.
    results = []
    threads = [threading.Thread(target=lambda: results.append(subprocess.run([sys.argv[1], base + "/page", "--json", "--timeout", "8000", "--cache", cache], capture_output=True).returncode)) for _ in range(6)]
    [x.start() for x in threads]
    [x.join() for x in threads]
    check("six at once", results, [0] * 6)
    check("still usable", visit(cache)[0], again)
    sent, a5 = visit(None)
    check("no cache", [x for x in sent if x == "/expires"], ["/expires"])
print("ok" if not failed else f"{failed} failed")
sys.exit(1 if failed else 0)
