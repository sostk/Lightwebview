# SPDX-License-Identifier: MIT
"""A WebSocket server for websocket.html: /ws/<what to do>."""
import base64
import hashlib
import struct
import time


def frame(opcode, data=b"", last=True, masked=False):
    n = len(data)
    size = bytes([n]) if n < 126 else b"\x7e" + struct.pack(">H", n) if n < 65536 else b"\x7f" + struct.pack(">Q", n)
    return bytes([(0x80 if last else 0) | opcode]) + (bytes([size[0] | 0x80]) + size[1:] + b"\0\0\0\0" if masked else size) + data


def read_frame(f):
    """(opcode, data), or None at the end. The client must mask."""
    head = f.read(2)
    if len(head) < 2:
        return None
    n = head[1] & 127
    if n > 125:
        n = int.from_bytes(f.read(2 if n == 126 else 8), "big")
    assert head[1] & 0x80, "not masked"
    mask, data = f.read(4), f.read(n)
    return head[0] & 15, (int.from_bytes(data, "big") ^ int.from_bytes((mask * (n // 4 + 1))[:n], "big")).to_bytes(n, "big")


def serve(h):
    """h: a BaseHTTPRequestHandler whose request is for /ws/..."""
    what, f, out = h.path.split("/")[2], h.rfile, h.connection.sendall
    h.close_connection = True
    if what == "refuse":
        h.send_error(403)
        return
    key = h.headers["Sec-WebSocket-Key"]
    accept = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
    if what == "wrongkey":
        accept = "AAAA"
    asked = [p.strip() for p in h.headers.get("Sec-WebSocket-Protocol", "").split(",") if p.strip()]
    lines = ["HTTP/1.1 101 Switching Protocols", "upgrade: WebSocket", "Connection: keep-alive, Upgrade", f"Sec-WebSocket-Accept: {accept}"]
    if what == "protocol":
        lines.append(f"Sec-WebSocket-Protocol: {asked[1]}")
    if what == "cookie":
        lines.append("Set-Cookie: fromsocket=1; Path=/")
    if what == "slow":
        time.sleep(1)
    first = frame(1, b"at once") if what == "atonce" else b""  # in the same packet as the answer
    out("\r\n".join(lines + ["", ""]).encode() + first)
    if what == "about":
        out(frame(1, f"{h.headers.get('Origin')} {h.headers.get('Cookie')} {h.headers.get('Sec-WebSocket-Version')}".encode()))
    elif what == "pieces":  # a ping between them, whose answer must repeat its data
        out(frame(1, "splé".encode()[:4], last=False) + frame(9, b"still there?") + frame(0, "splé".encode()[4:], last=False))
        answer = read_frame(f)
        out(frame(0, b"it" if answer == (10, b"still there?") else b" no pong"))
    elif what == "gone":
        return
    elif what == "bye":
        out(frame(8, struct.pack(">H", 4321) + "adiós".encode()))
    elif what in ("badutf8", "masked", "reserved", "loose"):
        out({"badutf8": frame(1, b"\xff\xfe"), "masked": frame(1, b"x", masked=True), "reserved": b"\xf1\x01x", "loose": frame(0, b"x")}[what])
    while (got := read_frame(f)) is not None:
        op, data = got
        if op == 8:
            if what != "bye":
                out(frame(8, data))
            return
        if op in (1, 2):
            out(frame(op, data))
