#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Drives lwv-host: answers in a server's place, host names looked up for it, blocking, evaluate.

usage: run_host.py <path to lwv-host>
"""
import base64
import http.server
import subprocess
import sys
import threading


def enc(s):
    return base64.b64encode(s.encode()).decode() or "-"


def dec(s):
    return "" if s == "-" else base64.b64decode(s).decode()


class Page(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = b"<title>t</title><script src='/own.js'></script><script src='/blocked.js'></script>"
        ok = self.path == "/page"
        self.send_response(200 if ok else 404)
        self.send_header("Content-Type", "text/html")
        self.end_headers()
        self.wfile.write(body if ok else b"")

    def log_message(self, *args):
        pass


server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Page)
threading.Thread(target=server.serve_forever, daemon=True).start()
port = server.server_port
host = subprocess.Popen([sys.argv[1], "--ua", "test"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
threading.Timer(30, host.kill).start()


def send(line):
    host.stdin.write(line + "\n")


seen, value, missing = [], None, None
send(f"load {enc(f'http://made-up.example:{port}/page')} {enc('X-Test' + chr(10) + '1' + chr(10))}")
for line in host.stdout:
    f = line.split()
    if f[0] == "dns":
        name = dec(f[2])
        seen.append("dns " + name)
        send(f"ans {f[1]} " + ("127.0.0.1" if name == "made-up.example" else "none"))
    elif f[0] == "req":
        path = dec(f[4]).split("/")[-1]
        seen.append("req " + path)
        if path == "own.js":
            send(f"ans {f[1]} serve 200 {enc('text/javascript')} {enc('window.own = 41 + 1')}")
        else:
            send(f"ans {f[1]} " + ("block" if path == "blocked.js" else "allow"))
    elif f[0] == "finish" and value is None:
        send(f"eval 5 {enc('own + document.title')}")
    elif f[0] == "eval":
        value = dec(f[2])
        send(f"load {enc('http://nowhere.example/')} -")
        value = value or "?"
    if f[0] == "finish" and "nowhere" in dec(f[1]):
        missing = dec(f[2])
        break
send("quit")
host.stdin.close()
host.wait()
want = ["dns made-up.example", "req page", "req own.js", "req blocked.js"]
ok = all(w in seen for w in want) and value == '"42t"' and missing and "resolve" in missing.lower()
print("ok" if ok else f"FAIL seen {seen} value {value} missing {missing}")
sys.exit(0 if ok else 1)
