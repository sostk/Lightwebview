# Lightwebview: detailed notes

What each part does and how, the build details, and every measurement on the TV so far. The
front page is [../README.md](../README.md).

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
  `fetch` (with streamed bodies: `ReadableStream`, `WritableStream`, `TransformStream` and the
  text encoding streams), `XMLHttpRequest`, `URL`, storage, `postMessage`, a CSSOM over `<style>`
  elements (`insertRule` writes into them, as CSS-in-JS libraries need), iframes (each with
  its own global object), `document.write`, module scripts, and media elements
  and `MediaSource` that accept a stream without playing it (headless) or
  play it through the app's media host.

Headless, the engine records every request, and the embedding app can block one
or stop the page when a URL it wants appears.

## Drawing pages and playing media

* **Layout:** [litehtml](https://github.com/litehtml/litehtml), built from the
  lexbor DOM whenever scripts change it (`lightwebview_render`,
  `include/lightwebview_render.hpp`). The output is a display list (fills,
  borders, text, images, video boxes) that any renderer can draw; fonts and
  image decoding are supplied by the app.
* **`lwv::WebView`** (`webview/`, `webview/include/lwv/webview.hpp`): a web
  page as a view of a
  [webOS native app kit](https://github.com/Native-Webos/webos-native-app-kit)
  app, laid out wherever the app's view tree puts it. Each one runs its engine
  on its own thread; the kit's UI thread draws the latest display list scaled
  into the view's box. It takes input the kit's way: when focused, the arrows
  move a focus ring between the page's links, buttons and form controls (the
  nearest one that way, on screen or just past it; else they scroll, and an
  arrow the page cannot scroll any further moves the kit's focus on); OK
  activates the focused element as a click, and on a text field opens the
  keyboard (LG's on-screen one on the TV): typed text, Backspace and Enter
  reach the page with their key and input events, Enter submits the field's
  form. Channel up/down scroll by a screen, a pointer click is a click on the
  page (and focuses what it hits), the wheel scrolls, Back goes back,
  Play/Pause toggles the page's first media element. `focus()`, `blur()`,
  `document.activeElement` and focus events work.
  Cookies expire as their `Expires`/`Max-Age` say; persistent ones and each
  origin's `localStorage` are kept between runs in `data_dir` (by default the
  package's `.wnk-state/lwv`, the directory a jailed app may write; files
  readable by the user only), `sessionStorage` for the run. The app may turn
  cookies or DOM storage off, set and read cookies, and clear both
  (`set_cookie`, `get_cookies`, `clear_cookies`, `clear_storage`).
  The app hears of the main document's loads (`on_load_started`,
  `on_load_finished`), URL changes without a load (redirects, `pushState`,
  `#fragments`, back within the page) and title changes, may cancel the
  navigations the page asks for (`on_navigation`), and exchanges strings with
  it: the page calls `lwvHost.postMessage(text)` (`on_message`) and gets the
  app's `post_message(text)` as `message` events on `lwvHost`. `pushState`,
  `replaceState`, fragments and `history.back()` work within a document
  (`popstate`, `hashchange`).
  Forms post (urlencoded, multipart, text/plain; a 303 or a 301/302 after a
  POST continues with GET, as browsers do) and reach their controls by name
  (`form.q`, `form.elements.q`). An app can open a document from markup
  (`open_html(html, base_url)`; back to it, `reload()` and
  `location.reload()` open that markup again, not `base_url`), add headers to a document's request (`open(url, headers)`), run
  its own scripts in each document before and after the page's
  (`set_user_scripts`), resize the page (`Page::set_viewport`, a `resize`
  event) and ask `can_go_back()`. The remote skips elements that can't be
  seen (`visibility: hidden`, opacity 0) and stops on `<video controls>` and
  `<audio controls>`, where OK plays or pauses them. Those draw the
  browser's controls (play or pause, the time, a progress bar; a playing
  video's only while focused), a video its `poster` until it plays, and
  `playbackRate` goes to the host (`MediaHost::set_rate`); icons drawn with CSS masks show (a
  solid colour cut out by one `mask-image`, or `-webkit-mask-image`; other
  masks are drawn unmasked), and `body`'s overflow is the
  viewport's when the root's is visible (pages with `html, body { height:
  100% }` scroll whole).
  Elements that scroll (`overflow`) do: from scripts (`scrollTop`,
  `scrollTo()`, `scrollIntoView()`, `scroll` events), with the wheel (a `wheel` event first, which the page may
  keep; then the innermost element under the pointer that can still move) and with the remote (the
  arrows go through what is in one, scroll it to its end, then leave it; one with nothing to focus
  takes the focus itself). A position is kept through layouts and `display: none`; scrolling one only
  records the drawing again. `:hover` and `:active` follow the pointer, in frames too. Not yet: a
  document in a frame does not scroll, nor does a sticky box stick inside an element that scrolls;
  `scroll-behavior: smooth` jumps.
* **lwv-view** (`viewer/`): one WebView filling the screen.
  **lwv-embed** (`examples/embed/`): a WebView below a row of kit buttons and a
  label, showing `load()`, `go_back()`, `evaluate()` and `on_console`.
  On the C1 (commit 1827d8f, remote keys only): Wikipedia's webOS article
  draws inset below the buttons; Down scrolls it, Up past the top moves focus
  to the buttons, OK on Title shows "webOS - Wikipedia", Down goes back into
  the page.
* **`<video>` and `<audio>`** play through the kit's media pipeline: progressive
  files with its FFmpeg demuxer, HLS and DASH with its adaptive source. The page
  sees the usual events (`loadedmetadata`, `playing`, `timeupdate`, `pause`,
  `ended`, ...) and `currentTime`, `duration`, `videoWidth`. On the TV the
  picture is the hardware video plane under a hole in the UI. On a PC, video
  is decoded in software by `liblwv-softdec.so` (its own static FFmpeg 9.0 with
  only the H.264, HEVC and VP9 decoders and swscale, every FFmpeg symbol hidden)
  and audio plays through SDL.
* **Images:** `<img>` elements (parsed, inserted, `new Image()`) download
  their image once, shared with drawing, and fire `load` or `error` with
  `naturalWidth`/`naturalHeight`, `complete` and `decode()`; sites that show a
  thumbnail only after its load event (YouTube) draw it. Downloads stay in a
  48 MB cache. `Options::load_images = false` reports image requests without
  making them (the `lwv` tool's default; `--images` turns loading on).
* **SVG:** inline `<svg>` elements, SVG files in `<img>` and CSS backgrounds,
  and `data:` SVG URLs, drawn with nanosvg (paths, shapes, gradients, strokes,
  transforms; `currentColor` and the CSS `fill` apply). `<clipPath>`s cut
  shapes, `<mask>`s too: each is a picture of its own (`only_mask` in `svg.cpp`). An `<svg>` without a `viewBox`
  has the page's units (`Svg::in_box`). SVG files are drawn again when shown larger than before. A `<use>` is what it stands for, put in
  its place: by the page's tree in inline drawings (`View::add_shapes`; made again when a sprite comes later, `uses_changed`),
  by the text in files (`expand_uses`), and from other files (`Page::Impl::sprite`). No filters.
* **Web components:** custom elements (upgrades and lifecycle callbacks),
  shadow DOM drawn in place with `<slot>`s filled, constructable style sheets
  and `adoptedStyleSheets` (each tree's styles are its own; `:host`, `::slotted()` and
  `::part()` cross as they should. litehtml has a number for each element's and selector's tree, the same for all trees with
  the same style sheets, so a hundred of one component cost its rules once), and a standard `TreeWalker`, so Lit components work.
* Tested embeds: video.js and hls.js players, Internet Archive (Lit and JW
  Player, MP4), Wikimedia Commons (VP9 WebM after its DASH offer fails),
  PeerTube (HLS with separate audio), YouTube's watch page (MediaSource).
  Vimeo needs DRM (EME); YouTube embeds opened directly refuse to play.
* **`MediaSource`** (Media Source Extensions) when the media host plays it
  (`MediaHost::mse_*`; lwv-view does): players that download segments
  themselves (YouTube, dash.js, hls.js, Shaka) append fragmented MP4 or WebM.
  The engine splits appends into whole segments with their times
  (`src/mse.cpp`: `buffered`, `remove()`, update events, Chrome's quotas); the
  WebView's `MseSource` (`webview/src/mse_source.cpp`) plays each SourceBuffer with
  an FfmpegSource reading its init segment and media segments in time order
  and merges them, as the kit's AdaptiveSource plays DASH. A seek reopens each
  buffer at the segment holding the target (waiting for the page to append
  it); a new init segment (a quality change) reopens it there. Types: H.264,
  HEVC and AAC in MP4; VP9 (profile 0) and Opus in WebM; up to 1080p60 SDR.
  YouTube's watch page plays (VP9 and Opus, its own player and quality
  changes). Not done: `timestampOffset`, append windows, `sequence` mode,
  AV1, HDR, EME.
- HTTP cache: with `Options::cache_dir` (`--cache DIR` for `lwv` and `lwv-host`) answers to GET are kept in files
  as their `Cache-Control`, `Expires`, `ETag`, `Last-Modified` and `Vary` allow, for later pages and runs, in any
  number of processes at once. Nothing is kept on a guess (no freshness from `Last-Modified`), nor any answer that
  sets a cookie. Unlike desktop browsers' it is not split by the top document's site.
- Compiled scripts are kept in the same folder: the prelude, and scripts from the network of 16 KB or more unless
  their server said `no-store`. Reading one takes a tenth of compiling it. It is found by the script's URL, the
  SHA-256 of its text and that of the QuickJS sources, so neither a changed script nor another build gets it. The
  folder has to be the engine's alone: QuickJS trusts what it reads there. Inline scripts are compiled
  each time, as are modules that import with attributes. The WebView keeps the folder in its `data_dir` (`cache_bytes`).

- **Above the page.** `<dialog>` (`showModal()`, backdrop, `method="dialog"`, `closedby`), popovers and the buttons that open them
  (`popovertarget`, `command`). Back closes the top one before it goes back; under a modal dialog the remote stays in it.
  There is no real top layer: they are fixed boxes with the highest `z-index`, so an ancestor with its own stacking
  context keeps them in it. A backdrop is an element after its dialog (`::backdrop` is rewritten to match it).
- **Import maps**, also several and with scopes, and `data:` modules. JSON and CSS modules are not there yet.
- **Modules together:** when a module's text arrives, the imports at its top (`imports_of`) are asked for at once, as are
  `<link rel=modulepreload>`; `module_load` then finds them there. `import()` waits in the background until its whole
  tree is there (`finish_imports`), and waiting for the network does not count as script time.
- **Colours:** `oklch()`, `oklab()`, `lab()`, `lch()`, `hwb()`, `color()`, `color-mix()`, `light-dark()` (the light one), relative
  colours; cut to sRGB as browsers do. `currentcolor` mixes only with something transparent. `initial`, `unset` and `all:`
  work, `revert` is ignored. **Box shadows** are one small picture per shape, stretched from its middle. `aspect-ratio`
  works on boxes and pictures. Not yet: a radius of its own for each corner.
- **Fonts.** The view's: Liberation 2.1.5 (`tools/fetch-deps.sh`; 4.4 MB in a package), as wide as Arial, Times and
  Courier; text without a font is serif, as in browsers. Pages' (`src/render/faces.cpp` reads `@font-face` and picks,
  `src/render/webfont.cpp` makes the font): a file is loaded when a text needs one of its characters and the text is in
  the next font until then. It becomes a plain TrueType font: unpacked (Google's WOFF2 decoder, our inflate), a
  variable font's weight applied, CFF curves made quadratic, composites taken apart. stb_truetype, which the kit draws with,
  checks nothing, so nothing of the file itself reaches it. `tests/fuzz/run.sh` damages fonts under the sanitizers. Kerning
  (GPOS pairs, or an old `kern` table) becomes a plain `kern` table for Latin, Greek and Cyrillic; the optical size axis
  follows the font size, in steps that share a font. Ligatures (GSUB: "fi", and icon fonts that spell an icon's name) get a
  character of their own in the made font, and `each_run` puts it in the text's place. Not yet: kerning with a space (words are
  measured one by one), axes other than these two, CFF2.
  `document.fonts` tells of the fonts of the style sheets and those added by scripts (rules of the document's adopted sheets);
  how many are on their way comes with each `laidOut`. `getComputedStyle()` of shapes in an inline `<svg>` comes from `shape_els_`.
  Letters are placed one by one, as the layout measured them: the kit draws at whole pixel sizes.

Not yet: text selection, seeking from the media controls,
per-element volume on the TV, CSS `scale`
transforms (YouTube's progress bar is drawn full). A change to the page builds its styles and layout again for the
whole page (parsed stylesheets are reused); the viewer waits three times as
long as the last build took before the next, so pages that change all the time
keep most of a core free.

**Typing.** What is typed or set in a field, and the caret or selection in it, are kept in the prelude (`fields`) and
drawn by litehtml's own form controls (`Frame::values`, `Frame::carets`). The engine writes typed text directly, not
through the element's `value`, which a page may have replaced: React tells by that what the user did. Keys and events
come in Chrome's order (`tests/render/typing.txt` is what Chrome logged for the keys of `typing.html`). Left, Right,
Home and End move the caret, a click places it. Enter clicks the form's first submit button; what is wrong with a
required or malformed field is said in a bubble beside it, and the form is not sent. While a field says that its list
of suggestions is open (`aria-expanded`, `aria-activedescendant`), Up and Down go through the list, OK takes the
entry and Back closes it (`Page::suggestion_key`); without that they leave the field as before. With LG's keyboard
the field is scrolled to the upper part of the screen first (`LWV_KEYBOARD=1` does so on a PC). Not there: selecting
text with the remote, copying, `contenteditable`, date and colour pickers, choosing files, `<datalist>` lists.

**In an app of its own.** An app keeps its source apart and adds this project at a fixed commit: include the kit
(`WnkApp.cmake` of `third_party/kit`, with `WNK_FFMPEG` on), then `add_subdirectory` this folder with
`LWV_BUILD_WEBVIEW` on and the CLI, viewer and tests off, and link `lwv_webview`. For a browser's needs the view has
`go_to` (a new address that keeps the history), `go_back`, `go_forward`, `get_history` and `open_history` (a tab put
aside and opened again) and `set_viewport_width` (fewer CSS pixels across: everything larger).

**First picture.** The style sheets a new document names are asked for at once, and the page before stays on the screen
until they are there (five seconds at most): without that a page showed bare first, and was built twice. The scripts of
its markup wait for them too, as they may measure the page.

**Gradients** are pictures made once and kept (`draw_gradient`): one pixel wide where they run straight, small where
they are smooth, at full size where they have edges or round corners.

`src/render/effects.cpp`: the kit clips to rectangles only, so what a box with `overflow: hidden` and round corners
cuts is drawn as a round fill where it is a fill of the whole box, and else as a picture with the corners taken away
(kept by picture and shape). Text, borders and video are not cut. `filter` changes the colours of what was drawn
(brightness, contrast, grayscale, hue-rotate, invert, opacity, saturate, sepia); blur and drop-shadow do nothing.

**Nodes and scripts.** Every node a script has seen has one JavaScript object, which `Frame::wrappers` holds. When an
element is emptied (`innerHTML`, `textContent`), content that a script still reaches is taken out and kept
(`Frame::kept`), the rest is freed at once; what is kept is looked through again as it grows and freed when no script
reaches it (`JS_GetRefCount`, QuickJS patch 0006). Nodes taken out one by one (`removeChild`) live until the page ends.

**Canvas.** `<canvas>` has the 2D context, drawn in software: `src/canvas.cpp` (paths, strokes, gradients, patterns,
shadows, the blend modes, images, text; no scripts in it), `src/canvas_js.cpp` (its methods and properties) and the
prelude (which images may be drawn, what may be read back, `OffscreenCanvas`, `ImageBitmap`, `DOMMatrix`). Its
pixels go to the view as a `LiveImage` on the display list: drawing on it lays nothing out and makes no new list,
only new pixels for one texture (`Page::update_canvases`, up to 60 times a second). A picture of another site
taints a canvas unless it was asked for with `crossorigin` and the site shares it: it can then not be read.
Letters come from the app (`Fonts::letters`); without it, as in the headless tool, canvases have no text. A canvas
is at most 32 million pixels, larger ones stay empty. Pictures from `blob:` addresses are shown too, on pages as
well. Against Chrome, `tests/render/canvas.html` gives the same numbers and the same colours inside shapes; edges
differ by rounding, and letters stand on whole pixels. Not there: WebGL, `<video>` frames, `filter`, JPEG and WebP
export (PNG is given), characters only the system's fonts have (emoji, East Asian text), drawing from a worker onto
a page's canvas. On a PC, 1280x600 with 150 circles, 40 images and a text takes 6 ms a frame; a TV was not measured.

## Build

    tools/fetch-deps.sh
    cmake -S . -B build && cmake --build build -j
    python3 tests/run_fixtures.py build/lwv

The viewer (host build; needs SDL2 and ffmpeg for the test media):

    cmake -S . -B build-view -DLWV_BUILD_VIEWER=ON && cmake --build build-view -j
    build-view/viewer/lwv-view '{"url":"https://example.com/"}'
    (cd build-view && ctest)       # headless fixtures and tests/run_viewer.py

`tools/fetch-deps.sh` checks out the commits in `deps.lock` and applies
`patches/<name>/*.patch` (litehtml: parsed stylesheets reused between builds,
selectors indexed by class, id, required attribute and tag, part of a document
styled again, each stylesheet parsed and cached on its own).

A DOM change restyles only what it touched: a child added builds that child
(its siblings keep their elements); text or markup set builds the element's
subtree; an element whose `style` or other drawn attribute changed is built
again, and for an attribute some selector tests, its later siblings too.
`aria-*`, `data-*` and similar attributes no selector tests change nothing.
Selectors that depend on other elements (`:has()`, `:first-child`,
`:nth-child()`, `+`, `~`) are tested on the elements around the change before
and after it. If one matches differently, the stylesheets changed, or the
change covers more than a third of the page, everything is built again, as
with `LWV_FULL_BUILDS=1` (to compare the two). `LWV_PROF=1` logs why.

Animations (`src/render/motion.cpp`, `View::move_all`): the styles only name them; the View keeps
their time and gives elements the opacity and transform of the moment without a layout, and only the
moving elements' part of the display list is made again (`draw_again`). Other properties of
`@keyframes` are styled and laid out at every step.

Transitions run for opacity, transform, lengths (width, height, their limits, offsets, margins, paddings), the
colours of text, background and borders, visibility, corners and shadows (`css_properties::look_names`). An element shows a value on the way
(`glide`) and keeps the style's own beside it. A step of a length costs a layout and a recording, one of a colour a
recording, so they take a third of the time at most (`View::step_took`) and still end in time. More than 100 at once jump,
as do text colours of large parts. Between pixels and percentages they are both on the way (`css_length::between`). Not done:
font-size, border-width, flex-grow, grid tracks and the like, which change at once and send no events.

What scripts move for each frame (another `transform` or `opacity` in the inline style, a second time within 250 ms:
`View::slide`) is likewise only drawn elsewhere, and styled and laid out when it rests or anything else changes.
`random-moves.html` compares that with whole builds. `requestAnimationFrame` runs once per drawn frame, 60 a second at
most (`Browser::set_frame_ms`).

`clip-path` (every shape but `shape()`): `render_item::clip_path` works out where the shape is, `pop_clip_path` in
`page.cpp` keeps what is all inside it, drops what is all outside, and draws the rest on a picture through it. Text, too,
only becomes a picture where the edge goes through it. Upright insets are plain clipping. Videos and canvases are cut to the
shape's box only. It counts for hit tests and glides between shapes of one kind.

`mix-blend-mode` and `isolation`: litehtml names each stacking context (`begin_context`) and each blended element (`push_blend`).
`pop_blend` sets `Op::blend`; the webview's `Blender` (`webview/src/blend.cpp`) draws such an op with GLES2, five of the modes by GL's
own factors and the others from a copy of what is under them. An element with nothing behind it in its context is drawn as it is; when
only part of it has something behind it, the whole context is drawn on one picture first (`flatten`), where `Canvas` blends.

`filter`: colour functions change each drawing's own colours (`recolour`). `blur()` and `drop-shadow()` need what an element drew as one
picture (`spread`), smaller the wider the blur, and are clipped by what is around only after that, as transforms are. Videos and canvases stay
as they are; `url()` is not done. `backdrop-filter` is an `Op::Kind::Backdrop`, which `Blender::backdrop` does as it draws: a copy of what is
under it, halved until the blur is narrow, blurred both ways, and drawn back with round corners. What is turned has none.

`border-image` is drawn in nine pieces (`draw_border_image`) from a gradient or a picture; `repeat` and `space` are drawn as `round`, and
inline boxes have none. `@scope` is written as selectors when a sheet is read (`css::scoped`): the subject must be in a root and not in a
limit; roots nearer to an element do not go before others, and a `@scope` without a root is left out. `env()` knows the safe areas (0px)
and else takes the value given for that.

What of a text is drawn, if not all of it in its place, is its item's `shown_text`: a word's pieces where lines break within
it (`place_pieces`), or what is left before an ellipsis (`cut_line`, for `text-overflow` and `-webkit-line-clamp`). Text over
`background-clip: text` is drawn letter by letter in strips of the ground's colours (`draw_text_on_ground`), and a blurred
`text-shadow` is many faint copies. Not done: the text of an ellipsis in right-to-left lines, `hyphens`.

A style that a script sets counts only if the engine would take it from a style sheet (`takesStyle` in `src/prelude.js`);
properties unknown here are kept as written. Margins, paddings and the like are kept side by side and written together.

`@container` rules, and lengths like `1cqw`, go by how large the elements around were laid out last
(`element::container`). `document::match_containers` runs after each layout: where a container has another size it styles
again what that is different for, lays it out, and looks once more, as containers are in one another. So a page with them
is laid out twice when it is built. Something in a condition that is not known here (`scroll-state()`) makes it never hold,
as in Chrome. `random-containers.html` compares that with whole builds; with an `x` after its numbers it leaves out floats,
margins and lines, and then is within 2 pixels of Chrome. Not done: writing modes (a container's inline size is its width).

Custom properties that `@property` or `CSS.registerProperty` name (Tailwind 4 needs them for borders and shadows) are looked
up in the parsed sheets (`document::registered`). Whether a value fits the syntax is not looked at, and `2em` stays `2em`.

SVG elements have their own names, namespace and classes. `getBBox`, `getTotalLength` and the like are worked out from the
attributes in `src/prelude.js`; a `transform` or `d` that a style sheet gives is not seen by them, and a text's box is a guess.

A link's or form's `target` finds the frame of that name (`targetOf`); one that is not there, and `_blank`, load in this window.

`:has()` is looked up in an index of the tree (`document::find_in`) that lives as long as nothing in the tree changes
(`document::still`): make one around anything that matches many rules.

A module script runs once all it imports is there (`Browser::Impl::script_ready`), as far as `imports_of` can tell from
the beginning of the files; what that misses is waited for, and the page stands still meanwhile.

`Intl` speaks English only: numbers, plurals, times ago and lists as written in the US, the UK, Australia, Canada, India,
New Zealand, Ireland, South Africa and others. Pages rendered on a server compare theirs with ours (React builds the page
again when one differs), so `numbers.html` holds Chrome's output.

`LWV_WAITS=1` tells what the page stood still for: files, turns of over three seconds (where the script is), and changes
that took over 60 ms.

`LWV_JSPROF=1` logs which functions of the pages take the time, after every two seconds of script.
`LWV_JSMEM=10` writes what the scripts' memory is made of, every ten seconds.

The webOS package, with the kit's NDK (`WEBOS_NDK` or `~/webos-ndk`):

    cmake -S . -B build-webos -DLWV_BUILD_VIEWER=ON -DLWV_BUILD_CLI=OFF -DLWV_BUILD_TESTS=OFF \
          -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE=$WEBOS_NDK/share/buildroot/toolchainfile.cmake
    cmake --build build-webos --target lwv-view-ipk     # build-webos/dist/org.lwv.view_0.1.0_arm.ipk
    cmake --build build-webos --target lwv-embed-ipk    # build-webos/dist/org.lwv.embed_0.1.0_arm.ipk
    cmake --build build-webos --target lwv-view-verify  # firmware library check

Launch parameters: `url`, `ua` (user agent), `prof` (`"1"`: as `LWV_PROF=1`,
which logs once a second the time spent building, laying out and drawing).

## Use

    build/lwv https://example.com/player              # every request
    build/lwv https://example.com/player --sniff 'm3u8|mp4'   # first stream URL
    build/lwv URL --eval 'document.title' --console --errors --json

From C++, see `include/lightwebview.hpp`:

    lwv::Options opt;
    opt.on_request = [&](const lwv::RequestInfo &r) { ...; return true; };
    lwv::Browser b(opt);
    lwv::LoadResult r = b.load(url);

In a kit app, see `webview/include/lwv/webview.hpp` and `examples/embed/`:

    lwv::WebViewConfig config;
    config.url = "https://example.com/";
    config.on_back_at_start = [&ctx] { ctx.quit("done"); };
    auto &web = ctx.ui().root().add<lwv::WebView>(ctx, config);
    ctx.ui().focus(&web);
    web.evaluate("document.title", [](const std::string &json) { ... });

and in CMake (inside this tree, with `LWV_BUILD_VIEWER=ON`):

    target_link_libraries(my-app PRIVATE lwv_webview)
    lwv_webview_add_fonts(my-app)               # the WebView's fonts, as fonts/
    lwv_webview_add_package(TARGET my-app APPID ... TITLE ... VERSION ... VENDOR ...
                            ICON ... LARGE_ICON ... EXPECTED_NEEDED ...)  # webOS: the kit's
                                                # package, with the fonts and FFmpeg
## WebAssembly

`src/wasm.cpp` validates a module whole and translates each function to three-address code over its
frame's slots, then interprets it; `src/wasm_js.cpp` and the prelude make the page's `WebAssembly` object.

`tests/run_wasm_spec.py` runs the official core suite (specification tag wg-2.0.draft1, converted with
wabt 1.0.42): 27,273 assertions pass, also under AddressSanitizer, and 2 fail. Those two in
`conversions.wast` pass a signalling NaN through a script number, which makes it quiet.

On a PC a loop of eight instructions takes about 5 ns a turn. Not measured on a TV.

## Status

Prototype. Tested on a PC: the headless fixtures in `tests/fixtures`, and in
`tests/render` a page drawn with styles, images and a gradient, an MP4 with
sound, an HLS stream, an MP3, a button that pauses the video, and a link.

On an LG OLED65C1 (webOS 6.5.3, firmware 03.53.45), 2026-12-10: the package
is 5.4 MB (12.8 MB installed: the viewer 8.7 MB, SDL 1.3 MB, FFmpeg 2.4 MB);
the kit's firmware check passes for webOS 5.3.1 to 11.2.0. The Internet
Archive and PeerTube embeds load and play through the TV's hardware decoder
(30 and 24 fps, no dropped frames); Commons loads. While playing: about 120 MB
and a third of one core (Internet Archive), 100 MB and half a core (PeerTube);
an idle page about 48 MB and 2%.

YouTube's watch page (commit 914c94b, same TV): MediaSource plays VP9 480p on
the hardware decoder (Opus decoded to PCM) with YouTube's own player and
quality changes. The page is the problem: each rebuild of its styles takes 3
to 6 s on the TV, which holds up its scripts, so playback buffered once, 4 s
in, and the page's clock and the text below the player lag behind. Time to
first picture about 25 s; while playing about 1.1 cores (mostly rebuilds) and
270 to 330 MB.

Commit 149c57f on the TV: full builds 0.35 to 4.7 s (were 3.3 to 6.3 s),
partial updates 5 to 19 ms, but the page was still loading after 75 s and kept
building whole, each time parsing all its CSS again (2.5 to 3 s) because it
had added a `<style>`. Commit 0e20db4 parses each sheet once: full builds
about 0.9 s on the TV, but one still ran every 1.2 s while playing, because
YouTube adds and removes children of `<body>` and that built all of it. Now
only the children that came or went are built.

Commit 0aa3b1e on the TV (75 s): while the page loads (to about 60 s) a few
full builds of 0.9 to 1.2 s remain (large changes, stylesheets arriving);
after that the page is updated in part (50 to 120 ms, plus 150 to 200 ms of
layout) and the app uses about 0.2 of a core while the video plays (was 1.1
to 1.2), 325 MB.

On a PC: the selector index sends YouTube's
6,300 selectors that have no class or tag in their last compound to buckets by
id and attribute, so styling an element tests 130 selectors instead of 6,300.
Full builds of the watch page take 0.1 to 0.5 s on a PC (were 0.7 to 2 s),
small changes are applied in 2 to 7 ms, a new `<style>` is parsed in about
13 ms (the whole set took 290 ms), and once the page has loaded nothing is built
again while the video plays.

## Licences

The engine and layout libraries (`src/`, `include/`): MIT. QuickJS-ng: MIT.
lexbor: Apache-2.0. litehtml: BSD-3-Clause. nanosvg: zlib (altered: see
`patches/nanosvg`). libcurl (headers; the library is the
system's): curl licence. `webview/`, `viewer/` and `examples/` link the native
app kit and are GPL-3.0-or-later, as is any app using `lwv::WebView`; FFmpeg (in the kit and in `liblwv-softdec.so`) is LGPL-2.1+
as built.

## WebSocket and crypto.subtle

`src/websocket.cpp` speaks RFC 6455 itself over a connection libcurl makes (`Connection` in `src/net.cpp`:
`CURLOPT_CONNECT_ONLY`, then `curl_easy_send`/`recv`), because the TVs' libcurls predate its own WebSocket API.
Each socket has a thread; its events go through `enqueue` like a request's answer. Cookies, the resolver and
`on_request` (kind `socket`) apply. A one-shot load waits for a socket that is connecting, and for one that is
open as it does for a page with only intervals. `tests/websocket_server.py` is the other end in the tests.

`src/crypto.cpp` has its own hashes and ciphers, so nothing depends on which OpenSSL a TV has. They are written
for speed and not against timing attacks from the same device. `crypto.html`'s answers come from Node.

A rejected promise is reported after the waiting jobs have run, if nothing handles it by then.

**What a change costs.** Moving the focus is not a change of content: `:focus` styles are matched again (only
selectors that test such a state) and the page is laid out only if one of them moves something. What the user or the
app asks for (`Engine::post`) shows at once; only a page's own changes wait three times what the last update took.
Other classes, inline styles and other values of attributes only selectors read (`hidden`, `aria-*`, `data-*`, a page's
own) go through litehtml's `change_attributes`: the rules that test them are matched before and after, and the elements
that differ are styled again in place. Elements whose `::before` or `::after` differ, and those a `:first-child` or `+`
reaches when children come or go, are built again (with what is in them), not the page. Fonts that arrive only have the
elements take their font again. `random-changes.html` compares all this with whole builds (`LWV_FULL_BUILDS=1`).

What makes a whole build fast: litehtml's pointers are counted without atomics (`pointers.h`; a document must stay on one
thread), and a selector that needs a class, id or tag no ancestor has is skipped by counters (`ancestor_filter`). On a PC,
whole builds went from about 2100 to 125 ms on a GitHub page and from 820 to 360 ms on Wikipedia's "Television".

A block that flows among floats keeps its layout too (`formatting_context::watch`): it is remembered from where down it
looked for floats and which reached there, and holds while they are in the same places from it. The passes over all boxes
after a layout (positioned ones, bounds, translations, quotes, what scrolls) leave out blocks that are settled: nothing
in them was laid out again, and nothing in them is for that pass (`render_item::m_settled`, `m_holds`). A box moved or
hidden any other way has to call `unsettle()`. One change in Wikipedia's "Television": 35-50 -> 4 ms on a PC, for 9 MB
more. `random-floats.html` is the check for this; it and `random-boxes.html` also compare what is on top at points of the
page, and what there is to scroll. Known: `overflow: auto` put on `<body>` can give another `scrollWidth` than a whole build.

**Pages made for TVs.** `WebViewConfig::user_agent_for` names another user agent for some main documents (and what they
load); `WebView::set_page_keys` gives such a page the remote's keys as they are, since it moves its own focus.

**Answers as they come.** `fetch()`, `XMLHttpRequest` and `EventSource` ask through `native.stream`
(`Browser::Impl::start_stream`): the network's thread adds what comes to a `Frame::Stream`, and a task gives it to the
script, at once when all of it is there. Aborting, or leaving the page, ends the transfer. There is no limit on how long
one takes in a WebView (`lwv` keeps its 20 s); one that lasts gets a worker more, so that others go on.

**Pictures.** A picture's size is read from its file's header, so the page is laid out for it once; it is decoded when a
recording draws it, to the size it is shown at (halved as often as that allows), and let go when it is far away and
24 MB of such are kept (`Page::Impl::pixels`, `let_go`). Its file stays, and it is decoded again when it comes near.
The WebView has the allocator give blocks of 1 MB and more back to the system.

**Only what is near the screen is drawn.** The display list holds three screens above and below the scroll position
(`Page::Impl::window_top`, `kAround`); litehtml skips what lies outside. When less than one and a half are left,
`Page::nears_edge()` says so and `update()` records the same page again further on, with no layout and no new focus
list. Boxes that move with the screen (fixed, sticky) are not where they are laid out, so inside them the window is
the whole document. Frames that were skipped are laid out all the same (`View::ensure_children`): their scripts measure.
