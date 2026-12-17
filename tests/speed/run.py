#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Times what pages do (speed.html) with one or more builds of lwv, turn about: the best of each part, in ms.

usage: run.py [--turns N] [--rounds N] <path to lwv, or a command in quotes>...
"""
import functools
import http.server
import os
import shlex
import subprocess
import sys
import threading

args, turns, rounds = sys.argv[1:], 3, 7
while args and args[0].startswith("--"):
    if args[0] == "--turns":
        turns = int(args[1])
    else:
        rounds = int(args[1])
    args = args[2:]
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


class Quiet(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *a):
        pass


server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), functools.partial(Quiet, directory=ROOT))
threading.Thread(target=server.serve_forever, daemon=True).start()
url = f"http://127.0.0.1:{server.server_port}/tests/speed/speed.html?rounds={rounds}"
best = [{} for _ in args]
for _ in range(turns):
    for i, command in enumerate(args):
        out = subprocess.run([*shlex.split(command), url, "--console", "--timeout", "600000"], capture_output=True, text=True)
        if "FAILED" in out.stderr or "console.log: total" not in out.stderr:
            sys.exit(f"{command}: {out.stderr[-600:]}")
        for line in out.stderr.splitlines():
            f = line.split()
            if line.startswith("console.log: ") and len(f) == 3 and f[1] != "total":
                best[i][f[1]] = min(float(f[2]), best[i].get(f[1], 1e9))
for name in best[0]:
    print(f"{name:10}" + "".join(f"{b[name]:9.1f}" for b in best))
print(f"{'total':10}" + "".join(f"{sum(b.values()):9.1f}" for b in best))
