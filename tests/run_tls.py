#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""A server whose certificate nobody vouches for is refused on every connection, not only on the first (later ones
share the first one's list of authorities); no network is needed.

usage: run_tls.py <path to lwv>
"""
import http.server
import json
import ssl
import subprocess
import sys
import tempfile
import threading

# A key and its self-signed certificate for 127.0.0.1, made for this test only.
PEM = """-----BEGIN PRIVATE KEY-----
MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgcLdqVo5P3UDtcohX
jUCmu3LG+e5Ezg5DVtG6uGxCJHuhRANCAAQi2fOM1nVyeHzAQpjskfb0QB/Pk4Wd
1lXcQbhvarQga2CYW9i3mwuH3NnAIwPPX4KcrSd7jhMJu4g7NjtkspNu
-----END PRIVATE KEY-----
-----BEGIN CERTIFICATE-----
MIIBjzCCATagAwIBAgIUZB75mG2cfTdQCHZweCKfQHF83TswCgYIKoZIzj0EAwIw
FDESMBAGA1UEAwwJMTI3LjAuMC4xMCAXDTI2MTIxNzA5MjAwNFoYDzIxMjYxMTIz
MDkyMDA0WjAUMRIwEAYDVQQDDAkxMjcuMC4wLjEwWTATBgcqhkjOPQIBBggqhkjO
PQMBBwNCAAQi2fOM1nVyeHzAQpjskfb0QB/Pk4Wd1lXcQbhvarQga2CYW9i3mwuH
3NnAIwPPX4KcrSd7jhMJu4g7NjtkspNuo2QwYjAdBgNVHQ4EFgQUpRVOj/6GNYT7
NNh7ks869BCUWyYwHwYDVR0jBBgwFoAUpRVOj/6GNYT7NNh7ks869BCUWyYwDwYD
VR0TAQH/BAUwAwEB/zAPBgNVHREECDAGhwR/AAABMAoGCCqGSM49BAMCA0cAMEQC
IAzcxRBgaHfDdYKa2iEASxF6UPpe6MwFQNptOMGTj/cGAiBhlceefIMoHdHhE06t
qinHh5n4rGWI4FGIrqoymyfGGg==
-----END CERTIFICATE-----
"""
served = []


class Server(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        served.append(self.path)
        body = b"1"
        if self.path == "/page":
            body = "".join(f"<script src='https://127.0.0.1:{s.server_port}/secret.js'></script>" for s in secure).encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/html")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


class Quiet(http.server.ThreadingHTTPServer):
    def handle_error(self, *args):  # refused handshakes
        pass


with tempfile.NamedTemporaryFile("w", suffix=".pem") as f:
    f.write(PEM)
    f.flush()
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(f.name)
plain = Quiet(("127.0.0.1", 0), Server)
secure = [Quiet(("127.0.0.1", 0), Server) for _ in range(12)]  # more than there are network threads
for s in secure:
    s.socket = context.wrap_socket(s.socket, server_side=True, do_handshake_on_connect=False)
for s in [plain, *secure]:
    threading.Thread(target=s.serve_forever, daemon=True).start()
out = subprocess.run([sys.argv[1], f"http://127.0.0.1:{plain.server_port}/page", "--json", "--timeout", "15000"], capture_output=True, text=True, timeout=60)
asked = [r["status"] for r in json.loads(out.stdout)["requests"] if "secret" in r["url"]]
ok = asked == [0] * len(secure) and served == ["/page"]
print("ok" if ok else f"FAIL asked {asked} served {served}")
sys.exit(0 if ok else 1)
