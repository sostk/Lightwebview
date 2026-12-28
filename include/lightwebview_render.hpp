// SPDX-License-Identifier: MIT
// Drawing a page: layout with litehtml, built from the engine's DOM (lexbor stays the only copy of the
// page). The result is a display list in CSS pixels that any 2D renderer can draw. Fonts and image
// decoding come from the app, so the text is measured with the fonts it is drawn with.
//
// Threads: Page lives on the engine thread (the one that runs Browser::run_for); display_list() and the
// scroll position may be read and set from any thread (the UI thread draws while scripts run).
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "lightwebview.hpp"

namespace lwv::render {

struct Color {
    uint8_t r = 0, g = 0, b = 0, a = 255;
};

struct Box {
    float x = 0, y = 0, w = 0, h = 0;
};

// A decoded image: width*height*4 bytes of RGBA, straight alpha.
struct Image {
    int width = 0, height = 0;
    std::vector<uint8_t> rgba;
    float density = 1;  // pixels per CSS pixel (SVG documents are drawn at more than their CSS size)
    bool shape_only = false;  // an SVG document with a viewBox and no size: as wide as there is room
};

struct FontInfo {
    float ascent = 0, descent = 0, height = 0, x_height = 0;
    float em_ascent = 0;  // how much of the size is above the baseline, for a canvas's textBaseline (0: about 3/4)
};

// Provided by the app; called on the engine thread.
class Fonts {
 public:
    virtual ~Fonts() = default;
    // A font for a CSS font-family list, a size in CSS pixels, a weight (100-900) and style. Returns a
    // handle > 0 that Op::font carries back to the app.
    virtual int open(const std::string &families, float size, int weight, bool italic, FontInfo *info) = 0;
    virtual float width(int font, std::string_view utf8) = 0;
    // For the pages' own fonts (@font-face). Without these, pages have the app's fonts only.
    // Whether the app has a family itself (a name from family_names()): the generic ones and what it maps to them.
    virtual bool has(const std::string &family) { return !family.empty(); }
    // Takes a TrueType font, made by the engine and safe to read; its number, or 0 if it does not take fonts.
    virtual int add(std::shared_ptr<const std::vector<uint8_t>>) { return 0; }
    // As open(), for a font added.
    virtual int open_added(int /*face*/, float /*size*/, FontInfo *) { return 0; }
    virtual bool covers(int /*font*/, char32_t) { return true; }
    // For <canvas>: each character's place along the text, as width() has it, and its picture at `scale` times
    // the font's size (alpha, w * h; left and top: from its place on the baseline). Without this, canvases have
    // no text.
    using Letter = std::function<void(float pen, int w, int h, int left, int top, std::shared_ptr<const std::vector<uint8_t>> alpha)>;
    virtual void letters(int /*font*/, std::string_view /*utf8*/, float /*scale*/, const Letter &) {}
};
// The names in a font-family list, in lower case and without quotes.
std::vector<std::string> family_names(const std::string &list);

// Provided by the app; called on network worker threads (several at once).
class ImageDecoder {
 public:
    virtual ~ImageDecoder() = default;
    // Null if it cannot. Above 0, max_width and max_height are what it may be made smaller to fit in.
    virtual std::shared_ptr<const Image> decode(const std::string &bytes, int max_width, int max_height) = 0;
};

// The picture of a <canvas>, which changes while a display list shows it. Its version grows as it does.
class LiveImage {
 public:
    std::shared_ptr<const Image> get(uint64_t *version) const {  // any thread; null: nothing on it
        std::lock_guard<std::mutex> lock(mutex_);
        *version = version_;
        return image_;
    }
    void set(std::shared_ptr<const Image> image, uint64_t version) {
        std::lock_guard<std::mutex> lock(mutex_);
        image_ = std::move(image);
        version_ = version;
    }

 private:
    mutable std::mutex mutex_;
    std::shared_ptr<const Image> image_;
    uint64_t version_ = 0;
};

// CSS mix-blend-mode: how a drawing is mixed with what is under it.
enum class Blend : uint8_t {
    Normal, Multiply, Screen, Exclusion, PlusLighter, Overlay, Darken, Lighten, ColorDodge, ColorBurn, HardLight, SoftLight, Difference,
    Hue, Saturation, Color, Luminosity,
};

// CSS backdrop-filter.
struct Backdrop {
    float blur = 0;                                            // the Gaussian's standard deviation, in CSS pixels
    std::array<float, 12> colours{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};  // then each colour is its row times (r, g, b), plus the row's last
    bool colours_first = false;                                // before the blur
};

struct Op {
    enum class Kind : uint8_t {
        Fill,    // box, colour, radius
        Border,  // box outline: width, colour, radius (other borders are drawn as Fills)
        Text,    // text with font at box.x, baseline box.y; box.w is its advance
        Image,   // image scaled into box, its colours times `color`
        Backdrop,  // what is drawn already in box (radius: round) goes through `backdrop`, as much as `color`'s alpha says
        Video,   // the picture of media element `media` (MediaHost id) goes in box
    };
    Kind kind = Kind::Fill;
    Box box;
    Color color;
    float radius = 0;
    float width = 0;
    int font = 0;
    float spacing = 0;     // Text: added after each character (letter-spacing); box.w has it
    float scale = 1;       // Text: how much larger than its font it is drawn (a transform); spacing is before it
    std::string text;
    std::shared_ptr<const Image> image;
    std::shared_ptr<const LiveImage> live;  // Image: a <canvas>, in place of image
    std::shared_ptr<const Backdrop> backdrop;
    Box uv{0, 0, 1, 1};    // the part of the image shown, in fractions of it
    Blend blend = Blend::Normal;  // Fill (square) and Image
    int media = 0;
    bool clipped = false;  // draw only inside clip
    Box clip;
    bool fixed = false;    // position: fixed: box and clip are in the viewport, the scroll does not move them
    int stick = -1;        // position: sticky: the sticky box (DisplayList::sticks) it is in and moves with
};

// A position: sticky box, where it is in the flow, in document coordinates. As the page scrolls it is moved
// to stay inside the viewport's edges (the CSS insets; no value: that side does not hold it), in its limit.
struct Sticky {
    Box box, limit;
    std::optional<float> top, right, bottom, left;
    int parent = -1;  // the sticky box it is in, earlier in the list
};
struct Shift {
    float x = 0, y = 0;
};
// How far each is moved when the viewport (w x h) is scrolled to x, y, with its parent's shift.
std::vector<Shift> sticky_shifts(const std::vector<Sticky> &sticks, const Box &viewport);

// Everything in document coordinates (CSS pixels); the app offsets it by the scroll position, except ops
// that are `fixed`.
struct DisplayList {
    std::vector<Op> ops;
    std::vector<Sticky> sticks;
    float width = 0, height = 0;  // of the document
    Color background{255, 255, 255, 255};
    std::string title;
    uint64_t version = 0;
};

// What the remote can focus in the main document (links, buttons, form controls, tabindex), in document
// order and document coordinates, and the focused one (0: none). id names the element to Page::focus().
struct FocusList {
    struct Item {
        Box box;
        uintptr_t id = 0;
        bool text = false;  // typed into (text inputs, textareas)
        bool fixed = false; // box is in the viewport: it stays where it is when the page scrolls
        int stick = -1;     // as Op::stick, in the list's sticks
        int scroller = -1;  // the innermost element that scrolls it, in the list's scrollers
        bool scrolls = false;  // it is that scroller itself, with nothing in it to focus
    };
    // An element that scrolls what is in it (overflow: auto or scroll, with more than fits).
    struct Scroller {
        Box box;            // what shows of it, as Item::box
        uintptr_t id = 0;
        float left = 0, top = 0, min_left = 0, max_left = 0, max_top = 0;  // where it is scrolled to, and how far it goes
        int parent = -1;    // the one it is in, earlier in the list
        bool fixed = false;
        int stick = -1;
    };
    std::vector<Item> items;
    std::vector<Scroller> scrollers;
    std::vector<Sticky> sticks;
    uintptr_t focused = 0;
    bool suggests = false;  // the focused field has a list of suggestions open (Page::suggestion_key)
    // Bumped when the page moved the focus itself (a click, focus(), a new document), not Page::focus().
    uint64_t page_moves = 0;
};

class Page {
 public:
    Page(Browser &browser, Fonts &fonts, ImageDecoder &images);
    ~Page();
    Page(const Page &) = delete;
    Page &operator=(const Page &) = delete;

    // Engine thread: lays the page out again if its DOM, styles or images changed since the last call.
    // True when a new display list was made.
    // The list holds what is within some screens of the scroll position: call this too when nears_edge().
    bool update();
    // Engine thread: the page was scrolled so far that update() should record what comes next. Quick.
    bool nears_edge() const;
    std::shared_ptr<const DisplayList> display_list() const;
    // Engine thread: the canvases shown get what scripts drew on them since. True when one changed: the same
    // display list is to be drawn again. Quick when nothing did, so it may be called more often than update().
    bool update_canvases();

    // Engine thread: work done by update() since the Page was made (for profiling).
    struct Stats {
        uint64_t updates = 0;   // display lists made
        uint64_t builds = 0;    // style trees built again because the DOM changed
        uint64_t layouts = 0;   // layouts (including those of child frames)
        double build_ms = 0, layout_ms = 0, record_ms = 0;
        uint64_t updates_partial = 0;  // DOM changes applied to the parts they touched, not built again
        double partial_ms = 0;
        // Why the style tree was built whole after a DOM change: stylesheets changed; the change covered
        // too much of the page; a :has() or a sibling selector (:first-child, +) matched differently after it;
        // a change not followed node by node (document.write,
        // adopted sheets, too many changes); the root or something else.
        uint64_t full_for_styles = 0, full_for_size = 0, full_for_has = 0, full_for_siblings = 0, full_for_all = 0,
                 full_for_other = 0;
        std::string last_size;  // the last change too big to apply in part: what it was and where (diagnostics)
    };
    Stats stats() const;

    // Engine thread: the viewport's new size in CSS pixels (the view showing the page was resized): the
    // page is laid out again at that width and gets a resize event.
    void set_viewport(int width, int height);

    // The main document's scroll position in CSS pixels (clamped to the document).
    void scroll_to(float x, float y);
    void scroll_by(float dx, float dy);
    float scroll_x() const;
    float scroll_y() const;
    // Engine thread: scrolls the element (a Scroller's id) in a FocusList by dx, dy.
    void scroll_element(uintptr_t id, float dx, float dy);
    // Engine thread: scrolls what a FocusList item is in, elements and the page, until it shows with a margin.
    void reveal(uintptr_t id, float margin);
    // Engine thread: the wheel turned at a viewport point: a wheel event, which the page may keep, then the
    // innermost element there that scrolls that way moves, else the page.
    void wheel(float x, float y, float dx, float dy);
    // Any thread: whether wheel() must be asked: scripts listen for the wheel, or elements scroll. If not,
    // scroll_by() does the same without waiting for the page's scripts.
    bool wheel_is_ours() const;

    // Engine thread: a click at viewport CSS pixels, as a pointer would make it (mousedown, mouseup,
    // click, then the default action: links navigate, buttons submit, checkboxes toggle).
    void click(float x, float y);
    // Engine thread: the same in its parts, for a host with a pointer: it moves (pointermove, mousemove,
    // over and out), presses and releases (a click when both were on the same element).
    void pointer_move(float x, float y);
    void pointer_down(float x, float y);
    void pointer_up(float x, float y);
    // Engine thread: the element under a point, for a hover cursor: "link", "text" or "".
    std::string hit_kind(float x, float y);

    // Engine thread: makes the FocusList again if the page changed, at most every interval_ms (finding
    // every focusable's box takes a while on large pages). Any thread: the last one made.
    bool update_focus_list(int interval_ms = 150);  // true when a new list was made
    std::shared_ptr<const FocusList> focus_list() const;

    // Engine thread: remote focus. Focuses a FocusList item by id (0: none; focus, blur events);
    // activates the focused element as a click at its centre would (true when it is typed into);
    // types text into the focused text control or presses an editing key there ("Backspace", "Delete",
    // "ArrowLeft", "ArrowRight", "Home", "End", "Enter", "Clear"), with the key and input events.
    void focus(uintptr_t id);
    bool activate();
    bool focused_is_text();
    void type_text(const std::string &utf8);
    // Up, Down, OK and Back ("ArrowUp", "ArrowDown", "Enter", "Escape") in a field with a list of suggestions
    // open: true when the page moved in it, chose from it or closed it, and the key means nothing else.
    bool suggestion_key(const std::string &key);
    bool focused_takes_lines();      // Enter is a new line in it
    void make_room_for_keyboard();   // scrolls the focused field to the upper part of the viewport, if it is lower
    void edit_key(const std::string &key);
    // A remote's key given to the page as it is, for one made for TVs ("ArrowUp", "Enter", "GoBack").
    enum class Press { Down, Held, Up };
    void press_key(const std::string &key, Press press);

    // The open list of a <select>, drawn over the page (the list's ops are `fixed`). It opens on a click or
    // activate(); while it is open, clicks go to it. list_open(): any thread; the rest: engine thread.
    bool list_open() const;
    void list_move(int rows);  // the highlight, past what is disabled
    void list_choose();        // the highlighted option; the list closes unless several may be chosen
    void list_close();

    struct Impl;

 private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace lwv::render
