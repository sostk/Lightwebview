# Lightwebview

A lightweight web engine and WebView for **LG webOS TVs** and other Linux devices, for apps that
cannot embed the system browser.

It runs a page's JavaScript, lays the page out and draws it, and plays its video on the TV's hardware
decoder. On the TV it appears as an ordinary view inside a
[webOS native app kit](https://github.com/Native-Webos/webos-native-app-kit) app, driven by the
remote. It also runs **headless**: load a page, run its scripts and see what it requests, for example
to find the stream URL a player page builds.

> **Status: prototype.** It runs real sites on an LG C1 (Wikipedia, Internet Archive, PeerTube,
> YouTube's watch page), but much of the web platform is still missing. See [Limitations](#limitations).

## Features

- **JavaScript** by [QuickJS-ng](https://github.com/quickjs-ng/quickjs) (ES2023, modules), with a
  browser environment written for it: DOM, events, timers, `fetch`, `XMLHttpRequest`, iframes,
  custom elements and shadow DOM, `postMessage` and message ports, `MutationObserver` and the other observers, `getComputedStyle`,
  `history`, storage.
- **WebAssembly** by an interpreter of its own (2.0 without vectors): externref and growing tables, as
  wasm-bindgen's output needs, several results, bulk memory, streaming compilation.
- WebSocket, and `crypto.subtle` on secure pages: SHA-1/2, HMAC, AES (CBC, CTR, GCM), PBKDF2 and HKDF; no
  public-key algorithms.
- **Fonts:** Liberation Sans, Serif and Mono with their bold and italic, and pages' own (`@font-face`): WOFF2, WOFF, TrueType
  and OpenType, variable weights, `unicode-range`. A page's font is read with every offset checked and written anew before
  anything draws with it.
- **HTML and CSS selectors** by [lexbor](https://github.com/lexbor/lexbor). **Layout** by
  [litehtml](https://github.com/litehtml/litehtml), patched so that a DOM change restyles only the
  part it touched. Nested rules, layers, `:has()`, container queries and `@property` work.
- **Media:** `<video>`, `<audio>`, HLS, DASH and **MediaSource**, so YouTube's own player works.
  Video plays on the TV's hardware video plane, or in software on a PC.
- **Animations:** `@keyframes`, transitions of opacity, transform, sizes, places, colours, corners, shadows and visibility, `element.animate()`, with their events; what scripts move frame by frame is as cheap.
- **Text:** cut off with an ellipsis (`text-overflow`, `-webkit-line-clamp`), broken within words, on gradients (`background-clip: text`), with shadows.
- **Images and SVG:** `<img>` with load events and `object-fit`, inline SVG, SVG images and backgrounds.
- **`lwv::WebView`**, a kit view an app places wherever it likes:
  - **Remote control:** the arrows move a focus ring between links, buttons and fields (in iframes too, such as an embedded player's play button), and scroll
    when there is nothing to move to. OK clicks the focused element; a `<select>` opens its list, a text field LG's
    on-screen keyboard. Back goes back.
  - **Pointer:** clicks, `:hover` and `:active` styles, `wheel` events; elements with `overflow` scroll under the wheel and
    the remote.
  - **Page events:** load started and finished, URL changed, title changed, and a hook to cancel
    navigations the page asks for.
  - **App ↔ page messages:** `lwvHost.postMessage(text)` in the page, `post_message(text)` in the
    app; plus `evaluate(script)`.
  - **Cookies and storage:** cookies with expiry and persistent `localStorage`, kept in the app's
    writable folder, with switches and clear functions for the app.
- **Headless tool `lwv`:** lists every request a page makes, or stops at the first one that matches.

## Quick start

Needs CMake, a C++20 compiler and libcurl; the viewer also needs SDL2.

```sh
tools/fetch-deps.sh                           # pinned dependencies (deps.lock) and patches
cmake -S . -B build && cmake --build build -j
python3 tests/run_fixtures.py build/lwv       # headless tests
python3 tests/run_host.py build/lwv-host
python3 tests/run_tls.py build/lwv
python3 tests/run_cache.py build/lwv
python3 tests/speed/run.py build/lwv   # script speed; name two builds to compare them

build/lwv https://example.com/player --sniff 'm3u8|mp4'   # print the first stream URL
build/lwv https://example.com/ --eval 'document.title' --json
```

The viewer on a PC:

```sh
cmake -S . -B build-view -DLWV_BUILD_VIEWER=ON && cmake --build build-view -j
build-view/viewer/lwv-view '{"url":"https://example.com/"}'
(cd build-view && ctest)                      # headless and viewer tests
```

The webOS packages, with the kit's NDK (`WEBOS_NDK`):

```sh
cmake -S . -B build-webos -DLWV_BUILD_VIEWER=ON -DLWV_BUILD_CLI=OFF -DLWV_BUILD_TESTS=OFF \
      -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE=$WEBOS_NDK/share/buildroot/toolchainfile.cmake
cmake --build build-webos --target lwv-view-ipk lwv-embed-ipk   # build-webos/dist/*.ipk
ares-install -d tv build-webos/dist/org.lwv.view_0.1.0_arm.ipk
```

## Using it

### In a webOS app

```cpp
#include "lwv/webview.hpp"

lwv::WebViewConfig config;
config.url = "https://example.com/";
config.on_title_changed = [](const std::string &title) { /* ... */ };
config.on_message = [](const std::string &text) { /* the page called lwvHost.postMessage */ };
config.on_back_at_start = [&ctx] { ctx.quit("done"); };

auto &web = ctx.ui().root().add<lwv::WebView>(ctx, config);
ctx.ui().focus(&web);
web.evaluate("document.title", [](const std::string &json) { /* ... */ });
```

```cmake
target_link_libraries(my-app PRIVATE lwv_webview)
lwv_webview_add_fonts(my-app)
lwv_webview_add_package(TARGET my-app APPID ... TITLE ... VERSION ... VENDOR ...)
```

[`examples/embed`](examples/embed/main.cpp) puts a WebView under a row of buttons and uses most of
the API. The full API is in [`webview/include/lwv/webview.hpp`](webview/include/lwv/webview.hpp).

### Headless, from C++

```cpp
#include "lightwebview.hpp"

lwv::Options opt;
opt.on_request = [](const lwv::RequestInfo &r) { /* see each request; false blocks it */ return true; };
lwv::Browser browser(opt);
lwv::LoadResult result = browser.load("https://example.com/player");
```

`on_intercept` can answer a request in the server's place, and `resolve_host` looks host names up (DNS over
HTTPS, say) instead of the system. See [`include/lightwebview.hpp`](include/lightwebview.hpp).

## Layout of the repository

| Path | What |
|---|---|
| `src/`, `include/` | The engine: browser, DOM bindings, network, MediaSource, layout and display list |
| `src/prelude.js` | The browser environment in JavaScript (Web APIs over the engine's native functions) |
| `webview/` | `lwv::WebView` for kit apps: drawing, input, focus, media playback |
| `viewer/` | `lwv-view`, a full-screen WebView app |
| `examples/embed/` | `lwv-embed`, a WebView inside a kit screen |
| `tools/` | `lwv` (headless tool), `lwv-host` (a page driven over stdin and stdout, for a host in another process), `fetch-deps.sh` |
| `patches/` | Changes to QuickJS, litehtml and nanosvg, applied by `fetch-deps.sh` |
| `tests/` | Headless fixtures and viewer tests (scripted keys, screenshots) |
| `docs/NOTES.md` | Detailed notes and TV measurements |

## Tested on

- PC (Linux): all tests in `tests/`.
- LG OLED65C1, webOS 6.5.3: Internet Archive and PeerTube embeds and YouTube's watch page play on
  the hardware decoder. YouTube uses about 0.2 of a core while playing, once loaded. Remote focus,
  the on-screen keyboard, and kept cookies and storage work.
  Details in [docs/NOTES.md](docs/NOTES.md#status).

## Limitations

No DRM (EME), so protected video doesn't play (Vimeo's other videos do). WebAssembly has no vectors (SIMD) or threads.
Also missing: WebGL, text selection, rich-text fields (`contenteditable`), kerning and ligatures in
pages' fonts, ``clip-path` and CSS `scale` transforms. A page that changes all the time is laid out
whole on each change, which is the main cost on large pages.

## Licence

The engine (`src/`, `include/`, `tools/`) is **MIT**. `webview/`, `viewer/` and `examples/` link the
GPL webOS native app kit and are **GPL-3.0-or-later**, as is an app that uses `lwv::WebView`. See
[LICENSE](LICENSE) and [LICENSE.GPL-3.0](LICENSE.GPL-3.0); the dependencies keep their own licences.

## Author

[sostk](https://github.com/sostk)
