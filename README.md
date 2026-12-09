# Lightwebview

A small headless web engine for apps that need a WebView only to run a page's
scripts: to find the stream URL a player page builds, to pass a script
challenge, or to read what a page loads. Meant for LG webOS TVs, where an app
cannot embed the system browser, and for any Linux device.

* **JavaScript:** [QuickJS-ng](https://github.com/quickjs-ng/quickjs) (ES2023,
  modules, `eval`, `with`; about 1 MB of code). Kept behind one file
  (`src/browser.cpp`) so another engine could be swapped in.
* **HTML, DOM, CSS selectors, URLs:** [lexbor](https://github.com/lexbor/lexbor).
  Its DOM is the only copy of the page, so a renderer can be added on top of it
  later (lexbor also has a CSS parser and style module).
* **Network:** libcurl, loaded at run time (`libcurl.so.4`), with a cookie jar.
* **The browser environment** (`src/prelude.js`): events, DOM interfaces, timers,
  `fetch`, `XMLHttpRequest`, `URL`, storage, `postMessage`, iframes (each with
  its own global object), `document.write`, module scripts, and media elements
  and `MediaSource` that accept a stream without playing it.

Nothing is drawn: layout queries return a fixed plausible box, and media never
plays. The engine records every request, and the embedding app can block one
or stop the page when a URL it wants appears.

## Build

    tools/fetch-deps.sh
    cmake -S . -B build && cmake --build build -j
    python3 tests/run_fixtures.py build/lwv

## Use

    build/lwv https://example.com/player              # every request
    build/lwv https://example.com/player --sniff 'm3u8|mp4'   # first stream URL
    build/lwv URL --eval 'document.title' --console --errors --json

From C++, see `include/lightwebview.hpp`:

    lwv::Options opt;
    opt.on_request = [&](const lwv::RequestInfo &r) { ...; return true; };
    lwv::Browser b(opt);
    lwv::LoadResult r = b.load(url);

## Status

First prototype, host only. Tested with the pages in `tests/fixtures` and with
hls.js loading a public test stream. Not yet built for webOS.

## Licences

QuickJS-ng: MIT. lexbor: Apache-2.0. libcurl (headers; the library is the
system's): curl licence.
