#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Drives lwv-view offscreen over the pages in tests/render and checks what the pages log.

    run_viewer.py path/to/lwv-view [--shots DIR]

Needs ffmpeg (with libx264 and libmp3lame) to make the test media the first time.
"""
import functools
import json
import http.server
import os
import re
import shutil
import struct
import tempfile
import subprocess
import sys
import threading
import time
import zlib

HERE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "render")


def make_media():
    def ff(*args):
        subprocess.run(["ffmpeg", "-loglevel", "error", "-y", *args], check=True, cwd=HERE)
    if not os.path.exists(os.path.join(HERE, "clip.mp4")):
        ff("-f", "lavfi", "-i", "testsrc2=size=1280x720:rate=30", "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000",
           "-t", "8", "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac", "-b:a", "96k", "-movflags", "+faststart", "clip.mp4")
    if not os.path.exists(os.path.join(HERE, "hls", "index.m3u8")):
        os.makedirs(os.path.join(HERE, "hls"), exist_ok=True)
        ff("-i", "clip.mp4", "-c", "copy", "-f", "hls", "-hls_time", "2", "-hls_playlist_type", "vod", "hls/index.m3u8")
    # MediaSource: DASH segments, 2 s each, keyframes every second; fMP4 (H.264, AAC) and WebM (VP9, Opus).
    for kind, video, audio in (("mp4", ["-c:v", "libx264", "-pix_fmt", "yuv420p"], ["-c:a", "aac", "-b:a", "96k"]),
                               ("webm", ["-c:v", "libvpx-vp9", "-deadline", "realtime", "-cpu-used", "8", "-b:v", "600k"],
                                ["-c:a", "libopus", "-b:a", "64k", "-dash_segment_type", "webm"])):
        if not os.path.exists(os.path.join(HERE, "mse", kind, "index.mpd")):
            os.makedirs(os.path.join(HERE, "mse", kind), exist_ok=True)
            ff("-f", "lavfi", "-i", "testsrc2=size=640x360:rate=30", "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000",
               "-t", "8", *video, "-g", "30", "-keyint_min", "30", "-sc_threshold", "0", *audio, "-f", "dash", "-seg_duration", "2",
               "-use_template", "1", "-use_timeline", "0", "-init_seg_name", "init-$RepresentationID$.$ext$",
               "-media_seg_name", "seg-$RepresentationID$-$Number$.$ext$", "mse/%s/index.mpd" % kind)
    if not os.path.exists(os.path.join(HERE, "muxed.mp4")):
        ff("-i", "clip.mp4", "-vf", "scale=640:360", "-g", "30", "-c:v", "libx264", "-profile:v", "baseline", "-c:a", "copy",
           "-movflags", "frag_keyframe+empty_moov+default_base_moof", "muxed.mp4")
    if not os.path.exists(os.path.join(HERE, "frames.mp4")):  # a fragment for each frame
        ff(*[x for c in ("red", "green", "blue", "yellow") for x in ("-f", "lavfi", "-i", "color=%s:size=320x180:rate=30:duration=1" % c)],
           "-filter_complex", "concat=n=4,format=yuv420p", "-c:v", "libx264", "-g", "30", "-keyint_min", "30", "-bf", "2", "-b_strategy", "0",
           "-movflags", "frag_every_frame+empty_moov+default_base_moof", "frames.mp4")
    if not os.path.exists(os.path.join(HERE, "tone.mp3")):
        ff("-f", "lavfi", "-i", "sine=frequency=660:sample_rate=44100", "-t", "3", "-c:a", "libmp3lame", "tone.mp3")


def make_fonts():
    """serif.woff (a bundled font packed as WOFF) and broken.woff2 (one cut short), for webfonts.html."""
    fonts = os.path.join(HERE, "fonts")
    with open(os.path.join(HERE, "..", "..", "third_party", "liberation", "LiberationSerif-Bold.ttf"), "rb") as f:
        d = f.read()
    n = struct.unpack(">H", d[4:6])[0]
    dirs, body = b"", b""
    for i in range(n):
        tag, check, at, size = struct.unpack(">4sIII", d[12 + i * 16:28 + i * 16])
        raw = d[at:at + size]
        packed = zlib.compress(raw, 9)
        packed = packed if len(packed) < size else raw
        dirs += struct.pack(">4sIIII", tag, 44 + 20 * n + len(body), len(packed), size, check)
        body += packed + b"\0" * (-len(packed) % 4)
    with open(os.path.join(fonts, "serif.woff"), "wb") as f:
        f.write(struct.pack(">4s4sIHHIHHIIIII", b"wOFF", d[:4], 44 + 20 * n + len(body), n, 0, len(d), 1, 0, 0, 0, 0, 0, 0) + dirs + body)
    with open(os.path.join(fonts, "comfortaa.woff2"), "rb") as f, open(os.path.join(fonts, "broken.woff2"), "wb") as out:
        out.write(f.read(9000))


ENDED = []


def slow(h):
    """/slow/drip?n=N: N pieces, 120 ms apart (&hold=MS first, &cut: ends too early). /slow/events: a text/event-stream."""
    q = h.path.partition("?")[2]
    get = lambda k, d=0: int((re.search(r"\b%s=(\d+)" % k, q) or [0, d])[1])
    if h.path == "/slow/ended":
        body = ",".join(sorted(ENDED)).encode()
        h.send_response(200), h.send_header("Content-Length", str(len(body))), h.end_headers()
        return h.wfile.write(body)
    h.protocol_version = "HTTP/1.1"
    h.close_connection = True
    piece = lambda b: (h.wfile.write(b"%x\r\n%s\r\n" % (len(b), b)), h.wfile.flush())
    try:
        if h.path.startswith("/slow/events"):
            again = h.headers.get("Last-Event-ID")
            h.send_response(200), h.send_header("Content-Type", "text/event-stream; charset=utf-8"), h.send_header("Transfer-Encoding", "chunked"), h.end_headers(), h.wfile.flush()
            if "quiet" in q:
                for _ in range(100):
                    time.sleep(0.1), piece(b": nothing\n\n")
            elif again is None:
                for b in ("retry: 300\n: a comment\n\ndata: one\n\nda", "ta: two\r\ndata:2\r", "\n\r\nid: 7\ndata:  caf\u00e9\n\nevent: tick\ndata: a\n\nevent: tick\n\ndata\n\n", "data: never ended\n"):
                    piece(b.encode("utf-8")), time.sleep(0.05)
            else:
                piece(("event: tick\ndata: again %s\n\nevent: tick\ndata: last\n\ndata: after\n\n" % again).encode()), time.sleep(1)
        else:
            time.sleep(get("hold") / 1000)
            h.send_response(200), h.send_header("Content-Type", "text/plain"), h.send_header("X-Content-Type-Options", "nosniff"), h.send_header("Cache-Control", "no-store"), h.send_header("Transfer-Encoding", "chunked"), h.end_headers(), h.wfile.flush()
            n = get("n")
            for i in range(n):
                piece(b"[1,2]" if "json" in q and i == 0 else b" " if "json" in q else b"%d;" % i)
                time.sleep(0.12)
            if "cut" in q:
                return
        h.wfile.write(b"0\r\n\r\n")
    except OSError:
        if "mark" in q:
            ENDED.append(re.search(r"mark=(\w+)", q)[1])


class Quiet(http.server.SimpleHTTPRequestHandler):
    def do_GET(self):
        if self.path.endswith("?slow"):  # late-styles.html
            time.sleep(3)
        if self.path.endswith("?slowish"):  # modules.html
            time.sleep(0.4)
        if self.path.startswith("/slow/"):
            return slow(self)
        super().do_GET()

    def end_headers(self):
        if self.path.endswith("?cors"):  # canvas-live.html: a picture other sites may read
            self.send_header("Access-Control-Allow-Origin", "*")
        super().end_headers()

    def log_message(self, *args):
        pass


# (page, kit input script, log lines that must appear in order). Script coordinates are the kit's
# 1920x1080 logical space: CSS px x 1.5 at the default 1280 px viewport.
# Every line a page logs (after its word), in order, as Chrome logged it for the same keys.
def lines_of(name, word="typing: "):
    with open(os.path.join(HERE, name), encoding="utf-8") as f:
        return [re.escape(word + l) + r"\n" for l in f.read().splitlines()]


# What picture.html logs: as Chrome on a screen of 1.5 pixels to one of CSS, but that AVIF is not shown here (f).
PICTURE = [
    'a: w800.png 300x150 300.0x150.0 true',
    'b: w400.png 200x100 200.0x100.0 true',
    'c: w200.png 100x50 100.0x50.0 true',
    'd: w200.png 100x50 100.0x50.0 true',
    'e: w200.png 133x66 133.3x66.7 true',
    'f: w400.png 100x50 100.0x50.0 true',
    'g: w200.png 200x100 50.0x25.0 true',
    'h: w400.png 400x200 400.0x200.0 true',
    'i: w400.png 160x80 80.0x40.0 true',
    'j: w400.png 320x160 320.0x160.0 true',
    'a: w200.png 100x50 100.0x50.0 true',
    'a: w100.png 100x50 100.0x50.0 true',
    'f: w200.png 200x100 200.0x100.0 true',
    'made: w400.png 200x100 200.0x100.0 true',
    'broken: 0',
    'shown',
]

# What streams.html logs in Chrome.
STREAMS = [
    'fetch in pieces: true true 0;1;2;3; true',
    'fetch whole: 0;1;2; 2',
    'aborted: AbortError',
    'aborted before it began: TypeError enough',
    'the server saw both end: a,b',
    'cut off: TypeError',
    'nothing in it: 200 ""',
    'xhr: 1/0 2/200 3 4/200 load loadend many "0;1;2;3;4;"',
    'xhr timeout: 1/0 2/200 3 4/0 timeout loadend few ""',
    'xhr aborted: 1/0 2/200 3 4/0 abort loadend few ""',
    'xhr cut off: 1/0 2/200 3 4/0 error loadend many ""',
    'xhr long: 1/0 2/200 3 4/200 load loadend few "0;"',
    'source: 0 true false 1',
    'events: open1 | "one"#true | "two\\n2"#true | " café"#7true | tick a | ""#7true | error0 | open1 | tick again 7 | tick last | 2',
    'not events: 2',
    'beside five that last: 0;',
    'all streamed',
]

# What dom-more.html logs in Chrome.
DOM_MORE = [
    'table: h,12,3,f,1,0,1,2,1,c',
    'made: <caption></caption><thead><tr></tr></thead><tbody><tr><td>y</td></tr><tr><td>x</td></tr></tbody><tfoot></tfoot>',
    'gone: <tbody><tr></tr></tbody>',
    'range: IndexSizeError',
    'label: true,true,1706918400000',
    'attributes: 3,id,7,z,p,true,2,true,true',
    'attribute moved: ho,true,ho,,false',
    'attribute of another: InUseAttributeError',
    '//table[@id="t"]/tbody/tr[2]/td: td',
    'count(//li): 3',
    '//li[last()]/preceding-sibling::*[1]/@class: @class',
    "//p[contains(., 'two')]/b: b",
    '//p/text(): "one " " three"',
    "string(//li[@class='on']): 2",
    '//li[position() > 1 and not(@class)]: li',
    "normalize-space('  a  b '): a b",
    '//b/ancestor::*[last() - 1]: body',
    '//p/@*: @id @class @data-n',
    '(//b | //caption)[1]: caption',
    "id('p')/b: b",
    '3 + 4 * 2 - -1: 12',
    '10 div 4 mod 2: 0.5',
    "translate('bar', 'abc', 'AB'): BAr",
    "substring('12345', 2, 3): 234",
    '//ul/li[2]/following-sibling::li = 3: true',
    '//*[name() = "ul"]: ul',
    '/html/body/table[1]/thead//th: th',
    "concat('a', 1 = 1, 2.50): atrue2.5",
    '//comment(): #comment #comment',
    './/td[. > 1]: td td',
    "string-length('abc'): 3",
    'snapshot: 3,3',
    'relative: li',
    'not XPath: SyntaxError',
    'iterator: p,b,b',
    'marks: 5,1,4,1,1,1,2',
    'no such mark: SyntaxError',
    'matrix: matrix(2, 0, 0, 2, 3, 4),1,1',
    'not a matrix: SyntaxError',
    'xml: true',
    'namespaces: http://www.w3.org/2000/svg,http://www.w3.org/2000/svg,http://www.w3.org/1999/xhtml,2,<label xmlns="http://www.w3.org/1999/xhtml" id="l" for="i">x</label>',
    'rules: rgb(1, 2, 3),important,true,true,true,4px,rgb(9, 8, 7),rgb(9, 8, 7)',
    'tokens: true,noopener,x,0',
    'aria: n,false,',
    'visible: true,false',
    'tasks: high,mid,low AbortError',
    'locks: 1+,3-,1,2+,2,4+,5+,4,5',
    'all said',
]

CASES = [
    # Typing: keys, the caret, values, what forms check and send, a page that tracks values as React does, a list of
    # suggestions; then the same list by the remote alone, and what is said beside a field left empty.
    ("typing.html", "wait@900,click@450:60,wait@250,text@X,wait@60,Left,wait@60,Left,wait@60,Backspace,wait@60,Delete,wait@60,Home,wait@60,text@z,wait@60,Return,wait@60,click@450:240,wait@250,text@q,wait@60,text@@,wait@60,text@w,wait@60,text@.,wait@60,text@e,wait@60,click@450:60,wait@250,Return,wait@60,click@450:330,wait@250,text@a,wait@60,text@b,wait@60,text@c,wait@60,text@d,wait@60,text@e,wait@60,text@f,wait@60,click@450:150,wait@250,text@1,wait@60,text@a,wait@60,text@.,wait@60,text@5,wait@60,click@450:570,wait@250,text@-,wait@60,Return,wait@60,text@k,wait@60,click@52:667,wait@250,click@450:750,wait@250,click@450:840,wait@250,click@450:930,wait@250,text@h,wait@60,text@i,wait@60,click@450:1020,wait@250,text@a,wait@60,Down,wait@60,Down,wait@60,Return,wait@60,wait@400,F13", lines_of("typing.txt")),
    ("typing.html", "wait@900,Up,wait@100,Down,wait@60,Down,wait@60,Down,wait@60,Down,wait@60,Down,wait@60,Down,wait@60,Down,wait@60,Down,wait@60,Down,wait@60,Down,wait@60,Down,wait@100,Return,wait@200,text@a,wait@200,Down,wait@200,Down,wait@200,Up,wait@100,Return,wait@200,Up,wait@200,F13",
     [r"focus combo", r"input combo insertText", r"keydown combo ArrowDown", r"keydown combo ArrowDown", r"keydown combo ArrowUp", r"picked alpha", r"blur combo", r"focus react"]),
    ("page.html", "wait@3000,move@873:779,click@873:779,wait@1500,wait@10",
     [r"video loadedmetadata at 0\.00 size 1280x720 duration 8",
      r"video playing",
      r"button clicked; paused=true",
      r"video pause at [1-3]\."]),
    ("media2.html", "wait@4000,wait@10",
     [r"(a|h) playing", r"at 2s: a 1\.\d+, h 1\.\d+", r"a ended at 3\.00"]),
    ("page.html", "wait@2000,move@488:167,click@488:167,wait@1500,wait@10",
     [r"other page loaded"]),
    # Six players opening their audio on six threads at once (crashed before SDL audio set-up was serialized).
    ("many.html", "wait@2500,wait@10", [r"all 6 playing"]),
    # MediaSource: segments appended to a video and an audio SourceBuffer; buffered, play, a seek, the end.
    ("mse.html?mp4", "wait@6000,wait@10",
     [r"mp4 supported true,true av1 false", r"buffered video 0\.\d-8\.\d audio 0\.0-8\.0", r"mse playing",
      r"seeked to 5", r"after the seek 5\.\d", r"ended at 8\.\d"]),
    ("mse.html?webm", "wait@6000,wait@10",
     [r"webm supported true,true", r"buffered video 0\.0-8\.0 audio 0\.0-8\.0", r"mse playing", r"seeked to 5",
      r"ended at 8\.\d"]),
    # Thumbnails as YouTube lays them out: hidden until load adds a class, absolute, object-fit, padding boxes.
    ("thumbs.html", "wait@2200,wait@10", [r"thumb loaded 64x64"]),
    # SVG: inline (CSS currentColor fill, own colours), a file, a data: URL; images keep their CSS size.
    ("svg.html", "wait@2200,wait@10", [r"svg sizes: icon 48x48, inline 96x48, file 40x20, data 30x30"]),
    ("pointer.html", "wait@900,move@60:30,wait@60,click@60:30,wait@150,move@400:90,wait@150,click@90:210,wait@400,F13",
     [r"ready", r"click: mouseenter a \| mouseenter b \| PointerEvent pointerdown b 0 1 0 mouse true true \| MouseEvent mousedown b 0 1 1  true true",
      r"PointerEvent pointerup b 0 0 0 mouse true true \| MouseEvent mouseup b 0 0 1  true true \| PointerEvent click b 0 0 1 mouse true true",
      r"moved \d+,60: mouseleave b", r"in the frame: mouseleave a \| frame mouseover 60,40 60,140 \| frame mousedown 60,40 60,140 \| frame click 60,40 60,140"]),
    ("computed.html", "wait@900,F13", [r"computed styles: 489 values, 0 differ"]),
    ("observers.html", "wait@2200,F13",
     [r"not print -> true", r"\(400px < width <= 1280px\) -> true", r"\(max-width:10em\) -> false", r"\(foo:bar\) -> false", r"\(not \(hover:none\)\) -> true",
      r"supports \(display:grid\) and \(not \(foo:bar\)\) true", r"supports foo,bar false", r"ro 10,10,200,100 220", r"io false 0.00 0,900,220,120 / 0,0,0,0",
      r"scroll 250 true true", r"io true 0.58 0,650,220,120 / 0,650,220,70", r"scroll 500 true true", r"io true 1.00", r"ro 10,10,300,100 320", r"frame now 350x100",
      r"scroll 0 true true", r"io false"]),
    ("svg-css.html", "wait@1500,wait@10", [r"svg-css ready"]),
    # Parsed stylesheets are cached between builds: an @import that arrives later, a class change, a new sheet.
    ("cache.html", "wait@4500,wait@10",
     [r"cache step 1: 300x40", r"cache step 2: 500x40", r"cache step 3: 500x77", r"cache step 4: 222x11",
      r"cache step 5: 345x77"]),
    # Partial updates: only the changed subtrees are styled again, and each result matches a full build.
    # lwv-embed (--embed): a WebView below kit buttons, inset from the screen's edges. Its viewport is the
    # view's shape; a click on the page, after three wheel notches, lands in page pixels (canvas 1920
    # wide, 48 px margins: x 960 is (960 - 48) / 1.425 = 640); the Title button asks the page.
    ("embed:embed.html", "wait@2500,move@580:80,click@580:80,wait@600,move@960:700,wheel@-3,wait@300,click@960:700,wait@800,wait@10",
     [r"embed viewport 1280x6\d\d", r'title: "Embedded page"', r"embed click at 640,\d+ scrolled 360"]),
    # Page events and messages (lwv-embed logs them; block=blocked cancels navigations to such URLs):
    # lwvHost both ways, the title, pushState, a #fragment, history.back() within the page (popstate,
    # hashchange), a cancelled navigation, a load of another page.
    ("embed:nav.html|block=blocked", "wait@4500,wait@10",
     [r"load started \S+/nav\.html", r"load finished \S+/nav\.html", r"message: hello from page",
      r"nav: page got pong: hello from page", r"title changed: Nav one", r"url \S+/nav\.html\?step=",
      r"nav: pushed \?step=1 length 2", r"url \S+#part", r"nav: scrolled true", r"nav: hashchange to #part", r"nav: onmessage calls 1\n",
      r"nav: popstate \{\"n\":1\} at \?step=1", r"url \S+/nav\.html\n", r"nav: popstate null at",
      r"nav2\.html\?blocked cancelled", # (the app hears of the navigation on another thread than the page's log comes on)
      r"nav2\.html allowed[\s\S]*nav: still here at /nav\.html|nav: still here at /nav\.html[\s\S]*nav2\.html allowed",
      r"load started \S+/nav2\.html", # (the title and the end of the load come in either order)
      r"load finished \S+/nav2\.html[\s\S]*title changed: Nav two|title changed: Nav two[\s\S]*load finished \S+/nav2\.html"]),
    # Remote focus in the page: the arrows move between links and the field, OK on the field opens the
    # keyboard (typed text, Backspace, Enter submits), OK on a link follows it.
    ("focus.html", "wait@1200,Down,Right,Down,Return,wait@300,text@helo,Backspace,text@lo,wait@300,Return,wait@300,Down,Return,wait@400",
     [r"focus: in one active one", r"focus: in two active two", r"focus: in q active q",
      r'focus: input insertText "helo"', r'focus: input deleteContentBackward "hel"', r'focus: input insertText "hello"',
      r"focus: key Enter", r'focus: change "hello"', r"focus: submit q=hello via \n", r"focus: in three active three",
      r"focus: hash #three"]),
    # position: fixed: a header stays put when the page scrolls (its box, and a click on it), a fixed bar in an
    # iframe belongs to the iframe, and fixed boxes do not make the page taller.
    ("fixed.html", "wait@1200,move@150:45,click@150:45,wait@300,move@600:450,click@600:450,wait@300,Down,wait@300,Return,wait@400",
     [r"fixed: height 3000 header 0 60 bar 660 at 0", r"fixed: header 0 60 bar 660 flow -500 at 500", r"fixed: focus home at 500",
      r"fixed: click home", r"fixed: frame bar 0 click", r"fixed: click home"]),
    # <select>: OK opens the list, the arrows move in it past what is disabled, OK chooses (input, change),
    # Back closes it without a choice; a list of several stays open; a click on a row; one in an iframe.
    ("select.html", "wait@900,Down,wait@100,Return,wait@200,Down,wait@100,Return,wait@200,Return,wait@200,Up,Escape,wait@200,"
     "Down,wait@100,Return,wait@200,Return,Down,Return,Escape,wait@200,move@1050:120,click@1050:120,wait@300,click@1050:250,wait@300,"
     "click@1050:520,wait@300,wait@10",
     [r"select: focus one", r"select: input one 2 bee", r"select: change one 2 bee", r"select: focus many", r"select: change many 0\n",
      r"select: change many 0,1", r"select: frame change 1 blue", r"select: closed one 2"]),
    # What scripts measure, as Chrome does: border boxes, offsets, the insides, an element just made or changed
    # (laid out when it is asked for), one that is not shown.
    ("boxes.html", "wait@1900,wait@10",
     [r"boxes: p 7 3 130 80 offset 7 3 130 80 client 120 70 5 5", r"boxes: abs 400 20 58 48 offset 400 20 58 48 client 58 48 0 0",
      r"boxes: bb 7 86 100 50 offset 7 86 100 50 client 90 40 5 5", r"boxes: td 0 h 46 pad true",
      r"boxes: now 40 107 74 true 15 13 244 68 true", r"boxes: none 0 (null)? 0 1280 720 0"]),
    # :focus, :focus-visible and :focus-within, as Chrome has them (a menu that opens with the focus in it).
    ("focus-styles.html", "wait@2600,wait@10",
     [r"none: a 200x40 b 200x40 menu false", r": a: a 300x40 b 200x40 menu false", r": b: a 200x40 b 200x60 menu false",
      r": m: a 200x40 b 200x40 menu true", r": i: a 200x40 b 200x40 menu true", r"blur: a 200x40 b 200x40 menu false"]),
    # Dialogs and popovers (Chrome's numbers): opened by a script, closed by Back, by a form's button; a popover by its
    # button, closed by a click beside it; a dialog by a button's command. rem on the root, svh.
    ("dialog.html", "wait@800,move@120:60,click@120:60,wait@300,move@800:900,click@800:900,wait@200,Escape,wait@300,move@120:60,click@120:60,wait@300,"
     "move@1005:495,click@1005:495,wait@300,move@330:60,click@330:60,wait@300,move@800:900,click@800:900,wait@300,move@540:60,click@540:60,wait@300,F13",
     [r"width query 9\n", r"closed 0,0,0,0 0,0,0,0 false 0 16px true\n", r"shown 490,0,300,100 false\n", r"shut x false\n", r"InvalidStateError\n", r"NotSupportedError\n",
      r"d close \n", r"d toggle closed\n", r"m beforetoggle open\n", r"open 490,310,300,100 true true yes\n", r"InvalidStateError\n", r"m toggle open\n",
      r"click m\n", r"m cancel \n", r"m beforetoggle closed\n", r"m close \n", r"returned  0,0,0,0 open\n", r"open 490,310", r"click no\n", r"returned no 0,0,0,0 open\n",
      r"p beforetoggle open\n", r"popover 540,315,200,90 true\n", r"p beforetoggle closed\n", r"popover 0,0,0,0 false\n", r"m command show-modal\n", r"m toggle open\n"]),
    # The remote: OK opens the dialog, the arrows stay in it, OK on its second button closes it; the focus is back
    # on the button that opened it, and OK opens it again.
    ("dialog.html", "wait@1000,Down,wait@200,Return,wait@400,Right,wait@200,Up,wait@200,Left,wait@200,Right,wait@200,Return,wait@400,Return,wait@400,F13",
     [r"open 490,310", r"click open\n", r"click no\n", r"returned no 0,0,0,0 open\n", r"open 490,310"]),
    # Each tree's styles are its own; :host, ::slotted() and ::part() cross, the outer tree's rules winning (Chrome's numbers).
    # Then a component more, a class on a host, a style in one tree.
    ("shadow.html", "wait@1200,F13",
     [r"page 100x10 110x10 100x10\n",
      r"hosts 307x30 7px 309x50 9px 260x44\n",
      r"in card 130x20 210x20 \| 130x20 210x25\n",
      r"slotted 100x10 100x10 90x18 100x10 0x0\n",
      r"in two 1260x18 1260x18 \| 200x20 210x20\n",
      r"in lit 220x18 220x18\n",
      r"later 130x20 210x20 \| 130x20 210x25 \| 240x18 240x18 \| 100x10 307x50\n",
      r"open true 88x18\n"]),
    # Grid items that span tracks (Chrome's numbers).
    ("grid-span.html", "wait@800,F13", [r"grid 1: 600x300 0,0,571,20 571,0,29,300 0,20,571,20 0,40,571,260\n",
      r"grid 2: 600x300 0,0,500,100 500,0,100,300 0,100,500,100 0,200,500,100\n",
      r"grid 3: 600x40 0,0,600,20 0,20,9,20 9,20,583,20 592,20,8,20\n",
      r"grid 4: 600x300 0,0,304,300 304,280,296,20\n",
      r"grid 5: 260x40 0,0,260,20 0,20,9,20 9,20,251,20\n",
      r"grid 6: 600x300 290,0,310,300 0,0,290,20 0,20,290,260 0,280,290,20\n"]),
    # CSS Color 4 and 5, unset and initial; aspect-ratio and document.all (Chrome's numbers); box shadows by their shades.
    ("colors.html", "wait@800,F13",
     [r"color oklch\(97% 0\.032 155deg\) = 229,252,236,255\n",
      r"color oklch\(0\.7 0\.15 30\) = 237,118,101,255\n",
      r"color oklch\(70% 0\.15 30 / 50%\) = 237,118,10[12],128\n",
      r"color oklab\(0\.5 0\.1 \-0\.1\) = 129,69,154,255\n",
      r"color oklab\(50% 0\.1 \-0\.1\) = 129,69,154,255\n",
      r"color lab\(50% 40 59\.5\) = 191,87,0,255\n",
      r"color lch\(52\.2% 72\.2 50\) = 205,86,26,255\n",
      r"color hwb\(194 0% 0%\) = 0,195,255,255\n",
      r"color hwb\(194 20% 40% / \.5\) = 51,129,153,128\n",
      r"color color\(srgb 1 0\.5 0\) = 255,128,0,255\n",
      r"color color\(display\-p3 1 0 0\) = 255,0,0,255\n",
      r"color color\-mix\(in srgb, red 30%, blue\) = 77,0,179,255\n",
      r"color color\-mix\(in oklab, white, black 20%\) = 190,190,190,255\n",
      r"color color\-mix\(in srgb, red 20%, transparent\) = 255,0,0,51\n",
      r"color light\-dark\(tan, navy\) = 210,180,140,255\n",
      r"color rgb\(10 20 30 / 40%\) = 10,20,30,102\n",
      r"color rgb\(100% 0% 50%\) = 255,0,128,255\n",
      r"color hsl\(120deg 100% 25%\) = 0,128,0,255\n",
      r"color hsl\(120 100% 25% / 0\.5\) = 0,128,0,128\n",
      r"color \#1238 = 17,34,51,136\n",
      r"color rebeccapurple = 102,51,153,255\n",
      r"color transparent = 0,0,0,0\n",
      r"color currentcolor = 10,20,30,255\n",
      r"color var\(\-\-v\) = 229,252,236,255\n",
      r"color rgb\(from red r g b / 50%\) = 255,0,0,128\n",
      r"color color\-mix\(in srgb, var\(\-\-v\), black\) = 115,126,118,255\n",
      r"color CanvasText = 0,0,0,255\n",
      r"color oklch\(none 0 0\) = 0,0,0,255\n",
      r"color hsl\(0\.5turn 50% 50%\) = 64,191,191,255\n",
      r"color rgba\(255,0,0,\.5\) = 255,0,0,128\n",
      r"color keywords 10,20,30,255 10,20,30,255 0,0,238,255 0,0,0,255 255,0,0,255 inline\n"]),
    ("ratio.html", "wait@1200,F13",
     [r"ratio 1: 320x180\n",
      r"ratio 2: 340x200\n",
      r"ratio 3: 320x180\n",
      r"ratio 4: 160x90\n",
      r"ratio 5: 160x40\n",
      r"ratio 6: 160x20\n",
      r"ratio 7: 520x293\n",
      r"ratio 8: 80x45\n",
      r"ratio 9: 197x111\n",
      r"ratio 10: 393x393\n",
      r"ratio 11: 200x113\n",
      r"ratio 12: 200x113\n",
      r"ratio 13: 200x113\n",
      r"ratio 14: 89x50\n",
      r"ratio 15: 320x180\n",
      r"ratio 16: 320x180\n",
      r"ratio 17: 100x100\n",
      r"ratio 18: 320x100\n",
      r"all: undefined,true,false,true,true,false\n"]),
    # Styles that take their time: nothing is drawn without them (the second picture), then all of it.
    ("late-styles.html", "wait@1000,wait@1000,wait@1000,wait@1000,F13", [r"late: (block|none)\n"]),
    ("late-styles.html?early", "wait@500,F13", []),
    ("regexp.html", "wait@800,F13", lines_of("regexp.txt", "re: ")),
    # Letter spacing, line breaks, auto margins, transforms, visible boxes in hidden ones: sizes and places as in Chrome.
    ("spacing.html", "wait@800,F13", [r"a 121x23, b 183x45, b1 59x4\d, b2 4\dx2\d, c 107x23, d 120x69, e 60x25, f 97x23 2px normal 59 0\n"]),
    ("flex-auto.html", "wait@800,F13", [r"a158\+108 b206\+36 c582\+58 d582\+18 e0\+18 f622\+18 g622\+18 h196\+18 i196\+18 j617\+18 k0\+100 l41\+18 m41\+18 n0\+100 118\n"]),
    ("transforms.html", "wait@800,F13", [r"a60,80,80,40 b230,20,80,40 c260,70,60,30 d440,0,200,120 e460,60,80,40 f700,40,120,60 g900,30,100,60 h1100,20,50,50 a e f HTML g HTML\n"]),
    ("svg-alpha.html", "wait@800,F13", []),
    ("class-change.html", "wait@1000,wait@1000,wait@400,F13", [r"wide 60 60px done\n"]),
    ("sibling-change.html", "wait@1000,wait@1000,F13", [r"changed\n"]),
    ("dom-more.html", "wait@1000,wait@1000", [re.escape("log: " + l + "\n") for l in DOM_MORE]),
    ("pictures.html", "wait@1000,wait@1000,wait@1000,wait@900,F13", [r"sizes 200 1615 320 200\n", r"still 200 200\n", r"scrolled\n"]),
    ("pictures.html?end", "wait@1000,wait@1000,wait@1000,wait@900,F13", [r"scrolled\n"]),
    ("streams.html", ",".join(["wait@1000"] * 11), [re.escape("log: " + l + "\n") for l in STREAMS]),
    ("slow-module.html", ",".join(["wait@1000"] * 5), [r"log: a script does not wait behind twelve slow answers\n", r"late.mjs ran, the page went on meanwhile: true, late: true\n",
                                                       r"one in the page ran, the page went on meanwhile: true, late: true\n", r"load true\n"]),
    ("dates.html", "wait@1000,wait@600", [re.escape("log: " + l) for l in open(os.path.join(HERE, "dates.txt"), encoding="utf-8")]),
    ("picture.html", "wait@1000,wait@1000", [re.escape("log: " + l + "\n") for l in PICTURE]),
    # What these log in Chrome is in the .txt beside them.
    *((n + ".html", "wait@1000,wait@900", [re.escape("log: " + l) for l in open(os.path.join(HERE, n + ".txt"), encoding="utf-8")]) for n in ("static-place", "slot-in-slot", "slots", "shadow-events", "inset-height", "big-buffers", "box-min", "overrides", "turned-boxes", "inner-text", "flex-thirds", "noscript", "handlers", "pointer-through", "media-reset", "float-drop", "lists", "z-most", "float-in-float", "numbers", "frames", "script-moves")),
    ("masks.html", "wait@1000,wait@500,F13", []),
    ("blend-modes.html", "wait@1000,wait@1000,F13", [re.escape("log: " + l) for l in open(os.path.join(HERE, "blend-modes.txt"), encoding="utf-8")]),
    ("backdrop.html", "wait@1000,wait@1000,F13", [re.escape("log: " + l) for l in open(os.path.join(HERE, "backdrop.txt"), encoding="utf-8")]),
    ("blur.html", "wait@1000,wait@1000,F13", [re.escape("log: " + l) for l in open(os.path.join(HERE, "blur.txt"), encoding="utf-8")]),
    ("svg-box.html", "wait@1000,wait@1000,F13", [re.escape("log: " + l) for l in open(os.path.join(HERE, "svg-box.txt"), encoding="utf-8")]),
    ("border-image.html", "wait@1000,wait@1000,F13", [re.escape("log: " + l) for l in open(os.path.join(HERE, "border-image.txt"), encoding="utf-8")]),
    ("scope.html", "wait@1000,wait@1000,F13", [re.escape("log: " + l) for l in open(os.path.join(HERE, "scope.txt"), encoding="utf-8")]),
    ("clip-paths.html", "wait@1000,wait@1000,F13", [re.escape("log: " + l) for l in open(os.path.join(HERE, "clip-paths.txt"), encoding="utf-8")]),
    ("clip-svg.html", "wait@1000,wait@500,F13", []),
    ("svg-masks.html", "wait@1000,wait@500,F13", []),
    ("svg-use.html", "wait@1000,wait@1000,F13", []),
    ("placeholder.html", "wait@1000,wait@500,F13", []),
    ("late-sheets.html", "wait@1000,wait@1000,wait@900", [re.escape("log: " + l) for l in open(os.path.join(HERE, "late-sheets.txt"), encoding="utf-8")]),
    ("text-looks.html", "wait@800,F13", []),
    ("borders.html", "wait@1000,wait@500,F13", []),
    ("turns.html", "wait@1000,wait@500,F13", []),
    # Until there is a picture, what is behind the element shows; then sound and picture from one SourceBuffer.
    ("mse-one.html", ",".join(["wait@1000"] * 9), [r"buffered 8\n", r"log: plays\n", r"later true\n"]),
    ("mse-frames.html", ",".join(["wait@1000"] * 9) + ",F13", [r"parts 120\n", r"buffered 1 4\.\d\n", r"ended 4\.\d\n", r"at 2\.1 true\n", r"held true\n"]),
    ("fit-loop.html", ",".join(["wait@1000"] * 5), [r"hidden 28 width 600\n", r"all 2000\n"]),
    ("svg-text.html", "wait@1000,wait@500,F13", []),
    *((n + ".html", ",".join(["wait@1000"] * 5), [re.escape("log: " + l) for l in open(os.path.join(HERE, n + ".txt"), encoding="utf-8")]) for n in ("motion", "animate", "transition-ends", "glides", "glides-looks", "cut-text", "style-set", "nesting", "slot-parents", "kept-end", "containers", "containers-more", "registered", "current-script", "svg-names", "svg-shapes", "targets", "kerning", "ligatures", "vars", "text-wrap", "on-the-line", "style-names", "shape-styles", "font-set")),
    ("motion-draw.html", ",".join(["wait@1000"] * 6) + ",F13", []),
    ("video-empty.html", "wait@1000,F13", []),
    ("attr-change.html", "wait@1000,wait@1000,wait@400,F13", [r"wider by 50 dark rgb\(0, 136, 0\) done\n"]),
    # Only what is near the screen is recorded: far down, what is there, and what is fixed, sticks or came from afar.
    ("long.html", "wait@1000,F13", [r"frame 400,200,400\n", r"height 30240 frame at 20164 400\n"]),
    ("long.html?y=20200", "wait@1000,F13", [r"height 30240 frame at 20164 400\n"]),
    ("long.html?y=22100", "wait@1000,F13", [r"height 30240 frame at 20164 400\n"]),
    ("long.html?y=14000", "wait@1000,F13", [r"height 30240 frame at 20164 400\n"]),
    ("long.html?y=9500", "wait@1000,F13", [r"height 30240 frame at 20164 400\n"]),
    ("long.html?y=9000", "wait@1000,F13", [r"height 30240 frame at 20164 400\n"]),
    ("page-keys.html|keys=page", "wait@900,Down,wait@100,Return,wait@100,Escape,wait@300,F13",
     [r"log: keydown,ArrowDown,40,false,body\n(.*\n)*?.*log: keyup,ArrowDown,40,false,body\n(.*\n)*?.*log: keydown,Enter,13,false,body\n(.*\n)*?.*log: keyup,Enter,13,false,body\n",
      r"log: keydown,GoBack,461,false,body\n", r"log: keyup,GoBack,461,false,body\n"]),
    ("clip-round.html", "wait@1000,F13",
     [r"at a 20,160,80,80\n", r"at b 120,160,80,80\n", r"at f 790,160,30,30\n", r"at g 900,160,50,50\n", r"at h 1010,160,90,90\n",
      r"at i 47,520,10,10\n", r"at j 20,540,10,10\n", r"at k 20,560,10,10\n"]),
    ("svg-shape.html", "wait@1000,F13",
     [r"at a 10,10,100,50\n", r"at b 10,70,200,100\n", r"at d 10,180,200,100\n", r"at e 10,290,200,100\n", r"at f 10,400,200,100\n"]),
    ("modules.html", "wait@1000,wait@1000,wait@1000,wait@1000,F13",
     [r"modules: tree together\n", r"modules: 4,5,6,7,8 together page alive\n", r"modules: true\n", r"none\.js \w+\n", r"bad\.js Error\n", r"bare TypeError\n", r"modules: done\n"]),
    ("history.html", "wait@1000,wait@500,F13", [r"history: pass\n"]),
    ("shadows.html", "wait@800,F13", [r"shadows ready"]),
    # What scripts read of a 2D canvas, as Chrome gives it (its pixels below); then one drawn on every frame, and
    # what may be read of one with another site's picture.
    ("canvas.html", "wait@1000,wait@1000,F13",
     [r"canvas: red \[255,0,0,255\] hole \[0,0,0,0\] half \[0,0,255,128\] both \[0,0,255,160\]\n",
      r"canvas: fill #663399 #663399 rgba\(1, 2, 3, 0\.4\) font 10px sans-serif\n",
      r"canvas: same true true \[object CanvasGradient\] \[object CanvasRenderingContext2D\]\n",
      r"canvas: restored 1 true\n",
      r"canvas: measure 108\.6 15 3 18\n",
      r"canvas: in true false true false\n",
      r"canvas: dash \[1,2,3,1,2,3\]\n",
      r"canvas: matrix matrix\(2, 0, 0, 3, 5, 6\) true\n",
      r"canvas: zero IndexSizeError\n",
      r"canvas: arc IndexSizeError\n",
      r"canvas: stop IndexSizeError\n",
      r"canvas: color SyntaxError\n",
      r"canvas: image TypeError\n",
      r"canvas: pattern SyntaxError\n",
      r"canvas: new TypeError\n",
      r"canvas: size 300 150 data:image/png;base64,iVBORw0K true\n",
      r"canvas: box 204 104\n",
      r"canvas: cleared \[0,0,0,0\] 1 true\n",
      r"canvas: png back 4 2 \[18,52,86,255\]\n",
      r"canvas: blob image/png 4 2 \[18,52,86,255\]\n",
      r"canvas: blob image 4 \[18,52,86,255\]\n",
      r"canvas: done\n"]),
    ("canvas-live.html", "wait@1000,wait@1000,wait@1000,wait@1000,F13",
     [r"own read,read,read,read\n", r"other SecurityError,SecurityError,SecurityError,read\n", r"pattern SecurityError,SecurityError,SecurityError,read\n",
      r"shared read,read,read,read\n", r"shared, not asked SecurityError,SecurityError,SecurityError,read\n", r"live: done\n"]),
    # The bundled families in their styles, then pages' own fonts in each format (widths as Chrome has them, but
    # for kerning; "Fits" is Arial, which Chrome on Linux has not).
    ("fonts.html", "wait@1200,F13", [r"fonts: 242\.2x\S+ 200\.1x\S+ 112\.2x\S+ 103\.4x\S+ 113\.3x\S+ 186\.1x\S+ 103\.9x\S+ 101\.6x\S+ 101\.7x\S+ 192\.0x\S+ 132\.0x\S+ 156\.0x\S+ 211\.2x\S+ 191\.6x"]),
    ("webfonts.html", "wait@2500,F13",
     [r"at first 233x32 271x32 247x32 420x\d+ 201x", r"font \S+broken\.woff2: bad WOFF2[\s\S]*then 263x32 301x32 258x32 420x36 218x32 207x41 147x32 188x32 257x32\n"]),
    ("hover.html", "wait@1200,move@150:30,wait@300,click@150:30,wait@500,move@500:30,wait@300,move@500:150,wait@300,click@500:150,wait@300,move@950:30,wait@300,move@1500:900,wait@300,F13",
     [r"a 200x50 menu 0x0 two rgba\(0, 0, 0, 0\) frame 200x100 in 200x50\n", r"in the event 220x50\n", r"hover: a 220x50 menu 0x0", r"pressed 220x60\n", r"click a\n",
      r"hover: a 200x50 menu 150x80 two rgba\(0, 0, 0, 0\)", r"menu 150x80 two rgb\(255, 204, 0\)", r"click two\n", r"menu 0x0 two rgba\(0, 0, 0, 0\) frame 200x120 in 200x70\n",
      r"a 200x50 menu 0x0 two rgba\(0, 0, 0, 0\) frame 200x100 in 200x50\n"]),
    # Elements that scroll: from scripts (the numbers are Chrome's), then the wheel and a click in one, then the remote.
    ("scroller.html", "wait@3000,move@375:300,wheel@-1,wait@400,click@375:300,wait@300,wheel@-9,wait@300,wheel@-1,wait@400,F13",
     [r"sizes 220 620 0 100 300 400\n", r"top 100: 100 15 310\n", r"end: 400 255\n", r"start: 0 115\n", r"row: 150 500\n", r"by script: 50\n",
      r"do not: 0 0\n", r"events: list, row, cut\n", r"into view: 310 0 105\n", r"centre: 225\n", r"nearest: 80 0\n",
      r"observer: b5 false 0.00, b5 true 1.00, b5 false 0.00\n", r"after a change: 250\n", r"and later: 250 165\n", r"less in it: 100\n",
      r"hidden and shown: 100\n", r"at 220 0 0 list\n", r"focus b5 220 0 0\n", r"click b5 220\n", r"at 400 0 0 list\n", r"at 400 0 120 document\n"]),
    ("scroller.html", "wait@3000," + "Down,wait@300," * 10 + "Down,wait@400,F13",
     [r"focus row 100 0 0\n", r"focus b2 100", r"at 90 0 0 list\n", r"focus b5 120", r"focus b9 360", r"at 400 0 0 list\n", r"focus text 400 0 0\n"]),
    # position: sticky: where the boxes are at each scroll position (a header, section titles pushed out by the
    # next section, one kept by its bottom edge, one in an element that cuts its content, which stays), and
    # clicks on a link in the moved header and in an iframe in it.
    ("sticky.html", "wait@1800,move@90:30,click@90:30,wait@200,move@1200:30,click@1200:30,wait@300,wait@10",
     [r"sticky: at 0: head 100 one 160 two 960 low 660 cut 200",
      r"sticky: at 400: head 0 one 60 two 560 low 660 cut -200",
      r"sticky: at 880: head 0 one 20 two 80 low 660 cut -680",
      r"sticky: at 1300: head 0 one -400 two 60 low 461 cut -1100", r"sticky: click home", r"sticky: frame click"]),
    # A closed <details> shows its <summary> alone, also after a click on it.
    ("details.html", "wait@900,move@100:60,click@100:60,wait@300,wait@10",
     [r"details: closed (\d\d) open 2\d\d", r"details: toggled 2\d\d"]),
    # Cookies and storage kept between runs in one data directory (@tmp): set, then found and cleared
    # by the app, then gone; session ones are not kept; the quota holds.
    ("embed:storage.html?step=1|data=@tmp", "wait@1500,wait@10",
     [r'storage: step 1 local null session null cookie ""',
      r'storage: set local kept session session cookie "keep=1; sess=1" keys k,other length 2',
      r"storage: big refused QuotaExceededError", r"storage: app said cookies: keep=1; sess=1"]),
    ("embed:storage.html?step=2|data=@tmp", "wait@1500,wait@10",
     [r'storage: step 2 local kept session null cookie "keep=1"', r"storage: app said cleared",
      r'storage: after clear local null session null cookie ""']),
    ("embed:storage.html?step=3|data=@tmp", "wait@1000,wait@10",
     [r'storage: step 3 local null session null cookie ""']),
    ("partial.html", "wait@6400,wait@10",
     [r"partial class: a 300 b 150 c 33", r"partial data: 44", r"partial append: l2 9 l3 17", r"partial text: 4\d",
      r"partial style: 61 44", r"partial undo: a 100 b 100 c 10 l2 17",
      r"partial has: 77 88", r"partial has undo: 10 10",
      r"partial insert: l0 31 l1 50"]),
]

RANDOM = ["random-%s.html?%d" % (k, n) for k in ("changes", "boxes", "floats", "moves", "containers") for n in (1, 2, 4, 5)]

# Colours of the last frame at page pixels, for what a script cannot ask about (as Chrome draws them).
PIXELS = {"text-looks.html": [(50, 10, (0, 0, 255)), (25, 50, (255, 0, 0)), (75, 50, (0, 255, 0)), (50, 150, (0, 255, 0)), (100, 250, (255, 0, 0)), (300, 250, (0, 0, 255)), (20, 350, (0, 0, 0)), (70, 330, (0, 255, 0))],
          "borders.html": [(232, 20, (170, 0, 170)), (294, 20, (255, 0, 0)), (325, 20, (255, 0, 0)), (356, 20, (255, 0, 0)), (108, 37, (0, 102, 204)), (170, 37, (0, 136, 0)), (232, 37, (170, 0, 170)), (108, 54, (0, 102, 204)), (294, 71, (0, 0, 255)), (325, 71, (0, 0, 255)), (356, 71, (0, 0, 255)), (945, 105, (204, 0, 0)), (976, 105, (204, 0, 0)), (790, 122, (0, 102, 204)), (914, 122, (204, 204, 0)), (914, 139, (204, 204, 0))],
          "turns.html": [(201, 20, (0, 102, 204)), (325, 37, (0, 102, 204)), (914, 37, (0, 102, 204)), (108, 54, (0, 102, 204)), (325, 54, (0, 102, 204)), (480, 54, (0, 102, 204)), (852, 54, (0, 102, 204)), (77, 71, (0, 102, 204)), (232, 71, (0, 102, 204)), (449, 71, (0, 102, 204)), (852, 71, (0, 102, 204)), (449, 88, (0, 102, 204)), (77, 122, (0, 102, 204)), (728, 139, (255, 170, 0)), (914, 139, (126, 177, 229)), (232, 156, (0, 102, 204)), (635, 156, (0, 102, 204)), (914, 156, (126, 177, 229)), (201, 173, (0, 102, 204)), (635, 173, (0, 102, 204)), (852, 173, (126, 177, 229)), (325, 190, (0, 102, 204)), (356, 207, (0, 102, 204))],
          "blend-modes.html": [(38, 40, (80, 160, 220)), (38, 85, (80, 160, 220)), (110, 40, (56, 68, 34)), (110, 85, (20, 50, 84)), (182, 40, (201, 200, 225)), (182, 85, (123, 190, 233)), (254, 40, (148, 135, 68)), (254, 85, (40, 100, 167)), (326, 40, (80, 108, 39)), (326, 85, (63, 80, 97)), (398, 40, (177, 160, 220)), (398, 85, (80, 160, 220)), (470, 40, (255, 255, 255)), (470, 85, (92, 215, 255)), (542, 40, (6, 21, 5)), (542, 85, (0, 0, 72)), (614, 40, (111, 145, 195)), (614, 85, (40, 125, 211)), (686, 40, (157, 123, 83)), (686, 85, (45, 96, 141)), (758, 40, (97, 52, 181)), (758, 85, (17, 80, 123)), (830, 40, (145, 132, 191)), (830, 85, (102, 140, 149)), (902, 40, (59, 138, 197)), (902, 85, (61, 81, 96)), (974, 40, (178, 108, 38)), (974, 85, (19, 91, 159)), (1046, 40, (59, 139, 199)), (1046, 85, (14, 94, 154)), (1118, 40, (198, 129, 60)), (1118, 85, (129, 146, 163)), (1190, 40, (255, 255, 255)), (1190, 85, (143, 240, 255)), (38, 180, (103, 127, 142)), (110, 180, (83, 77, 60)), (182, 180, (146, 145, 146)), (254, 180, (102, 107, 87)), (326, 180, (103, 95, 64)), (398, 180, (126, 127, 142)), (470, 180, (155, 175, 160)), (542, 180, (63, 48, 49)), (614, 180, (102, 115, 133)), (686, 180, (114, 103, 87)), (758, 180, (86, 79, 110)), (830, 180, (126, 115, 118)), (902, 180, (100, 102, 100)), (974, 180, (142, 91, 41)), (1046, 180, (82, 107, 121)), (1118, 180, (147, 116, 85)), (1190, 180, (166, 175, 174)), (50, 300, (204, 0, 51)), (150, 300, (0, 0, 21)), (330, 280, (255, 204, 0)), (330, 330, (0, 51, 102)), (520, 280, (0, 204, 255)), (565, 300, (0, 163, 0)), (620, 320, (255, 204, 0)), (730, 290, (255, 0, 0)), (770, 300, (0, 204, 0)), (950, 300, (127, 183, 0)), (1025, 300, (255, 0, 255))],
          "backdrop.html": [(60, 170, (255, 204, 0)), (100, 170, (0, 102, 204)), (400, 170, (88, 88, 88)), (460, 170, (200, 200, 200)), (580, 170, (128, 76, 25)), (700, 170, (0, 25, 128)), (950, 170, (0, 255, 145)), (975, 170, (204, 44, 175)), (1100, 20, (245, 225, 136)), (260, 20, (139, 183, 221)), (1085, 170, (0, 0, 0)), (340, 20, (138, 183, 221))],
          "blur.html": [(50, 90, (0, 102, 204)), (90, 42, (72, 145, 218)), (270, 90, (2, 104, 204)), (200, 90, (214, 231, 247)), (470, 60, (182, 122, 95)), (470, 120, (117, 53, 139)), (965, 100, (135, 135, 135)), (870, 150, (196, 192, 197)), (630, 40, (255, 255, 238)), (600, 600, (238, 171, 255)), (330, 570, (219, 243, 219)), (34, 570, (164, 235, 254)), (108, 390, (0, 0, 204)), (270, 390, (126, 177, 229)), (470, 390, (12, 95, 207))],
          "svg-box.html": [(60, 10, (0, 102, 204)), (120, 10, (255, 255, 255)), (50, 280, (0, 102, 204)), (150, 290, (238, 238, 238)), (220, 290, (0, 102, 204)), (30, 370, (238, 238, 238)), (100, 370, (0, 102, 204))],
          "border-image.html": [(99, 70, (255, 0, 0)), (125, 70, (254, 0, 2)), (195, 70, (2, 0, 254)), (160, 70, (17, 17, 17)), (222, 60, (223, 0, 32)), (325, 60, (238, 0, 18)), (395, 60, (15, 0, 241)), (422, 60, (0, 255, 0)), (525, 25, (255, 0, 0)), (640, 20, (255, 0, 0)), (685, 20, (0, 136, 0)), (685, 80, (255, 204, 0)), (763, 60, (0, 255, 0)), (50, 185, (0, 255, 0)), (50, 215, (0, 255, 0)), (150, 185, (17, 17, 17)), (90, 200, (17, 17, 17)), (70, 215, (17, 17, 17)), (272, 182, (17, 17, 17)), (300, 300, (170, 51, 51)), (610, 170, (17, 17, 17)), (750, 300, (51, 168, 53)), (110, 277, (0, 136, 255)), (110, 343, (0, 136, 255)), (150, 310, (204, 204, 204)), (160, 360, (255, 255, 255))],
          "clip-paths.html": [(86, 60, (0, 102, 204)), (30, 30, (255, 255, 255)), (240, 60, (130, 0, 124)), (190, 30, (255, 255, 255)), (345, 60, (255, 255, 255)), (400, 60, (0, 102, 204)), (510, 30, (0, 102, 204)), (645, 95, (255, 255, 255)), (868, 60, (0, 102, 204)), (835, 28, (255, 255, 255)), (1000, 50, (172, 0, 82)), (950, 50, (255, 255, 255)), (1200, 80, (0, 102, 204)), (60, 190, (255, 255, 255)), (240, 160, (255, 255, 255)), (178, 122, (0, 102, 204)), (500, 130, (0, 102, 204)), (712, 150, (0, 102, 204)), (690, 120, (255, 255, 255)), (810, 125, (0, 102, 204)), (870, 160, (0, 102, 204)), (1000, 180, (0, 102, 204)), (1130, 160, (255, 255, 255)), (86, 270, (0, 102, 204)), (20, 230, (255, 255, 255)), (190, 300, (255, 255, 255)), (240, 260, (0, 102, 204)), (340, 290, (0, 102, 204)), (450, 300, (255, 255, 255)), (540, 250, (0, 102, 204)), (710, 260, (127, 178, 229)), (660, 225, (255, 255, 255)), (860, 300, (0, 102, 204)), (800, 225, (255, 255, 255)), (1010, 260, (0, 102, 204)), (990, 300, (255, 255, 255)), (1180, 260, (255, 215, 0)), (1138, 230, (255, 255, 255)), (10, 320, (150, 150, 150)), (340, 330, (139, 139, 139)), (380, 330, (255, 255, 255)), (563, 380, (0, 62, 62))],
          "clip-svg.html": [(60, 60, (255, 0, 0)), (110, 60, (0, 0, 255)), (25, 25, (238, 238, 238)), (242, 60, (0, 128, 0)), (185, 95, (0, 128, 0)), (192, 36, (255, 170, 0)), (390, 60, (128, 0, 128)), (340, 30, (238, 238, 238)), (560, 40, (0, 128, 128)), (500, 92, (119, 119, 119)), (560, 92, (3, 65, 65)), (600, 92, (238, 238, 238)), (690, 40, (0, 0, 128)), (665, 30, (238, 238, 238)), (660, 95, (128, 128, 0)), (710, 75, (238, 238, 238)), (866, 70, (255, 99, 71)), (803, 23, (0, 0, 0)), (830, 30, (238, 238, 238)), (86, 160, (255, 215, 0)), (25, 120, (0, 128, 0)), (121, 150, (0, 128, 0))],
          "svg-masks.html": [(86, 60, (204, 0, 51)), (30, 30, (238, 238, 238)), (180, 60, (15, 15, 254)), (240, 60, (117, 117, 247)), (310, 60, (236, 236, 238)), (340, 60, (0, 128, 0)), (400, 60, (238, 238, 238)), (500, 95, (102, 51, 153)), (550, 30, (102, 51, 153)), (690, 60, (119, 95, 0)), (660, 60, (119, 95, 0)), (760, 60, (255, 204, 0)), (830, 30, (255, 255, 255)), (870, 60, (0, 170, 119)), (905, 30, (255, 255, 255)), (830, 90, (0, 170, 119)), (985, 15, (255, 255, 255)), (996, 28, (255, 255, 255)), (1030, 50, (255, 0, 255)), (985, 70, (238, 238, 238))],
          "svg-use.html": [(44, 45, (0, 0, 0)), (30, 20, (238, 238, 238)), (116, 45, (221, 0, 0)), (188, 45, (0, 102, 204)), (170, 20, (238, 238, 238)), (242, 27, (255, 170, 0)), (268, 27, (255, 170, 0)), (275, 60, (170, 0, 170)), (254, 60, (238, 238, 238)), (317, 29, (170, 0, 170)), (346, 62, (0, 0, 0)), (330, 60, (238, 238, 238)), (404, 45, (0, 136, 0)), (384, 24, (238, 238, 238)), (476, 45, (0, 102, 204)), (534, 38, (204, 0, 51)), (564, 38, (204, 0, 51)), (594, 38, (0, 102, 204)), (534, 63, (204, 0, 51)), (540, 20, (238, 238, 238)), (652, 30, (51, 51, 51)), (652, 60, (238, 238, 238)), (632, 20, (238, 238, 238)), (700, 20, (0, 0, 0)), (730, 50, (238, 238, 238)), (780, 50, (0, 0, 0))],
          "placeholder.html": [(24, 27, (238, 238, 238)), (24, 119, (238, 238, 238)), (60, 30, (238, 238, 238))],
          "masks.html": [(155, 65, (5, 105, 205)), (120, 65, (179, 209, 240)), (60, 65, (255, 255, 255)), (215, 80, (230, 240, 250)), (300, 80, (0, 102, 204)), (498, 65, (0, 102, 204)), (430, 30, (255, 255, 255)), (650, 30, (200, 37, 93)), (650, 105, (248, 228, 235)), (822, 75, (255, 255, 255)), (842, 95, (0, 102, 204)), (1002, 20, (246, 0, 255)), (1088, 66, (255, 255, 255)), (106, 215, (191, 217, 242)), (302, 226, (255, 0, 0)), (302, 200, (255, 255, 255)), (415, 133, (238, 238, 238)), (425, 150, (204, 204, 204)), (612, 135, (51, 51, 51)), (620, 143, (255, 255, 255)), (802, 180, (78, 133, 78)), (1040, 170, (221, 221, 221)), (60, 260, (102, 163, 224)), (150, 320, (242, 247, 252)), (250, 300, (126, 177, 229)), (350, 300, (255, 255, 255)), (440, 290, (45, 150, 45)), (660, 285, (125, 0, 130)), (620, 250, (221, 221, 221))],
          "mse-frames.html": [(300, 150, (0, 0, 254))],  # a second whose first frame came long before
          "svg-text.html": [(105, 62, (204, 0, 0)), (383, 33, (0, 0, 255)), (830, 49, (0, 0, 0)), (475, 179, (51, 51, 51)), (1006, 70, (0, 119, 208))],
          "motion-draw.html": [(200, 80, (0, 119, 204)), (60, 80, (238, 238, 255)), (300, 80, (142, 190, 234)), (560, 70, (0, 119, 204)), (520, 70, (238, 238, 255)), (800, 100, (0, 119, 204)), (1080, 90, (85, 0, 170)), (80, 240, (94, 166, 224)), (440, 240, (0, 119, 204)), (330, 240, (255, 170, 0)), (650, 200, (170, 0, 170)), (900, 200, (0, 119, 204)), (945, 172, (255, 255, 255)), (1040, 290, (0, 119, 204)), (1170, 305, (0, 170, 68)), (180, 400, (142, 190, 234)), (240, 400, (152, 200, 234)), (410, 380, (255, 0, 0)), (450, 410, (0, 119, 204))],
          "video-empty.html": [(300, 150, (0, 170, 68))],
          "pictures.html": [(75, 50, (204, 0, 0)), (225, 50, (255, 255, 255)), (225, 150, (204, 0, 0)), (410, 20, (204, 0, 0)), (430, 5, (255, 255, 255))],
          "pictures.html?end": [(25, 545, (0, 170, 0)), (75, 530, (255, 255, 255)), (125, 545, (0, 170, 0))],
          "attr-change.html": [(x, 50, (0, 136, 0)) for x in (30, 130, 210, 290, 370, 450, 530, 610, 690, 770)],
          "class-change.html": [(50, 60, (0, 136, 0)), (130, 60, (0, 136, 0)), (210, 60, (0, 136, 0)), (290, 60, (0, 136, 0)), (370, 60, (0, 136, 0)), (450, 60, (0, 136, 0)), (530, 60, (0, 136, 0)), (610, 60, (0, 136, 0)), (690, 60, (0, 136, 0)), (770, 60, (0, 136, 0)), (850, 60, (0, 136, 0)), (930, 60, (0, 136, 0)), (1010, 60, (0, 136, 0)), (1090, 60, (0, 136, 0))],
          "sibling-change.html": [(50, 30, (0, 204, 204)), (50, 50, (0, 136, 0)), (50, 70, (0, 136, 0)), (50, 90, (0, 0, 204)), (130, 30, (204, 204, 0)), (130, 50, (0, 136, 0)), (210, 30, (0, 136, 0)), (290, 30, (0, 136, 0)), (450, 30, (0, 136, 0))],
          "long.html": [(600, 25, (34, 68, 102)), (100, 200, (255, 204, 153))],
          "long.html?y=20200": [(600, 25, (34, 68, 102)), (100, 200, (255, 204, 153)), (800, 130, (221, 255, 221))],
          "long.html?y=22100": [(600, 25, (34, 68, 102)), (100, 200, (255, 204, 153)), (600, 100, (238, 51, 51)), (400, 650, (119, 119, 255))],
          "long.html?y=14000": [(600, 25, (34, 68, 102)), (100, 200, (255, 204, 153)), (300, 100, (0, 170, 170))],
          "long.html?y=9500": [(600, 25, (34, 68, 102)), (100, 200, (255, 204, 153)), (1000, 560, (204, 34, 204))],
          "long.html?y=9000": [(600, 25, (34, 68, 102)), (100, 200, (255, 204, 153)), (600, 100, (170, 85, 0))],
          "clip-round.html": [(22, 22, (255, 255, 255)), (142, 22, (255, 255, 255)), (262, 22, (255, 255, 255)), (382, 22, (255, 255, 255)), (502, 22, (255, 255, 255)), (622, 22, (255, 255, 255)), (747, 22, (255, 255, 255)), (862, 22, (255, 0, 0)), (957, 22, (255, 255, 255)), (670, 50, (255, 136, 0)), (790, 50, (0, 255, 255)), (50, 120, (204, 153, 102)), (130, 120, (95, 95, 95)), (210, 120, (167, 72, 104)), (290, 120, (178, 198, 217)), (370, 120, (255, 205, 39)), (450, 120, (127, 113, 88)), (530, 120, (82, 97, 112)), (610, 120, (51, 102, 153)), (160, 200, (0, 0, 0)), (30, 445, (0, 0, 255)), (30, 505, (0, 0, 255)), (52, 525, (255, 0, 0)), (25, 545, (0, 136, 0))],
          "spacing.html": [(20, 200, (17, 42, 34)), (100, 200, (41, 102, 82)), (212, 152, (255, 255, 255)), (260, 190, (255, 207, 0)), (470, 200, (217, 232, 247)), (560, 230, (0, 76, 153)), (700, 200, (255, 204, 0)), (620, 155, (34, 34, 34)), (900, 160, (255, 0, 188)), (860, 230, (0, 223, 255)), (815, 155, (255, 255, 255)), (1100, 200, (255, 255, 255)), (60, 300, (17, 34, 51)), (60, 350, (221, 238, 255)), (215, 320, (255, 132, 132)), (300, 320, (255, 192, 192)), (470, 290, (51, 153, 51)), (430, 330, (204, 204, 204)), (415, 275, (255, 255, 255))],
          "transforms.html": [(100, 100, (204, 51, 51)), (270, 30, (51, 170, 51)), (300, 80, (51, 51, 204)), (480, 80, (0, 119, 170)), (450, 30, (255, 170, 0)), (760, 80, (0, 170, 119)), (670, 180, (255, 255, 255)), (950, 80, (170, 119, 0)), (885, 150, (255, 255, 255)), (1120, 40, (85, 85, 85))],
          "svg-alpha.html": [(50, 50, (68, 102, 136)), (150, 50, (162, 51, 68)), (250, 50, (0, 255, 0)), (350, 50, (115, 140, 102)), (450, 50, (10, 20, 200))],
          "late-styles.html": [(300, 100, (0, 170, 0))],
          "late-styles.html?early": [(300, 100, (255, 255, 255))],
          "canvas.html": [(20, 20, (255, 0, 0)), (40, 40, (255, 255, 255)), (100, 20, (127, 127, 255)), (280, 20, (255, 165, 0)), (360, 40, (255, 255, 255)), (440, 40, (128, 0, 128)), (40, 200, (250, 250, 8)), (120, 200, (198, 209, 220)), (200, 175, (133, 0, 255)), (456, 212, (0, 0, 255)), (520, 180, (0, 136, 255)), (520, 220, (255, 136, 0)), (40, 280, (153, 51, 153)), (600, 280, (120, 120, 0)), (47, 360, (85, 153, 217)), (127, 365, (212, 229, 246)), (287, 360, (192, 89, 74)), (367, 350, (235, 115, 83)), (607, 360, (226, 191, 240)), (207, 435, (39, 58, 68)), (447, 435, (42, 89, 74)), (607, 435, (212, 153, 215)), (47, 515, (91, 25, 42)), (287, 515, (158, 63, 176)), (660, 20, (221, 0, 0)), (800, 80, (255, 221, 0))],
          "canvas-live.html": [(600, 300, (0, 170, 0))],
          "shadows.html": [(110, 125, (198, 198, 198)), (32, 80, (224, 224, 224)), (232, 80, (186, 213, 241)), (385, 130, (254, 254, 255)), (585, 90, (204, 0, 0)), (500, 80, (255, 255, 255)), (650, 45, (155, 155, 155)), (710, 80, (255, 255, 255)), (837, 80, (0, 170, 0)), (910, 140, (197, 197, 197)), (43, 240, (0, 153, 204)), (252, 226, (156, 156, 156)), (790, 408, (185, 185, 185)), (1150, 300, (216, 216, 216)), (432, 300, (208, 208, 208)), (36, 360, (243, 222, 255))],
          "dialog.html": [(60, 690, (128, 128, 255)), (660, 390, (204, 255, 204))],  # the backdrop over the page, under the dialog
          "svg-css.html": [(60, 60, (178, 178, 255)), (158, 60, (255, 255, 255)), (118, 58, (255, 99, 71)), (260, 60, (46, 125, 50)),
                           (340, 60, (185, 208, 236)), (380, 60, (255, 255, 255)), (420, 60, (255, 215, 0)), (468, 60, (0, 0, 0)),
                           (498, 60, (255, 0, 0)), (558, 60, (218, 112, 214)), (48, 203, (128, 0, 128))]}


def pixel(bmp, x, y):
    with open(bmp, "rb") as f:
        b = f.read()
    at, w, h, bpp = (int.from_bytes(b[o:o + n], "little", signed=True) for o, n in ((10, 4), (18, 4), (22, 4), (28, 2)))
    row = y if h < 0 else h - 1 - y
    i = at + row * ((w * bpp // 8 + 3) & ~3) + x * bpp // 8
    return b[i + 2], b[i + 1], b[i]


def same_step(a, b):
    """The same, but for a rounding in where things are ("step N LOOKS at PLACES ...")."""
    a, b = a.split(" "), b.split(" ")
    return a == b or (len(a) > 4 and len(b) > 4 and a[3] == b[3] == "at" and a[:3] == b[:3] and a[5:] == b[5:] and abs(float(a[4]) - float(b[4])) < 2)


def steps_of(viewer, url, whole):
    env = dict(os.environ, SDL_VIDEODRIVER="offscreen", WNK_KEYS=",".join(["wait@1000"] * 8), LWV_FULL_BUILDS="1" if whole else "0")
    r = subprocess.run([viewer, json.dumps({"url": url})], env=env, cwd=os.path.dirname(viewer), capture_output=True, text=True, timeout=60)
    return re.findall(r"log: ((?:step|all) .*)", r.stdout + r.stderr)


def main():
    viewer = os.path.abspath(sys.argv[1])
    embed = os.path.abspath(sys.argv[sys.argv.index("--embed") + 1]) if "--embed" in sys.argv else None
    shots = os.path.abspath(sys.argv[sys.argv.index("--shots") + 1]) if "--shots" in sys.argv else None
    if shutil.which("ffmpeg") is None:
        print("SKIP: ffmpeg not found")
        return 77
    make_media()
    make_fonts()
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), functools.partial(Quiet, directory=HERE))
    threading.Thread(target=server.serve_forever, daemon=True).start()
    base = "http://127.0.0.1:%d/" % server.server_address[1]
    failed = 0
    data_dir = tempfile.mkdtemp(prefix="lwv-data-")  # @tmp in a case's launch parameters
    for i, (page, keys, expect) in enumerate(CASES):
        exe = viewer
        if page.startswith("embed:"):
            page = page[len("embed:"):]
            if embed is None:
                print("SKIP %d %s (no --embed)" % (i, page))
                continue
            exe = embed
        # "page|name=value,...": more launch parameters.
        extra = {}
        if "|" in page:
            page, more = page.split("|", 1)
            extra = {k: v.replace("@tmp", data_dir) for k, v in (kv.split("=", 1) for kv in more.split(","))}
        env = dict(os.environ, SDL_VIDEODRIVER="offscreen", WNK_KEYS=keys)
        shot = os.path.join(shots or data_dir, "case%d.bmp" % i)
        if shots or page in PIXELS:
            env["WNK_SHOT"] = shot
        params = json.dumps(dict({"url": base + page}, **extra))
        r = subprocess.run([exe, params], env=env, cwd=os.path.dirname(exe),
                           capture_output=True, text=True, timeout=60)
        log = r.stdout + r.stderr
        pos, missing = 0, None
        for pat in expect:
            m = re.compile(pat).search(log, pos)
            if m is None:
                missing = pat
                break
            pos = m.end()
        for x, y, want in PIXELS.get(page, []) if missing is None else []:
            got = pixel(shot, x, y)
            if max(abs(a - b) for a, b in zip(got, want)) > 6:
                missing = "%r at %d,%d, not %r" % (want, x, y, got)
                break
        ok = r.returncode == 0 and missing is None
        failed += not ok
        print("%s %d %s%s" % ("PASS" if ok else "FAIL", i, page, "" if ok else " (exit %d, missing %r)" % (r.returncode, missing)))
        if not ok:
            print("\n".join(l for l in log.splitlines() if "console" in l or "media" in l)[-3000:])
    # What is updated in place looks as if the page had been built whole.
    for page in RANDOM:
        steps, whole = steps_of(viewer, base + page, False), steps_of(viewer, base + page, True)
        wrong = next((b for a, b in zip(steps, whole) if not same_step(a, b)), None)
        ok = wrong is None and len(steps) == len(whole) and "all steps done" in steps
        failed += not ok
        print("%s %s%s" % ("PASS" if ok else "FAIL", page, "" if ok else " (%s)" % (wrong or "not all steps ran")))
    server.shutdown()
    shutil.rmtree(data_dir, ignore_errors=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
