// SPDX-License-Identifier: MIT
// lwv::render::Page: each frame's DOM (lexbor) is turned into a litehtml element tree, laid out, and
// drawn into a display list. litehtml calls back into View (its document_container) for fonts, images,
// style sheets and every drawing primitive.
//
// The tree is built again from the DOM whenever the frame's DOM changed (Frame::dom_version); images
// and style sheets that arrive later only lay the page out again (or rebuild it, for style sheets).
// <video> and <iframe> become litehtml image boxes with a private src ("lwv-media:<id>",
// "lwv-frame:<n>"), so litehtml sizes and places them as replaced elements; drawing such an "image"
// emits a Video op, or the child frame's own drawing clipped to the box.
#include "lightwebview_render.hpp"
#include "render/faces.hpp"
#include "render/motion.hpp"
#include "render/effects.hpp"
#include "render/svg.hpp"
#include "render/webfont.hpp"

#include <optional>

#include <chrono>
#include <litehtml.h>
#include <litehtml/css_parser.h>
#include <litehtml/el_image.h>
#include <litehtml/el_space.h>
#include <litehtml/el_text.h>
#include <litehtml/render_item.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <functional>
#include <set>
#include <cctype>
#include <unordered_map>
#include <unordered_set>

#include "impl.hpp"

namespace lwv::render {

namespace {

// LWV_FULL_BUILDS=1: build the whole tree on every change (to compare with partial updates).
bool full_builds() {
    static const bool on = [] {
        const char *v = std::getenv("LWV_FULL_BUILDS");
        return v != nullptr && *v != '\0' && *v != '0';
    }();
    return on;
}

constexpr float kDefaultReplacedW = 300, kDefaultReplacedH = 150;
constexpr float kSvgDensity = 2;      // SVG pixels per CSS pixel
constexpr size_t kMaxSvgs = 4096;     // distinct inline <svg> markups a page keeps

// Extra rules on top of litehtml's master style sheet: what browsers show for elements it does not know.
// What litehtml's own default styles lack. They come before the page's, which may change them.
const char *const kAgentCss = R"css(
video, iframe, frame, embed, object { display: inline-block; }
iframe { border: 2px inset #eee; }
audio:not([controls]), noscript, template { display: none; }
slot { display: contents; }
a:link { color: #0000ee; }
[hidden] { display: none; }
dialog { position: absolute; left: 0; right: 0; width: fit-content; height: fit-content; margin: auto; padding: 1em; border: 3px solid #000; background: #fff; color: #000; }
dialog:not([open]) { display: none; }
[popover] { position: fixed; left: 0; top: 0; right: 0; bottom: 0; width: fit-content; height: fit-content; margin: auto; padding: 0.25em; border: 3px solid #000; background: #fff; color: #000; overflow: auto; }
[popover]:not([lwv-layer]) { display: none; }
[lwv-layer] { z-index: 2147483520; }
dialog[lwv-layer="modal"] { position: fixed; top: 0; bottom: 0; max-width: calc(100% - 38px); max-height: calc(100% - 38px); overflow: auto; }
lwv-backdrop { display: block; position: fixed; left: 0; top: 0; right: 0; bottom: 0; z-index: 2147483392; background: rgba(0, 0, 0, 0.1); }
audio[controls] { display: inline-block; width: 300px; height: 54px; background: #f1f3f4; border-radius: 27px; }
:focus-visible { outline: none; }
details, summary, main, search, hgroup { display: block; }
pre, code, kbd, samp, tt { font-size: 0.8125em; }
pre code, pre kbd, pre samp, pre tt { font-size: 1em; }
ol[lwv-type="a"] { list-style-type: lower-alpha; }
ol[lwv-type="A_"] { list-style-type: upper-alpha; }
ol[lwv-type="i"] { list-style-type: lower-roman; }
ol[lwv-type="I_"] { list-style-type: upper-roman; }
)css";

Color color_of(const litehtml::web_color &c, float opacity) {
    return Color{c.red, c.green, c.blue, static_cast<uint8_t>(std::lround(c.alpha * opacity))};
}

// A list item's number as its list-style-type writes it (decimal for the scripts not known here).
std::string list_number(litehtml::list_style_type type, int n) {
    using namespace litehtml;
    const bool upper = type == list_style_type_upper_alpha || type == list_style_type_upper_latin || type == list_style_type_upper_roman;
    std::string out;
    switch (type) {
        case list_style_type_lower_alpha:
        case list_style_type_lower_latin:
        case list_style_type_upper_alpha:
        case list_style_type_upper_latin:
            for (int k = n; k > 0; k = (k - 1) / 26) out.insert(out.begin(), static_cast<char>((upper ? 'A' : 'a') + (k - 1) % 26));
            break;
        case list_style_type_lower_roman:
        case list_style_type_upper_roman: {
            static const std::pair<int, const char *> kRoman[] = {{1000, "m"}, {900, "cm"}, {500, "d"}, {400, "cd"}, {100, "c"}, {90, "xc"}, {50, "l"},
                                                                  {40, "xl"}, {10, "x"}, {9, "ix"}, {5, "v"}, {4, "iv"}, {1, "i"}};
            if (n > 0 && n < 4000)
                for (int k = n; const auto &[v, t] : kRoman)
                    for (; k >= v; k -= v) out += t;
            if (upper)
                for (char &c : out) c = static_cast<char>(c - 'a' + 'A');
            break;
        }
        case list_style_type_decimal_leading_zero: return (n >= 0 && n < 10 ? "0" : "") + std::to_string(n);
        default: break;
    }
    return out.empty() ? std::to_string(n) : out;
}

Box box_of(const litehtml::position &p) { return Box{p.x, p.y, p.width, p.height}; }

bool intersect(Box &a, const Box &b) {
    const float x0 = std::max(a.x, b.x), y0 = std::max(a.y, b.y);
    const float x1 = std::min(a.x + a.w, b.x + b.w), y1 = std::min(a.y + a.h, b.y + b.h);
    a = Box{x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)};
    return a.w > 0 && a.h > 0;
}

}  // namespace

std::vector<Shift> sticky_shifts(const std::vector<Sticky> &sticks, const Box &view) {
    std::vector<Shift> out;
    out.reserve(sticks.size());
    // Along one axis: past its inset at the start, back to its inset at the end, but never out of the limit.
    auto along = [](float at, float size, float from, float room, std::optional<float> start, std::optional<float> end, float view, float span) {
        float d = 0;
        if (end) d = std::min(d, std::max(view + span - *end - (at + size), std::min(0.0f, from - at)));
        if (start) d = std::max(d, std::min(view + *start - at, std::max(0.0f, from + room - (at + size))));
        return d;
    };
    for (const Sticky &s : sticks) {
        const Shift up = s.parent >= 0 && s.parent < static_cast<int>(out.size()) ? out[s.parent] : Shift{};
        out.push_back({up.x + along(s.box.x + up.x, s.box.w, s.limit.x + up.x, s.limit.w, s.left, s.right, view.x, view.w),
                       up.y + along(s.box.y + up.y, s.box.h, s.limit.y + up.y, s.limit.h, s.top, s.bottom, view.y, view.h)});
    }
    return out;
}

// What something drawn does not scroll with the page for: it is fixed, or in a sticky box (an index).
struct Anchor {
    bool fixed = false;
    int stick = -1;
};

class View;

static size_t letters_in(std::string_view s) { return static_cast<size_t>(std::count_if(s.begin(), s.end(), [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; })); }

struct Page::Impl {
    Impl(Browser &br, Fonts &f, ImageDecoder &d) : browser(br), b(br.impl()), fonts(f), decoder(d) {}

    Browser &browser;
    Browser::Impl &b;
    Page *page = nullptr;
    void pointer(const char *what, float x, float y);
    void tell_laid_out();
    Frame *pointer_frame = nullptr;  // the one whose document the pointer was last in
    bool list_took_press = false;
    std::shared_ptr<std::atomic<bool>> telling = std::make_shared<std::atomic<bool>>(false);  // laid_out is on its way
    float told_x = 0, told_y = 0;
    Fonts &fonts;
    ImageDecoder &decoder;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);

    mutable std::mutex list_mutex;
    std::shared_ptr<const DisplayList> list = std::make_shared<DisplayList>();
    std::atomic<float> sx{0}, sy{0};
    std::atomic<float> doc_height{0}, doc_width{0};
    Page::Stats stats;
    std::vector<std::shared_ptr<Svg>> svgs;  // inline <svg> markup parsed, by id - 1 (null: unreadable)
    std::map<std::tuple<size_t, long, long>, std::shared_ptr<Svg>> svgs_in_boxes;  // those without a viewBox, by the size they are shown at
    std::unordered_map<std::string, litehtml::uint_ptr> svg_ids;
    static std::shared_ptr<const Image> decode(ImageDecoder &decoder, const std::string &bytes);  // any thread

    uint64_t seen_dom = ~0ull, seen_epoch = ~0ull, seen_focus = 0;
    bool relayout = false;  // an image arrived
    bool rerecord = false;  // an element was scrolled: drawn again as it is laid out
    std::vector<std::pair<Frame *, lxb_dom_node_t *>> scrolled;  // those whose scroll events are due
    bool scroll_element(Frame *f, lxb_dom_node_t *node, float left, float top);
    void reveal(Frame *f, lxb_dom_node_t *node, Browser::Impl::Align block, Browser::Impl::Align line, float margin);
    std::atomic<bool> has_scrollers{false};  // in the last focus list
    uint64_t version = 0;
    std::map<Frame *, std::unique_ptr<View>> views;

    // Images (and media and frame boxes), by litehtml image id = index + 1.
    struct ImageEntry {
        enum class Kind { Url, Media, Frame, Canvas } kind = Kind::Url;
        std::string url;
        lxb_dom_node_t *canvas = nullptr;
        float width = 0, height = 0;  // a canvas's own size
        bool loading = false;
        // A picture's file, and its size, which is known without decoding it. It is decoded when it is drawn near the
        // screen, no larger than it is shown needs, and let go when it is far away (pixels(), let_go()).
        std::shared_ptr<const std::string> bytes;
        float natural_width = 0, natural_height = 0;  // CSS pixels; 0: not here (yet)
        std::shared_ptr<const Image> image;
        float density = 1;       // the file's pixels for one of CSS (srcset)
        float decoded = 0;       // image's part of the file's size: 1, 1/2, 1/4, ...
        bool decoding = false;
        std::shared_ptr<const std::string> drawing;  // an SVG document, drawn again when it is shown larger than it was drawn for
        float drawn = 0;         // pixels for one of CSS that was asked for
        uint64_t used = 0;       // the last recording that drew it
        bool shape_only = false;
        int media = 0;
        Frame *frame = nullptr;
    };
    std::vector<ImageEntry> images;
    uint64_t recording = 0;  // counts them
    std::shared_ptr<const Image> pixels(size_t index, float w, float h);
    void picture_came(size_t index, std::shared_ptr<const std::string> bytes);
    void decode_picture(size_t index, float part);
    void draw_larger(size_t index, float pixels);
    void let_go();
    std::map<std::string, size_t> image_index;
    // What <canvas> elements show.
    struct Shown {
        std::shared_ptr<LiveImage> live;
        std::weak_ptr<const canvas::Canvas> of;
        uint64_t version = 0;
    };
    std::map<std::pair<Frame *, lxb_dom_node_t *>, Shown> canvases;
    std::shared_ptr<const LiveImage> show_canvas(Frame *f, lxb_dom_node_t *node);
    bool refresh(Shown &s, const std::shared_ptr<const canvas::Canvas> &c);
    // For drawing on them: images by address, the last used last.
    std::vector<std::pair<std::string, std::shared_ptr<const canvas::Bitmap>>> canvas_images;
    std::shared_ptr<const canvas::Bitmap> canvas_image(const std::string &url);
    canvas::TextSource text_source(Frame *f) {
        return [this, f](const canvas::Font &font, const std::string &text, float scale, std::vector<canvas::Glyph> *glyphs) { return canvas_text(f, font, text, scale, glyphs); };
    }
    canvas::TextSize canvas_text(Frame *f, const canvas::Font &font, const std::string &text, float scale, std::vector<canvas::Glyph> *glyphs);
    // Mask images coloured for a masked fill (an icon: a box of colour cut out by mask-image), by the
    // mask image and the colour; the source is kept so its address is not reused.
    struct Tinted {
        std::shared_ptr<const Image> source, image;
    };
    std::map<std::pair<const Image *, uint32_t>, Tinted> tinted;
    // Pictures through a filter or cut by round corners, by the picture and all that was done to it.
    std::map<std::pair<const Image *, std::string>, Tinted> changed;
    size_t changed_bytes = 0;
    std::set<std::shared_ptr<const Image>> masks_kept;       // whose addresses are in the names of changed ones
    std::shared_ptr<const Image> plain = std::make_shared<Image>();  // the source of what is made of a colour
    template <class Make>
    std::shared_ptr<const Image> change(const std::shared_ptr<const Image> &source, const std::string &how, Make make) {
        const std::pair<const Image *, std::string> key{source.get(), how};
        if (const auto it = changed.find(key); it != changed.end()) return it->second.image;
        if (changed_bytes > (size_t{48} << 20) || changed.size() > 1000) {
            changed.clear();
            masks_kept.clear();
            changed_bytes = 0;
        }
        std::shared_ptr<const Image> image = make();
        if (image) changed_bytes += image->rgba.size();
        changed[key] = {source, image};
        return image;
    }
    std::map<std::string, std::shared_ptr<const Image>> gradients;  // pictures of gradients, by all that makes them
    size_t turned_bytes = 0;
    struct Turned {
        std::vector<std::shared_ptr<const Image>> sources;  // whose addresses are in its name
        std::shared_ptr<const Image> image;
    };
    std::map<std::string, Turned> turned;  // pictures of what a transform turns, by all that makes them
    std::map<std::string, std::shared_ptr<const Image>> shadows;  // pictures of box shadows (their alpha), by shape
    // Style sheets by URL (empty while loading).
    std::map<std::string, std::string> css;
    std::set<std::string> css_loading, css_failed;
    void fetch_sheet(Frame *f, const std::string &full);
    // SVG files that a <use> takes something from; empty while loading, or when there is none.
    std::map<std::string, std::string> sprites;
    const std::string *sprite(Frame *f, const std::string &url);
    void fetch_sheets(Frame *f);
    // Those that came, on whatever thread, until the engine takes them.
    struct Sheets {
        std::mutex mutex;
        std::condition_variable came;
        std::map<std::string, std::pair<std::string, bool>> ready;  // the text, and whether it could be had
    };
    std::shared_ptr<Sheets> sheets = std::make_shared<Sheets>();
    void take_sheets();
    void begin_document();
    void wait_for_styles(Frame *f);
    std::chrono::steady_clock::time_point first_by{};  // a new document is drawn by then, whatever is missing

    // An element's font: the page's own faces that suit it, in order, then the app's font for the rest.
    struct FontPart {
        FaceRule rule;
        int weight = 400;
        bool slant = false, thicken = false;  // the family has no italic, no bold: made up
        int handle = 0;                       // 0: not there (yet)
        std::shared_ptr<const Ligatures> ligatures;  // of the file, once it is here
    };
    struct FontEntry {
        int handle;
        FontInfo info;
        float up = 0, down = 0;  // its ascent and descent, without the line gap
        float spacing = 0;       // letter-spacing
        int decoration;
        float size;
        std::vector<FontPart> parts;
        std::unordered_map<char32_t, int> choice{};  // which part draws a character; -1: the app's font
        Frame *frame = nullptr;
    };
    std::vector<FontEntry> font_entries;
    std::map<std::string, size_t> font_index;
    // The files of @font-face rules, by their sources. Loaded when a text needs them.
    struct WebFont {
        enum class State { None, Loading, Ready, Failed } state = State::None;
        size_t source = 0;  // the one in use, in the rule's list
        Frame *asked_by = nullptr;
        uint64_t asked_gen = 0;
        FontBytes file;     // unpacked; kept while other weights may be made of it
        FontTraits traits;
        // The app's, by weight and optical size (0: not variable) and slant; 0: being made, -1: cannot be.
        struct Face {
            int weight = 0, size = 0;
            bool slant = false;
            auto operator<=>(const Face &) const = default;
        };
        std::map<Face, int> faces;
        // Sizes near each other share a font.
        Face face(int weight, float size, bool slant) const {
            float at = 0;
            if (traits.size_high > traits.size_low) {
                at = std::clamp(size, traits.size_low, traits.size_high);
                at = at <= 40 ? std::round(at / 2) * 2 : std::exp2(std::round(std::log2(at) * 5) / 5);
                at = std::clamp(at, traits.size_low, traits.size_high);
            }
            return {traits.weight ? weight : 0, static_cast<int>(std::lround(at)), slant};
        }
    };
    std::map<std::string, WebFont> web_fonts;
    uint64_t fonts_version = 0;  // of what is loaded
    int fonts_pending = 0;
    bool fonts_arrived = false;
    std::chrono::steady_clock::time_point fonts_arrived_at{};
    void load_font(Frame *f, const FontPart &p);
    void make_face(const std::string &key, WebFont::Face face);
    void font_arrived();
    int open_part(FontPart &p, float size, FontInfo *info);
    int part_for(FontEntry &e, char32_t c);
    template <class Fn>
    void each_run(FontEntry &e, std::string_view text, Fn fn);  // fn(part or -1, piece of the text)
    float text_width(FontEntry &e, std::string_view text);
    // Style sheets' @font-face rules, by the sheet's URL (or, in the page, its text)
    std::map<std::string, std::shared_ptr<const SheetScan>> scans;
    // The media controls' font and icons (play, pause; light and dark), made when first drawn
    int controls_font = 0;
    FontInfo controls_info;
    std::shared_ptr<const Image> controls_icons[4];

    View *view(Frame *f);
    size_t image_id(Frame *f, const std::string &src, const std::string &base);
    void publish(DisplayList dl);
    void collect_focusables(View *v, FocusList &list);
    // A frame's focusables, offset by where its document starts in the main one and kept to `clip`
    void collect_in(Frame *f, View *v, double ox, double oy, const double clip[4], FocusList &list, int depth, Anchor in, int outer);
    // The last list's focusables, each with its frame and that frame's document (and generation) then
    struct FocusNode {
        Frame *frame;
        lxb_dom_node_t *node;  // null once it is freed
        lxb_html_document_t *doc;
        uint64_t gen;
    };
    std::vector<FocusNode> focus_nodes;
    std::unordered_multimap<lxb_dom_node_t *, size_t> focus_at;  // where in focus_nodes
    const FocusNode *focus_entry(uintptr_t id) const;  // of the last list, still in its document, or null
    bool live(const Frame *f) const;
    Frame *focus_frame = nullptr;  // the frame the remote's focus is in (null: the main one)
    Frame *active_frame() const;   // focus_frame while it lives, else the main frame
    std::shared_ptr<const FocusList> focus_list = std::make_shared<FocusList>();  // under list_mutex
    bool focus_dirty = false;
    std::chrono::steady_clock::time_point focus_made{};
    lxb_dom_node_t *focus_seen = nullptr, *focus_asked = nullptr;  // focused at the last list; by Page::focus
    uint64_t page_moves = 0;
    void call(const char *hook, JSValue arg, Frame *f = nullptr);  // hooks.<hook>(arg) of f (the main frame)

    // Small pictures of controls, by their colour: the arrow of a <select>, the mark of what is chosen.
    std::map<std::pair<const char *, uint32_t>, std::shared_ptr<const Image>> control_icons;
    std::shared_ptr<const Image> control_icon(const char *path, Color c) {
        auto &icon = control_icons[{path, static_cast<uint32_t>(c.r << 16 | c.g << 8 | c.b)}];
        if (!icon) {
            char ink[8];
            std::snprintf(ink, sizeof ink, "#%02x%02x%02x", c.r, c.g, c.b);
            if (auto pic = Svg::parse(std::string("<svg xmlns='http://www.w3.org/2000/svg' width='24' height='24' viewBox='0 0 24 24'><path d='") +
                                      path + "' fill='" + ink + "'/></svg>"))
                icon = pic->raster(48, 48, c, Svg::Fill::Keep, {}, kSvgDensity);
        }
        return icon;
    }
    std::shared_ptr<const Image> arrow(Color c) {
        static const char kPath[] = "M2 7h20L12 18z";
        return control_icon(kPath, c);
    }
    std::shared_ptr<const Image> tick(Color c) {
        static const char kPath[] = "M9.2 16.6 4.9 12.3 3.5 13.7l5.7 5.7L21 7.6l-1.4-1.4z";
        return control_icon(kPath, c);
    }

    // position: sticky boxes of the last recording
    std::vector<Sticky> sticks;
    Shift shift_now(int stick) const {
        if (stick < 0 || stick >= static_cast<int>(sticks.size())) return {};
        return sticky_shifts(sticks, Box{sx.load(), sy.load(), static_cast<float>(b.opt.viewport_width), static_cast<float>(b.opt.viewport_height)})[stick];
    }

    // The open list of a <select>
    struct List {
        Frame *frame;
        uint64_t gen;
        lxb_dom_node_t *node;  // to look its box up by, not to follow: the page may have freed it
        bool multiple;
        std::vector<Browser::Impl::ListRow> rows;
        int at = -1;   // the highlighted row
        int top = 0;   // the first row shown
        int shown = 0;
        Box box{};     // in the viewport, as last drawn
    };
    std::optional<List> open_list;
    std::atomic<bool> list_is_open{false};
    // What is wrong with a control of a form that was to be sent, said beside it: until something is done, or a while.
    struct Message {
        Frame *frame;
        uint64_t gen;
        lxb_dom_node_t *node;
        std::string text;
        std::chrono::steady_clock::time_point until;
    };
    std::optional<Message> message;
    void draw_message(DisplayList &dl);
    void end_message() {
        if (message) message.reset(), list_dirty = true;
    }
    bool list_dirty = false;
    // The part of the document in the display list, from top to bottom: some screens around what is seen.
    float window_top = 0, window_bottom = 0;
    static constexpr float kAround = 3, kSpare = 1.5f;  // screens recorded each way; fewer than kSpare left: again
    size_t page_ops = 0;  // of the last display list: those before the open list's
    int list_fonts[2] = {0, 0};  // regular, bold
    FontInfo list_font_info[2];
    // Before a script reads a box: the layout brought up to date with what it changed. A page that changes and
    // measures in turns would spend all its time here: past a share of the time it gets the last layout.
    // One that measures the same box (asked) again waits for it to change, as a menu that hides items until the
    // rest fits: it gets a new layout, up to kAsked in a turn, or it would go on to the end for nothing.
    void lay_out_for_script(Frame *f, lxb_dom_node_t *asked = nullptr);
    static constexpr int kAsked = 40;
    std::map<lxb_dom_node_t *, int> asked_boxes;  // in this turn, by the layouts they were given
    // (Menus hide items one by one until the rest fits, which on a big page is some fifteen layouts.)
    static constexpr double kScriptLayout = 1500;
    double script_layout_ms = kScriptLayout;  // that may still be spent
    std::chrono::steady_clock::time_point script_layout_at{};
    bool made_for_script = false;   // a display list update() has not told of yet
    bool in_script = false;
    bool viewport_box(Frame *f, lxb_dom_node_t *node, Box *out);
    void draw_list(DisplayList &dl);
    void close_list();
    void choose_row(int row);
};

namespace {
lxb_dom_node_t *flat_parent(lxb_dom_node_t *n);  // the parent in the tree the layout follows
}

// (z-index goes through a float in litehtml: 2147483520 is the highest it keeps, 2147483392 the next.)
// Selectors for what is above the page, as the ones it is built with here: a backdrop is an element after its own.
std::string own_css(std::string css) {
    auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_'; };
    auto each = [&](const char *what, auto by) {
        const size_t n = std::strlen(what);
        for (size_t at = 0; (at = css.find(what, at)) != std::string::npos;) {
            const std::string to = at + n < css.size() && word(css[at + n]) ? std::string(what) : by(at > 0 ? css[at - 1] : ' ');
            css.replace(at, n, to);
            at += to.size();
        }
    };
    each("::backdrop", [&](char before) { return word(before) || before == ')' || before == ']' ? "+lwv-backdrop" : "lwv-backdrop"; });
    each(":popover-open", [](char) { return "[lwv-layer]"; });
    each(":modal", [](char) { return "[lwv-layer=modal]"; });
    each(":defined", [](char) { return ":not(lwv-none)"; });
    // What crosses from one node tree to another: litehtml knows these by the attributes make_element() gives
    // (css_selector::set_tree in our patch).
    auto calls = [&](const char *what, auto by) {  // by(where it starts, its argument) -> { from where, the text for it }
        const size_t n = std::strlen(what);
        for (size_t at = 0; (at = css.find(what, at)) != std::string::npos;) {
            size_t end = at + n;
            for (int depth = 1; end < css.size() && depth > 0; ++end) depth += css[end] == '(' ? 1 : css[end] == ')' ? -1 : 0;
            const auto [from, to] = by(at, css.substr(at + n, end - 1 - at - n));
            css.replace(from, end - from, to);
            at = from + to.size();
        }
    };
    using Swap = std::pair<size_t, std::string>;
    calls(":host-context(", [](size_t at, const std::string &x) { return Swap{at, ":is(" + x + ",:is(" + x + ") *)[lwv-host]"}; });
    calls(":host(", [](size_t at, const std::string &x) { return Swap{at, ":is(" + x + ")[lwv-host]"}; });
    calls("::slotted(", [&css](size_t at, const std::string &x) {  // what is in a slot is its child here
        const char before = at > 0 ? css[at - 1] : ' ';
        const bool bare = std::isspace(static_cast<unsigned char>(before)) || std::strchr(",>+~{}(/", before) != nullptr;
        return Swap{at, std::string(bare ? "slot" : "") + ">:is(" + x + ")[lwv-slotted]"};
    });
    calls("::part(", [](size_t at, const std::string &x) {
        std::string out = " ";
        for (size_t i = 0; i < x.size();) {
            const size_t e = std::min(x.find_first_of(" \t\n", i), x.size());
            if (e > i) out += "[lwv-part~=\"" + x.substr(i, e - i) + "\"]";
            i = e + 1;
        }
        return Swap{at, out};
    });
    each(":host", [](char) { return "[lwv-host]"; });
    return css;
}

class View : public litehtml::document_container {
 public:
    View(Page::Impl &page, Frame *frame) : page_(page), frame_(frame) {}
    ~View() override { litehtml::css_cache_forget(this); }  // a later View may get this address

    Frame *frame() const { return frame_; }
    litehtml::shared_ptr<litehtml::document> doc() const { return doc_; }

    // Builds the tree again if the DOM changed and lays it out at `width`. True if anything was redone.
    bool ensure(float width, float viewport_height) {
        bool redo = false, looks = false;  // laid out again; only styled again
        if (frame_->doc == nullptr) {
            doc_.reset();
            return false;
        }
        if (!doc_ || built_version_ != frame_->dom_version || built_doc_ != frame_->doc || built_gen_ != frame_->generation) {
            const auto t0 = std::chrono::steady_clock::now();
            const bool whole = !doc_ || built_doc_ != frame_->doc || built_gen_ != frame_->generation || frame_->changes_all ||
                               full_builds();
            if (whole && doc_ && built_doc_ == frame_->doc && built_gen_ == frame_->generation) ++page_.stats.full_for_all;
            // The old focus goes first: its element may be built again, and :focus-within on those around it
            // would then stay.
            if (!whole && focus_node_ != frame_->focused && doc_->get_focused_element())
                doc_->set_focus(nullptr, true, [](const litehtml::position &) {});
            in_place_ = restyled_ = false;
            if (!whole && slide()) {
                in_place_ = restyled_ = true;
                ++page_.stats.updates_partial;
                page_.stats.partial_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            } else if (other_changes_ = true; whole || !update()) {
                in_place_ = false;
                build();
                ++page_.stats.builds;
                page_.stats.build_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            } else {
                ++page_.stats.updates_partial;
                page_.stats.partial_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            }
            // LWV_WAITS=1: what the changes were that took long (debugging).
            static const bool slow = std::getenv("LWV_WAITS") != nullptr;
            if (const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); slow && ms >= 60)
                std::fprintf(stderr, "a %s of %.0f ms for %zu %s\n", in_place_ ? "restyling" : whole ? "whole build" : "partial build", ms, frame_->changes.size(), changes_text().c_str());
            built_version_ = frame_->dom_version;
            frame_->changes.clear();
            frame_->changes_all = false;
            redo = !in_place_;
            looks = looks || restyled_;
            ++looks_version_;  // (an element's own style attribute may have changed and nothing drawn)
        }
        if (!doc_) return redo;
        if (redo || page_.relayout || width != width_ || viewport_height != vh_) {
            width_ = width;
            vh_ = viewport_height;
            if (page_.relayout) doc_->invalidate_layout_cache();
            const auto t0 = std::chrono::steady_clock::now();
            doc_->render(width);
            page_.stats.layout_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            ++page_.stats.layouts;
            ++looks_version_;
            redo = true;
        }
        if (match_containers()) redo = true;
        sync_focus();
        sync_pointer();
        if (move_all(page_.b.now_ms(), true)) redo = true;
        if (match_containers()) redo = true;
        if (redo || looks) restore_scrolls();
        return redo || looks;
    }

    // @container rules, after what may have been laid out otherwise.
    uint64_t matched_version_ = ~0ull;
    bool match_containers() {
        if (!doc_ || matched_version_ == looks_version_) return false;
        const bool changed = doc_->match_containers([](const litehtml::position &) {});
        if (changed) ++looks_version_, ++page_.stats.layouts;
        matched_version_ = looks_version_;
        return changed;
    }

    // --- what scripts move by and by ---
    // An inline style without its transform and opacity, and those two.
    struct Slide {
        std::string rest, transform, opacity;
        bool plain = true;  // false: something in it is not looked into here
    };
    static Slide slide_of(const std::string &style) {
        Slide s;
        for (size_t i = 0; i < style.size();) {
            size_t end = i;
            for (int depth = 0; end < style.size() && (depth > 0 || style[end] != ';'); ++end) {
                const char c = style[end];
                depth += c == '(' ? 1 : c == ')' ? -1 : 0;
                if (c == '"' || c == '\'' || c == '\\' || c == '/' || c == '!') s.plain = s.plain && c == '/' && depth > 0;
            }
            const std::string one = style.substr(i, end - i);
            i = end + 1;
            const size_t colon = one.find(':');
            if (colon == std::string::npos) continue;
            std::string name;
            for (char c : one.substr(0, colon))
                if (std::isspace(static_cast<unsigned char>(c)) == 0) name += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            size_t from = colon + 1, to = one.size();
            while (from < to && std::isspace(static_cast<unsigned char>(one[from])) != 0) ++from;
            while (to > from && std::isspace(static_cast<unsigned char>(one[to - 1])) != 0) --to;
            const std::string v = one.substr(from, to - from);
            if (name == "transform") s.transform = v;
            else if (name == "opacity") s.opacity = v;
            else if (name != "-webkit-transform" && name != "-moz-transform" && name != "-ms-transform" && name != "-o-transform") s.rest += name + ":" + v + ";";
            else if (style.find(" transform") == std::string::npos && style.find(";transform") == std::string::npos && style.rfind("transform", 0) != 0) s.plain = false;
        }
        return s;
    }
    static bool a_number(const std::string &s, float *v) {
        char *end = nullptr;
        *v = std::strtof(s.c_str(), &end);
        return !s.empty() && *end == '\0' && std::isfinite(*v);
    }
    struct Slid {
        double at = 0;     // when its style last changed by these alone
        std::string laid;  // the style it is laid out with; while it slides
        bool slides = false;
        uint64_t seen = 0;  // the document's version that was at
        bool goes_on = false;  // it had changed shortly before
    };
    std::map<lxb_dom_node_t *, Slid> slid_;
    bool other_changes_ = false;  // since the last recording there was more than what slid
    static constexpr double kRest = 250;  // ms: one that did not move for so long is at rest

    // Scripts that give an element another transform or opacity for each frame (sliders, marquees): from the second time on it
    // is only drawn elsewhere, as what an animation moves is, and laid out when it rests (rest). True: all that changed is that.
    bool slide() {
        const double now = static_cast<double>(page_.b.now_ms());
        struct One {
            lxb_dom_node_t *node;
            litehtml::html_tag *tag;
            std::string style;
            std::optional<float> opacity;
            std::optional<litehtml::length_vector> transform;
        };
        std::vector<One> all;
        const auto none = [&] {  // the usual way, for all: those that slide too, as others may be laid out by them
            for (auto &[node, s] : slid_) {
                if (!s.slides) continue;
                lay_down(node, s);
                auto &attrs = frame_->changes[node].attrs;
                if (std::find(attrs.begin(), attrs.end(), "style") == attrs.end()) attrs.push_back("style");
            }
            return false;
        };
        if (!doc_ || selector_attrs_.count("style") || frame_->changes.empty()) return none();
        bool ok = true;
        for (const auto &[node, change] : frame_->changes) {
            const auto it = el_of_.find(node);
            if (change.subtree || change.children || change.attrs.size() != 1 || change.attrs[0] != "style" || it == el_of_.end() || !is_connected(node)) {
                ok = false;
                continue;
            }
            auto *tag = dynamic_cast<litehtml::html_tag *>(it->second.get());
            const auto ri = it->second->get_render_item();
            const char *had = tag != nullptr ? tag->get_attr("style") : nullptr;
            if (had == nullptr || !ri || node->local_name == LXB_TAG_SVG) {
                ok = false;
                continue;
            }
            One one{node, tag, attr(node, "style"), {}, {}};
            const Slide was = slide_of(had), is = slide_of(one.style);
            const auto &css = tag->css();
            if (!was.plain || !is.plain || was.rest != is.rest || was.transform.empty() != is.transform.empty() || was.opacity.empty() != is.opacity.empty() || css.transition() != nullptr ||
                css.animation() != nullptr || moved_.count({node, 0}) != 0 || !ri->creates_stacking_context() || is.transform.find("var(") != std::string::npos) {
                ok = false;
                continue;
            }
            Slid &s = slid_[node];
            if (s.seen != frame_->dom_version) s.goes_on = now - s.at < kRest, s.at = now, s.seen = frame_->dom_version;
            if (!s.goes_on) {
                ok = false;
                continue;
            }
            const auto alike = [](const litehtml::length_vector &a, const litehtml::length_vector &b) {
                return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](const auto &x, const auto &y) { return x.val() == y.val() && x.units() == y.units(); });
            };
            if (is.transform != was.transform) {
                // (what it had was its inline style's, not that of a rule that is !important)
                one.transform = css.transform_steps(tag, is.transform);
                if (one.transform->empty() || css.shown_transform_own() != 0 || !alike(css.transform_steps(tag, was.transform), css.own_transform()) || !ri->has_transform()) ok = false;
            }
            if (is.opacity != was.opacity) {
                float a = 0, b = 0;
                if (!a_number(was.opacity, &a) || !a_number(is.opacity, &b) || a != css.own_opacity() || a >= 1 || b >= 1 || a < 0 || b < 0) ok = false;
                one.opacity = b;
            }
            all.push_back(std::move(one));
        }
        if (!ok) return none();
        for (One &one : all) {
            Slid &s = slid_[one.node];
            if (!s.slides) {
                s.slides = true;
                s.laid = one.tag->get_attr("style");
                again_all_ = true;  // (drawn apart from now on)
            }
            one.tag->set_attr("style", one.style.c_str());
            one.tag->css_now().slide(one.opacity, one.transform);
            const auto el = el_of_[one.node];
            if (in_sight(el)) again_.insert(el);
        }
        return true;
    }
    // One that slid gets the style back it is laid out with, and is styled as others are from there.
    void lay_down(lxb_dom_node_t *node, Slid &s) {
        s.slides = false;
        const auto it = el_of_.find(node);
        auto *tag = it != el_of_.end() ? dynamic_cast<litehtml::html_tag *>(it->second.get()) : nullptr;
        if (tag == nullptr || !tag->css().has_motion()) return;  // (its styles were computed since)
        tag->set_attr("style", s.laid.c_str());
        tag->css_now().slide_back();
    }
    // What has not moved for a while is laid out where it is: it changes once more.
    void rest(double now) {
        for (auto it = slid_.begin(); it != slid_.end();) {
            if (now - it->second.at < kRest) {
                ++it;
                continue;
            }
            const auto [node, s] = *it;
            it = slid_.erase(it);
            if (!s.slides || !el_of_.count(node)) continue;
            Slid laid = s;
            lay_down(node, laid);
            page_.b.attr_changed(frame_, node, "style");
        }
    }
    bool current() const { return doc_ && built_version_ == frame_->dom_version && built_doc_ == frame_->doc && built_gen_ == frame_->generation; }
    // Whether all that differs from the page as recorded is what slid.
    bool only_slid() {
        if (!doc_ || other_changes_ || built_doc_ != frame_->doc || built_gen_ != frame_->generation || frame_->changes_all || full_builds()) return false;
        if (built_version_ == frame_->dom_version) return true;
        if (!slide()) return false;
        built_version_ = frame_->dom_version;
        frame_->changes.clear();
        ++looks_version_;
        ++page_.stats.updates_partial;
        return true;
    }

    // --- animations and transitions ---
    // Which element: by the node, and whether it is its ::before or ::after (whose elements come and go with it).
    using MovedKey = std::pair<lxb_dom_node_t *, int>;
    struct Moving {
        std::string name;  // an animation's; of a script's: \x01 and its number
        std::string text;  // a script's keyframes
        std::shared_ptr<const Keyframes> frames;
        Timing timing;
        double began = 0, paused_at = 0;  // ms; paused: how far it was
        double iteration = -1;            // told to scripts; -1: not begun
        bool over = false;
    };
    struct Changing {  // a transition
        double began = 0;
        Timing timing;
        float opacity = 1;                 // from
        litehtml::length_vector transform;
        int look = -1;                     // another property: its number (css_properties::look_names)
        litehtml::css_properties::look from, to, back;  // back: what it would turn round to
        double share = 1;                  // how much of its time it takes: less if it turned round on its way
        bool jumps = false;                // shown at its end from the start; those who wait for that are told in time
        bool told = false;
    };
    struct Moved {
        litehtml::element::ptr el;
        std::vector<Moving> moving;
        std::map<std::string, Changing> changing;  // by property
        std::string others;                        // the other properties the animations give it now
        bool set = false;                          // its style has something of these
        void is(const litehtml::element::ptr &now) {  // (one built again has nothing of what it was given)
            if (now != el) el = now, set = false, others.clear();
        }
    };
    std::map<MovedKey, Moved> moved_;
    bool to_show() const { return scripted_seen_ != frame_->scripted_version; }  // a script's animation came, went or changed

    MovedKey moved_key(const litehtml::element::ptr &el) const {
        if (const auto it = node_of_.find(el.get()); it != node_of_.end()) return {it->second, 0};
        const auto up = el->parent();
        const int which = el->tag() == litehtml::__tag_before_ ? 1 : el->tag() == litehtml::__tag_after_ ? 2 : 0;
        if (!up || which == 0) return {nullptr, 0};
        const auto it = node_of_.find(up.get());
        return {it == node_of_.end() ? nullptr : it->second, which};
    }
    litehtml::element::ptr element_of(const MovedKey &k) const {
        const auto it = el_of_.find(k.first);
        if (it == el_of_.end()) return nullptr;
        if (k.second == 0) return it->second;
        for (const auto &c : it->second->children())
            if (c->tag() == (k.second == 1 ? litehtml::__tag_before_ : litehtml::__tag_after_)) return c;
        return nullptr;
    }
    static bool displayed(const litehtml::element::ptr &el) {
        for (auto e = el; e; e = e->parent())
            if (e->css().get_display() == litehtml::display_none) return false;
        return true;
    }
    void tell_motion(const MovedKey &k, const char *type, const std::string &name, double elapsed) {
        Frame *f = frame_;
        if (f->ctx == nullptr) return;
        JSValue what = JS_NewArray(f->ctx);
        JS_SetPropertyUint32(f->ctx, what, 0, page_.b.wrap(f, k.first));
        JS_SetPropertyUint32(f->ctx, what, 1, JS_NewString(f->ctx, type));
        JS_SetPropertyUint32(f->ctx, what, 2, JS_NewStringLen(f->ctx, name.data(), name.size()));
        JS_SetPropertyUint32(f->ctx, what, 3, JS_NewFloat64(f->ctx, elapsed / 1000));
        JS_SetPropertyUint32(f->ctx, what, 4, JS_NewString(f->ctx, k.second == 0 ? "" : k.second == 1 ? "::before" : "::after"));
        auto held = std::make_shared<Held>(f->ctx, what);
        JS_FreeValue(f->ctx, what);
        page_.b.enqueue([b = &page_.b, f, gen = f->generation, held] {
            bool there = false;
            for (const auto &x : b->frames) there = there || x.get() == f;
            if (there && f->ctx != nullptr && f->generation == gen) b->call_hook(f, "motion", held->v), b->run_jobs();
        });
    }

    // The animations its style names: those that go on, and new ones from now.
    void take_animations(const MovedKey &k, Moved &m, double now) {
        const std::vector<std::string> *of = displayed(m.el) ? m.el->css().animation() : nullptr;
        std::vector<Moving> next;
        for (size_t i = 0; of != nullptr && i < 1000; ++i) {
            if (i > 0 && nth((*of)[0], i) == nth((*of)[0], 0) && std::count((*of)[0].begin(), (*of)[0].end(), ',') < static_cast<std::ptrdiff_t>(i)) break;
            std::string name = nth((*of)[0], i);
            if (name.size() > 1 && (name[0] == '"' || name[0] == '\'')) name = name.substr(1, name.size() - 2);
            const auto frames = keyframes_.find(name);
            if (name != "none" && frames != keyframes_.end()) {
                Moving a;
                bool fresh = true;
                for (Moving &old : m.moving)
                    if (fresh && old.name == name) a = std::move(old), old.name.clear(), fresh = false;
                a.name = name;
                a.frames = frames->second;
                const auto own = [&](size_t list, const char *none) { std::string s = nth((*of)[list], i); return s.empty() ? std::string(none) : s; };
                Timing &t = a.timing;
                t.duration = std::max(0.0, milliseconds(own(1, "0s")));
                t.delay = milliseconds(own(2, "0s"));
                t.easing = own(3, "ease");
                const std::string count = own(4, "1");
                t.iterations = count == "infinite" ? std::numeric_limits<double>::infinity() : std::max(0.0, std::atof(count.c_str()));
                t.direction = own(5, "normal");
                t.fill = own(6, "none");
                const bool paused = own(7, "running") == "paused";
                if (fresh) a.began = now;
                if (paused && !t.paused) a.paused_at = now - a.began;
                if (!paused && t.paused) a.began = now - a.paused_at;
                t.paused = paused;
                next.push_back(std::move(a));
            }
            if (std::count((*of)[0].begin(), (*of)[0].end(), ',') <= static_cast<std::ptrdiff_t>(i)) break;
        }
        for (const Frame::Scripted &s : frame_->scripted) {
            if (s.node != k.first || k.second != 0) continue;
            Moving a;
            const std::string name = "\x01" + std::to_string(s.id);
            for (Moving &old : m.moving)
                if (old.name == name) a = std::move(old), old.name.clear();
            if (!a.frames || a.text != s.keyframes) a.frames = std::make_shared<const Keyframes>(parse_keyframes(s.keyframes)), a.text = s.keyframes;
            a.name = name;
            Timing &t = a.timing;
            t.duration = std::atof(s.timing[0].c_str()), t.delay = std::atof(s.timing[1].c_str());
            t.whole = s.timing[2], t.easing = "linear";
            t.iterations = s.timing[3] == "Infinity" ? std::numeric_limits<double>::infinity() : std::max(0.0, std::atof(s.timing[3].c_str()));
            t.direction = s.timing[4], t.fill = s.timing[5];
            t.paused = s.paused;
            a.began = s.began, a.paused_at = s.paused_at;
            next.push_back(std::move(a));
        }
        for (const Moving &old : m.moving)
            if (!old.name.empty() && old.name[0] != 1 && old.iteration >= 0 && !old.over) tell_motion(k, "animationcancel", old.name, 0);
        m.moving = std::move(next);
        if (!displayed(m.el)) {
            for (const auto &c : m.changing) tell_motion(k, "transitioncancel", c.first, 0);
            m.changing.clear();
        }
    }

    // One step's matrix to another's: by what it turns and scales, so that half a turn does not shrink it.
    litehtml::length_vector mixed_steps(const litehtml::length_vector &from, const litehtml::length_vector &to, double part) const {
        constexpr size_t n = litehtml::css_properties::transform_step;
        litehtml::length_vector out;
        const auto number = [](double v) { litehtml::css_length l; l.set_value(static_cast<float>(v), litehtml::css_units_none); return l; };
        const auto length = [](const litehtml::css_length &l, double k) { litehtml::css_length o; o.set_value(static_cast<float>(l.val() * k), l.units()); return o; };
        const auto step = [&](const litehtml::css_length &x, const litehtml::css_length &y, std::array<double, 5> m) {
            out.push_back(x), out.push_back(y);
            for (double v : m) out.push_back(number(v));
        };
        const auto of = [&](const litehtml::length_vector &v, size_t i) {
            std::array<double, 5> m{1, 0, 0, 1, 1};
            for (size_t j = 0; j < 5 && i + 2 + j < v.size(); ++j) m[j] = v[i + 2 + j].val();
            return m;
        };
        for (size_t i = 0; i < std::max(from.size(), to.size()); i += n) {
            const bool a = i + n <= from.size(), b = i + n <= to.size();
            // (pixels and percentages: each its part of the way)
            if (a) step(length(from[i], 1 - part), length(from[i + 1], 1 - part), {1, 0, 0, 1, 1});
            const auto p = of(from, a ? i : from.size()), q = of(to, b ? i : to.size());
            const auto turn = [](const std::array<double, 5> &m, double *angle, double *sx, double *sy, double *slant) {
                *sx = std::hypot(m[0], m[1]);
                if (*sx < 1e-9) return false;
                *angle = std::atan2(m[1], m[0]);
                *sy = (m[0] * m[3] - m[1] * m[2]) / *sx;
                *slant = (m[0] * m[2] + m[1] * m[3]) / *sx;
                return true;
            };
            double a1, x1, y1, s1, a2, x2, y2, s2;
            std::array<double, 5> m;
            const auto mid = [part](double u, double v) { return u + (v - u) * part; };
            if (turn(p, &a1, &x1, &y1, &s1) && turn(q, &a2, &x2, &y2, &s2)) {
                constexpr double kPi = 3.14159265358979323846;
                while (a2 - a1 > kPi) a2 -= 2 * kPi;
                while (a1 - a2 > kPi) a2 += 2 * kPi;
                const double t = mid(a1, a2), x = mid(x1, x2), y = mid(y1, y2), s = mid(s1, s2), c = std::cos(t), k = std::sin(t);
                m = {c * x, k * x, c * s - k * y, k * s + c * y, part < 0.5 ? p[4] : q[4]};
            } else {
                m = {mid(p[0], q[0]), mid(p[1], q[1]), mid(p[2], q[2]), mid(p[3], q[3]), part < 0.5 ? p[4] : q[4]};
            }
            const litehtml::css_length none = number(0);
            if (b) step(length(to[i], part), length(to[i + 1], part), m);
            else step(none, none, m);
        }
        return out;
    }

    // Whether what moves can be seen (half a screen around counts too): else nothing is drawn for it.
    bool in_sight(const litehtml::element::ptr &el) const {
        if (el->css().get_visibility() != litehtml::visibility_visible && el->children().empty()) return false;
        for (auto e = el->parent(); e; e = e->parent())
            if (e->css().get_opacity() <= 0) return false;
        const auto ri = el->get_render_item();
        if (!ri) return false;
        if (frame_ != page_.b.main) return true;
        const litehtml::position p = ri->get_placement();
        const float h = static_cast<float>(page_.b.opt.viewport_height), top = page_.sy.load() - h / 2, y = static_cast<float>(p.y);
        return ri->is_viewport_fixed() || (y < top + 2 * h && y + static_cast<float>(p.height) > top);
    }

    // What everything that moves shows at `now`; fresh: styles may be others since. True if something looks different.
    bool move_all(double now, bool fresh) {
        if (!doc_) return false;
        bool lay_out = false, differs = false, restack = false;
        std::vector<litehtml::element::ptr> resized, recoloured;  // other lengths; what those in them take from them
        const bool wait = !fresh && now < glide_next_;
        std::vector<litehtml::document::attr_change> attrs;
        if (scripted_seen_ != frame_->scripted_version) {
            scripted_seen_ = frame_->scripted_version;
            fresh = true;
            for (const auto &s : frame_->scripted)
                if (const auto el = element_of({s.node, 0})) moved_[{s.node, 0}].is(el);
        }
        if (fresh) {
            const auto named = std::move(doc_->m_animated);
            doc_->m_animated.clear();
            for (const auto &w : named) {
                const auto el = w.lock();
                if (!el) continue;
                const MovedKey k = moved_key(el);
                if (k.first != nullptr && element_of(k) == el) moved_[k].is(el);
            }
            size_t started = 0;
            const auto changes = std::move(doc_->m_transitions);
            doc_->m_transitions.clear();
            for (const auto &c : changes) {
                const auto el = c.el.lock();
                if (!el || !displayed(el) || el->css().transition() == nullptr) continue;
                const MovedKey k = moved_key(el);
                if (k.first == nullptr || element_of(k) != el) continue;
                const auto &lists = *el->css().transition();
                std::vector<const char *> props;
                for (const auto &o : c.others) props.push_back(litehtml::css_properties::look_names[o.first]);
                if (c.opacity) props.push_back("opacity");
                if (c.transform) props.push_back("transform");
                size_t which = 0;
                for (const char *prop : props) {
                    const auto *look = which < c.others.size() ? &c.others[which] : nullptr;
                    ++which;
                    const bool see = std::strcmp(prop, "opacity") == 0, moves = std::strcmp(prop, "transform") == 0;
                    std::optional<Timing> t;
                    const size_t n = static_cast<size_t>(std::count(lists[0].begin(), lists[0].end(), ',')) + 1;
                    for (size_t i = 0; i < n; ++i) {
                        std::string of = nth(lists[0], i);
                        if (of.rfind("-webkit-", 0) == 0) of.erase(0, 8);
                        if (of != prop && of != "all" && !of.empty() && !part_of(prop, of)) continue;
                        t.emplace();
                        t->duration = std::max(0.0, milliseconds(nth(lists[1], i)));
                        t->delay = milliseconds(nth(lists[2], i));
                        t->easing = nth(lists[3], i);
                        t->fill = "backwards";
                    }
                    Moved &m = moved_[k];
                    m.is(el);
                    std::optional<Changing> old;
                    if (const auto was = m.changing.find(prop); was != m.changing.end()) {
                        old = std::move(was->second);
                        tell_motion(k, "transitioncancel", prop, 0), m.changing.erase(was);
                    }
                    if (!t || t->duration + t->delay <= 0) continue;
                    double share = 1;
                    if (look != nullptr) {
                        const auto own = el->css().own_look(look->first);
                        if (!litehtml::css_properties::look_between(look->first, look->second, own, 0.5) || look->second == own ||
                            (look->first < litehtml::css_properties::look_colours && !look->second.length.computed() && !own.length.computed() &&
                             look->second.length.units() == own.length.units() && std::abs(look->second.length.val() - own.length.val()) < 0.02)) continue;
                        // Turned round on its way it takes as long as it took to get there.
                        if (old && old->look >= 0 && !old->jumps && old->back == own) {
                            const Moment at = moment(old->timing, now - old->began);
                            share = std::clamp(std::abs((at.applies ? eased(old->timing.easing, at.part) : 0) * old->share + 1 - old->share), 0.0, 1.0);
                            t->duration *= share;
                            if (t->delay < 0) t->delay *= share;
                        }
                    }
                    Changing &s = m.changing[prop];
                    s.share = share;
                    if (look != nullptr) {
                        s.look = static_cast<int>(look->first);
                        s.from = look->second, s.to = el->css().own_look(look->first);
                        s.back = old && old->look >= 0 && old->back == el->css().own_look(look->first) ? old->to : look->second;
                        s.jumps = ++started > kGlides || (look->first == litehtml::css_properties::look_color && !few_in(el)) ||
                                  (look->first < litehtml::css_properties::look_colours && el->css().get_display() == litehtml::display_table_cell);
                    }
                    s.began = now;
                    s.timing = *t;
                    if (see) s.opacity = *c.opacity;
                    else if (moves) s.transform = *c.transform;
                    tell_motion(k, "transitionrun", prop, 0);
                }
            }
        }
        for (auto it = moved_.begin(); it != moved_.end();) {
            const MovedKey k = it->first;
            Moved &m = it->second;
            const auto el = element_of(k);
            if (!el || !is_connected(k.first)) {
                it = moved_.erase(it);
                continue;
            }
            m.is(el);
            if (fresh)
                for (auto c = m.changing.begin(); c != m.changing.end();) {  // those the style has a transition for no more
                    if (names(el->css().transition(), c->first)) {
                        ++c;
                        continue;
                    }
                    tell_motion(k, "transitioncancel", c->first, 0);
                    c = m.changing.erase(c);
                }
            if (fresh) take_animations(k, m, now);
            auto *tag = dynamic_cast<litehtml::html_tag *>(el.get());
            if (tag == nullptr || (m.moving.empty() && m.changing.empty() && !m.set)) {
                it = el->css().animation() != nullptr ? std::next(it) : moved_.erase(it);
                continue;
            }
            auto &css = tag->css_now();
            std::optional<float> opacity;
            std::optional<litehtml::length_vector> transform;
            std::map<std::string, litehtml::length_vector> apart;  // translate, rotate and scale
            std::map<std::string, std::string> others;
            bool active = false;
            litehtml::css_properties::looks looks;
            for (auto c = m.changing.begin(); c != m.changing.end();) {
                Changing &s = c->second;
                if (s.look >= 0 && wait) {
                    active = true, ++c;
                    continue;
                }
                const Moment at = moment(s.timing, now - s.began);
                if (!s.told && now - s.began >= s.timing.delay) s.told = true, tell_motion(k, "transitionstart", c->first, 0);
                if (at.over) {
                    tell_motion(k, "transitionend", c->first, s.timing.duration);
                    c = m.changing.erase(c);
                    continue;
                }
                active = true;
                const double part = at.applies ? eased(s.timing.easing, at.part) : 0;
                if (c->first == "opacity") opacity = static_cast<float>(s.opacity + (css.own_opacity() - s.opacity) * part);
                else if (c->first == "transform") transform = mixed_steps(s.transform, css.own_transform(), part);
                else if (s.look >= 0 && !s.jumps)
                    if (const auto on = litehtml::css_properties::look_between(static_cast<size_t>(s.look), s.from, css.own_look(static_cast<size_t>(s.look)), part))
                        looks.emplace_back(static_cast<size_t>(s.look), *on);
                ++c;
            }
            for (Moving &a : m.moving) {
                const double since = a.timing.paused ? a.paused_at : now - a.began;
                const Moment at = moment(a.timing, since);
                if (a.name[0] == 1) {  // (the prelude tells of these)
                    active = active || (!at.over && !a.timing.paused);
                } else if (!a.over) {
                    if ((at.active || at.over) && a.iteration < 0) a.iteration = 0, tell_motion(k, "animationstart", a.name, std::max(0.0, -a.timing.delay));
                    if (at.active && at.iteration > a.iteration) a.iteration = at.iteration, tell_motion(k, "animationiteration", a.name, at.iteration * a.timing.duration);
                    if (at.over) a.over = true, tell_motion(k, "animationend", a.name, a.timing.duration * a.timing.iterations);
                    active = active || (!at.over && !a.timing.paused);
                } else if (!at.over) {
                    a.over = false;  // (its times are others now)
                    active = true;
                }
                if (!at.applies) continue;
                std::set<std::string> done;
                for (const auto &f : a.frames->frames)
                    for (const auto &[prop, unused] : f.values) {
                        (void)unused;
                        if (!done.insert(prop).second) continue;
                        const auto b = between(*a.frames, prop, at.part, a.timing.easing);
                        if (!b) continue;
                        if (prop == "opacity") {
                            const auto value = [&](const std::string *s) {
                                if (s == nullptr) return opacity.value_or(css.own_opacity());  // (an animation before it)
                                const float v = std::strtof(s->c_str(), nullptr);
                                return std::clamp(s->find('%') != std::string::npos ? v / 100 : v, 0.0f, 1.0f);
                            };
                            const float from = value(b->from), to = value(b->to);
                            opacity = std::clamp(static_cast<float>(from + (to - from) * b->part), 0.0f, 1.0f);
                        } else if (prop == "transform" || prop == "translate" || prop == "rotate" || prop == "scale") {
                            const bool whole = prop == "transform";
                            const auto text = [&](const std::string &s) {
                                if (whole || s == "none") return s;
                                std::string args;
                                for (char c : s) args += c == ' ' ? ',' : c;
                                return prop + "(" + args + ")";
                            };
                            std::optional<std::string> mix;
                            if ((b->from != nullptr && b->to != nullptr) || !whole || (!transform && css.own_transform().empty()))
                                mix = mixed_transform(b->from ? text(*b->from) : "none", b->to ? text(*b->to) : "none", b->part);
                            litehtml::length_vector steps;
                            if (mix) {
                                steps = css.transform_steps(tag, *mix);
                            } else {
                                const auto own = whole ? transform.value_or(css.own_transform()) : litehtml::length_vector{};
                                steps = mixed_steps(b->from ? css.transform_steps(tag, text(*b->from)) : own, b->to ? css.transform_steps(tag, text(*b->to)) : own, b->part);
                            }
                            if (whole) transform = std::move(steps);
                            else apart[prop] = std::move(steps);
                        } else if (k.second == 0) {
                            const std::string *near = b->part < 0.5 ? b->from : b->to;
                            std::optional<std::string> mix;
                            if (b->from != nullptr && b->to != nullptr) mix = mixed(*b->from, *b->to, b->part);
                            if (prop == "visibility" && b->from != nullptr && b->to != nullptr) near = b->part <= 0 ? b->from : b->part >= 1 ? b->to : *b->from == "visible" ? b->from : b->to;
                            if (mix || near != nullptr) others[prop] = mix ? *mix : *near;
                        }
                    }
            }
            size_t own = 0;
            if (!apart.empty()) {
                litehtml::length_vector all;
                for (const char *prop : {"translate", "rotate", "scale"}) all.insert(all.end(), apart[prop].begin(), apart[prop].end());
                own = all.size();
                const auto &rest = transform ? *transform : css.own_transform();
                all.insert(all.end(), rest.begin(), rest.end());
                transform = std::move(all);
            }
            if (!wait && (css.glides() || !looks.empty())) {
                using litehtml::css_properties;
                std::array<css_properties::look, css_properties::look_count> before;
                for (size_t i = 0; i < before.size(); ++i) before[i] = css.look_at(i);
                if (css.glide(std::move(looks))) {
                    bool sizes = false, colours = false;
                    for (size_t i = 0; i < before.size(); ++i) {
                        if (before[i] == css.look_at(i)) continue;
                        if (i < css_properties::look_colours) sizes = true;
                        else colours = colours || i == css_properties::look_color || i == css_properties::look_visibility;
                    }
                    if (sizes) resized.push_back(el);
                    if (colours) recoloured.push_back(el);
                    if (sizes || colours || fresh || !active || in_sight(el)) differs = again_all_ = glided_ = true;
                }
            }
            const float was = css.get_opacity();
            const auto had = css.shown_transform();
            const bool moves = css.in_motion(), had_motion = css.has_motion(), was_held = css.held();
            if (css.move(opacity, transform, own, !active)) lay_out = true;
            if (active) resting_ = false;
            const auto &have = css.shown_transform();
            const bool same = moves == css.in_motion() && had.size() == have.size() &&
                              std::equal(had.begin(), had.end(), have.begin(), [](const auto &x, const auto &y) { return x.val() == y.val() && x.units() == y.units(); });
            if ((was != css.get_opacity() || !same) && (fresh || !active || in_sight(el))) differs = true, again_.insert(el);
            if (had_motion != css.has_motion()) {
                if (css.animation() == nullptr) restack = true;
                again_all_ = true;
            }
            if (was_held != css.held()) again_all_ = true;
            std::string all;
            for (const auto &[prop, v] : others) all += prop + ":" + v + ";";
            if (all != m.others) {
                m.others = all;
                attrs.push_back({el, "lwv-animated", all.empty() ? std::nullopt : std::optional<std::string>(all)});
            }
            m.set = opacity || transform || !all.empty() || css.glides();
            ++it;
        }
        if (!attrs.empty()) {
            bool changed = false;
            std::vector<litehtml::element::ptr> remake;
            const bool noted = !doc_->m_transitions.empty();
            doc_->change_attributes(attrs, true, [](const litehtml::position &) {}, changed, remake);
            if (!noted) doc_->m_transitions.clear();
            differs = differs || changed;
        }
        if (!resized.empty() || !recoloured.empty()) {
            const bool noted = !doc_->m_transitions.empty();
            doc_->glided(resized, recoloured);
            if (!noted) doc_->m_transitions.clear();
        }
        if (lay_out || !resized.empty()) {
            if (lay_out) doc_->invalidate_layout_cache();
            doc_->render(width_);
            ++page_.stats.layouts;
            differs = again_all_ = true;
        } else if (restack && doc_->root_render()) {
            doc_->root_render()->restack(doc_->root_render());
            differs = true;
        }
        if (!attrs.empty()) again_all_ = true;
        if (differs) ++looks_version_;
        if (differs && match_containers()) again_all_ = true;
        return differs;
    }
    // Whether something is to be drawn anew as time goes by.
    bool moves(double now) {
        if (scripted_seen_ == frame_->scripted_version && (moved_.empty() || resting_)) return false;
        resting_ = true;  // (until move_all() finds one that goes on)
        return move_all(now, false);
    }
    bool resting_ = true;
    uint64_t scripted_seen_ = 0;
    // Transitions of lengths and colours cost a layout or a recording for each step: they take a third of the time at most.
    static constexpr size_t kGlides = 100;  // so many start at once, the others jump
    bool glided_ = false;
    double glide_next_ = 0;
    void step_took(double ms, double now) {
        if (glided_) glide_next_ = now + 2 * ms;
        glided_ = false;
    }
    static bool names(const std::vector<std::string> *lists, const std::string &prop) {
        if (lists == nullptr) return false;
        const size_t n = static_cast<size_t>(std::count((*lists)[0].begin(), (*lists)[0].end(), ',')) + 1;
        for (size_t i = 0; i < n; ++i) {
            std::string of = nth((*lists)[0], i);
            if (of.rfind("-webkit-", 0) == 0) of.erase(0, 8);
            if (of == prop || of == "all" || of.empty() || part_of(prop.c_str(), of)) return true;
        }
        return false;
    }
    // Whether a property is one of those a shorthand names.
    static bool part_of(const char *prop, const std::string &of) {
        const std::string p = prop;
        const bool begins = p.size() > of.size() && p.compare(0, of.size(), of) == 0 && p[of.size()] == '-';
        if (of == "margin" || of == "padding" || of == "background" || of == "border" || of == "border-left" || of == "border-right" || of == "border-top" || of == "border-bottom") return begins && p.find("-radius") == std::string::npos;
        if (of == "border-color") return p.rfind("border-", 0) == 0 && p.find("-color") != std::string::npos;
        if (of == "border-radius") return p.size() > 7 && p.compare(p.size() - 7, 7, "-radius") == 0;
        if (of == "inset") return p == "left" || p == "right" || p == "top" || p == "bottom";
        return false;
    }
    // (another colour is one for all in it that has none of its own)
    static bool few_in(const litehtml::element::ptr &el) {
        size_t left = 400;
        const std::function<bool(const litehtml::element &)> count = [&](const litehtml::element &e) {
            for (const auto &c : e.children())
                if (left == 0 || (--left, !count(*c))) return false;
            return true;
        };
        return count(*el);
    }

    // Every element takes its font again; its page is then to be laid out.
    void fonts_changed() {
        if (!doc_) return;
        doc_->fonts_changed();
        ++looks_version_;
    }

    // :hover and :active follow the pointer; true when that changed how something looks (it is laid out again).
    bool sync_pointer() {
        if (!doc_ || (frame_->hovered == nullptr && frame_->pressed == nullptr && !pointer_in_)) return false;
        auto el = [&](lxb_dom_node_t *n) {
            for (; n != nullptr; n = flat_parent(n))
                if (auto it = el_of_.find(n); it != el_of_.end()) return it->second;
            return litehtml::element::ptr();
        };
        pointer_in_ = frame_->hovered != nullptr || frame_->pressed != nullptr;
        const bool changed = doc_->set_pointer(el(frame_->hovered), el(frame_->pressed), [](const litehtml::position &) {});
        looks_version_ += changed;
        return changed;
    }
    void node_gone(lxb_dom_node_t *n) {
        slid_.erase(n);
        shape_els_.erase(n);
        uses_missing_.erase(n);
        uses_.erase(n);
        used_.erase(n);
        scrolls_.erase(n);
        scrollers_.erase(n);
        if (n == computed_node_) computed_node_ = nullptr;
    }

    // --- elements that scroll ------------------------------------------------------------------------
    // litehtml draws and places what is in one by its scroll position; which it is scrolled to is kept here by
    // node, as the elements are built again.
    litehtml::shared_ptr<litehtml::render_item> scroll_item(lxb_dom_node_t *node) const {
        auto it = el_of_.find(node);
        auto ri = it != el_of_.end() ? it->second->get_render_item() : nullptr;
        return ri && ri->uses_overflow_scroll_view() ? ri : nullptr;
    }
    lxb_dom_node_t *node_of(const litehtml::shared_ptr<litehtml::render_item> &ri) const {
        auto it = node_of_.find(ri->src_el().get());
        return it != node_of_.end() ? it->second : nullptr;
    }
    bool scroll_node(lxb_dom_node_t *node, float left, float top) {
        auto ri = scroll_item(node);
        if (!ri) return false;
        const float x = ri->get_scroll_left(), y = ri->get_scroll_top();
        ri->h_scroll(left - x);
        ri->v_scroll(top - y);
        const Shift now{static_cast<float>(ri->get_scroll_left()), static_cast<float>(ri->get_scroll_top())};
        if (now.x == x && now.y == y) return false;
        scrolls_[node] = now;
        return true;
    }
    void restore_scrolls() {
        for (auto it = scrolls_.begin(); it != scrolls_.end();) {
            auto ri = scroll_item(it->first);
            if (!ri) {  // hidden, it comes back where it was; gone, or scrolling no more, it starts anew
                auto el = el_of_.find(it->first);
                it = el != el_of_.end() && !el->second->get_render_item() ? std::next(it) : scrolls_.erase(it);
                continue;
            }
            ri->h_scroll(it->second.x - static_cast<float>(ri->get_scroll_left()));
            ri->v_scroll(it->second.y - static_cast<float>(ri->get_scroll_top()));
            it->second = Shift{static_cast<float>(ri->get_scroll_left()), static_cast<float>(ri->get_scroll_top())};  // kept to its new size
            ++it;
        }
        scrollers_.clear();
        for (const auto &weak : doc_->scroll_boxes()) {
            const auto el = weak.lock();
            auto ri = el ? el->get_render_item() : nullptr;
            if (!ri || !ri->uses_overflow_scroll_view()) continue;
            const auto of = node_of_.find(el.get());
            if (of == node_of_.end()) continue;
            lxb_dom_node_t *node = of->second;
            if (const auto own = el_of_.find(node); own == el_of_.end() || own->second != el) continue;
            using namespace litehtml;
            const bool x = is_one_of(ri->css().get_overflow_x(), overflow_auto, overflow_scroll) && (ri->is_h_scrollable(1e7f) || ri->is_h_scrollable(-1e7f));
            const bool y = is_one_of(ri->css().get_overflow_y(), overflow_auto, overflow_scroll) && (ri->is_v_scrollable(1e7f) || ri->is_v_scrollable(-1e7f));
            if (x || y) scrollers_.insert(node);
        }
    }
    // Whether a person can scroll it, and how far it goes.
    bool scrollable(lxb_dom_node_t *node) const { return scrollers_.count(node) != 0; }
    bool has_scrollers() const { return !scrollers_.empty(); }
    void scroll_range(lxb_dom_node_t *node, FocusList::Scroller &s) const {
        auto ri = scroll_item(node);
        if (!ri) return;
        using namespace litehtml;
        const float x = ri->get_scroll_left(), y = ri->get_scroll_top();
        s.left = s.min_left = s.max_left = x;
        s.top = s.max_top = y;
        if (is_one_of(ri->css().get_overflow_x(), overflow_auto, overflow_scroll)) {
            s.min_left = x + static_cast<float>(ri->h_scroll(-1e7f));
            s.max_left = s.min_left + static_cast<float>(ri->h_scroll(1e7f));
            ri->h_scroll(x - static_cast<float>(ri->get_scroll_left()));
        }
        if (is_one_of(ri->css().get_overflow_y(), overflow_auto, overflow_scroll)) {
            s.max_top = y + static_cast<float>(ri->v_scroll(1e7f));
            ri->v_scroll(y - static_cast<float>(ri->get_scroll_top()));
        }
    }
    // The elements the node is in that scroll it, innermost first, until fn says no.
    template <class Fn>
    void each_scroller(lxb_dom_node_t *node, bool self, Fn fn) const {
        auto it = el_of_.find(node);
        auto ri = it != el_of_.end() ? it->second->get_render_item() : nullptr;
        for (bool own = true; ri; ri = ri->parent(), own = false) {
            if ((self || !own) && ri->uses_overflow_scroll_view()) {
                if (lxb_dom_node_t *n = node_of(ri); n != nullptr && !fn(n, ri)) return;
            }
            if (ri->is_viewport_fixed()) return;
        }
    }
    struct Placements;
    // An element's box inside its borders, in the document.
    bool inner_box(lxb_dom_node_t *node, double out[4], Placements *memo = nullptr) {
        if (!rect_of(node, out, memo)) return false;
        const auto &bd = el_of_.find(node)->second->get_render_item()->get_borders();
        const double l = bd.left, t = bd.top, rt = bd.right, btm = bd.bottom;
        out[0] += l;
        out[1] += t;
        out[2] = std::max(0.0, out[2] - l - rt);
        out[3] = std::max(0.0, out[3] - t - btm);
        return true;
    }
    // Cuts a box in the document to the elements the node is in that cut what is in them, up to root.
    bool cut(lxb_dom_node_t *node, lxb_dom_node_t *root, double r[4]) {
        auto it = el_of_.find(node);
        auto ri = it != el_of_.end() ? it->second->get_render_item() : nullptr;
        for (; ri && !ri->is_viewport_fixed(); ri = ri->parent()) {
            auto up = ri->parent();
            if (!up || (!up->clips_overflow_x() && !up->clips_overflow_y())) continue;
            lxb_dom_node_t *n = node_of(up);
            if (n == nullptr) continue;
            if (n == root) return true;
            double c[4];
            if (!inner_box(n, c)) continue;
            for (int i = 0; i < 2; ++i) {
                if (!(i == 0 ? up->clips_overflow_x() : up->clips_overflow_y())) continue;
                const double from = std::max(r[i], c[i]), to = std::min(r[i] + r[i + 2], c[i] + c[i + 2]);
                if (to < from) return false;
                r[i] = from;
                r[i + 2] = to - from;
            }
        }
        return true;
    }

    // Records the drawing at offset (x, y) into ops, clipped to clip (document coordinates).
    // Everything recorded is cut to clip: a frame's page draws nothing outside the frame's box.
    // What lies outside window (document coordinates too) is left out. anchor: what the frame is itself in.
    void record(std::vector<Op> &ops, float x, float y, const Box &clip, const Box &window, float opacity, Anchor anchor = {}) {
        if (!doc_) return;
        out_ = &ops;
        origin_ = litehtml::position(x, y, 0, 0);
        anchors_ = {anchor};
        stick_of_.clear();
        drawn_.clear(), again_.clear(), again_all_ = other_changes_ = false;
        opacity_ = {opacity};
        const auto saved = frame_clip_;
        frame_clip_ = clip;
        // litehtml reads it as it goes: fixed and sticky boxes, which are not where they are laid out, widen it.
        const Box near = window_of(window);
        window_ = litehtml::position(near.x, near.y, near.w, near.h);
        if (near.w > 0 && near.h > 0) doc_->draw(0, x, y, &window_);
        frame_clip_ = saved;
        out_ = nullptr;
    }

    // Lays out the frames in this one that the last recording did not come to (they are not near the screen):
    // their scripts measure all the same.
    void ensure_children(int depth = 0) {
        if (depth >= 8) return;
        for (const auto &[node, child] : frame_->children) {
            if (child == nullptr || child->doc == nullptr) continue;
            const auto it = el_of_.find(node);
            if (it == el_of_.end() || !it->second->get_render_item()) continue;
            const litehtml::position box = content_box(it->second);
            const Box at = box_of(box);
            if (at.w <= 0 || at.h <= 0) continue;
            View *v = page_.view(child);
            if (v == nullptr) continue;
            v->ensure(at.w, at.h);
            v->ensure_children(depth + 1);
        }
    }

    float height() const { return doc_ ? static_cast<float>(doc_->height()) : 0; }
    float width() const { return doc_ ? static_cast<float>(doc_->width()) : 0; }
    Color background() const { return background_; }
    const std::string &title() const { return title_; }

    // The DOM node under a document point, or the child frame and its local point.
    lxb_dom_node_t *hit(float x, float y, float cx, float cy, Frame **child, float *lx, float *ly) {
        *child = nullptr;
        if (!doc_ || !doc_->root_render()) return nullptr;
        auto el = doc_->root_render()->get_element_by_point(x, y, cx, cy, x, y, nullptr);
        for (; el; el = el->parent()) {
            auto it = node_of_.find(el.get());
            if (it == node_of_.end()) continue;
            const std::string tag = tag_name(it->second);
            if (tag == "iframe" || tag == "frame") {
                auto ch = frame_->children.find(it->second);
                if (ch != frame_->children.end() && ch->second->doc != nullptr) {
                    const litehtml::position p = content_box(el);
                    *child = ch->second;
                    const Shift s = page_.shift_now(anchor(it->second).stick);
                    *lx = x - p.x - s.x;
                    *ly = y - p.y - s.y;
                }
            }
            return it->second;
        }
        return nullptr;
    }

    // Form controls draw the value typed or set (Frame::values), with a caret when focused.
    void get_text_data(const litehtml::element::ptr &el, litehtml::text_control_data &data) override {
        if (frame_->values.empty() && frame_->carets.empty()) return;
        auto n = node_of_.find(el.get());
        if (n == node_of_.end()) return;
        if (auto v = frame_->values.find(n->second); v != frame_->values.end()) data.text = v->second;
        data.caret = data.selection_start = data.selection_end = data.text.size();
        if (auto c = frame_->carets.find(n->second); c != frame_->carets.end()) {
            data.selection_start = from_units(data.text, c->second.first);
            data.caret = data.selection_end = from_units(data.text, c->second.second);
        }
    }
    // Places in a text: scripts count UTF-16 units, the layout bytes of UTF-8.
    static size_t from_units(const std::string &s, size_t units) {
        size_t at = 0;
        while (at < s.size() && units > 0) {
            const auto c = static_cast<unsigned char>(s[at]);
            units -= std::min<size_t>(units, c >= 0xF0 ? 2 : 1);
            at += c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
        }
        return std::min(at, s.size());
    }
    // The place in a field's text nearest to a point of the frame's document.
    int caret_at(lxb_dom_node_t *node, double x, double y) {
        auto it = el_of_.find(node);
        if (it == el_of_.end()) return -1;
        const auto ri = it->second->get_render_item();
        if (!ri) return -1;
        const litehtml::position box = placement(ri, nullptr);
        const auto at = it->second->text_offset_at(static_cast<float>(x) - box.x, static_cast<float>(y) - box.y);
        if (!at) return -1;
        std::string text;
        if (auto v = frame_->values.find(node); v != frame_->values.end()) text = v->second;
        else text = tag_name(node) == "textarea" ? text_content(node) : attr(node, "value");
        int units = 0;
        for (size_t i = 0; i < std::min(*at, text.size()); ++i) {
            const auto c = static_cast<unsigned char>(text[i]);
            if ((c & 0xC0) != 0x80) units += c >= 0xF0 ? 2 : 1;
        }
        return units;
    }
    // litehtml's focus follows the document's: the caret, :focus, :focus-visible and :focus-within.
    // True when that changed how something looks.
    bool sync_focus() {
        if (!doc_) return false;
        focus_node_ = frame_->focused;
        litehtml::element::ptr el;
        if (frame_->focused != nullptr) {
            auto it = el_of_.find(frame_->focused);
            if (it != el_of_.end()) el = it->second;
        }
        if (doc_->get_focused_element() == el || !doc_->set_focus(el, true, [](const litehtml::position &) {})) return false;  // and :focus styles, laid out
        ++looks_version_;
        return true;
    }

    // For rect_of over many nodes: the offsets of shared ancestors, worked out once (litehtml's
    // get_placement walks every ancestor of every node).
    struct Placements {
        std::unordered_map<const litehtml::render_item *, litehtml::position> offset;
    };
    // What a render item adds to its descendants' positions: its own and its ancestors' (litehtml's
    // get_placement, which stops at a viewport-fixed one).
    litehtml::position offset_of(const litehtml::shared_ptr<litehtml::render_item> &ri, Placements &m) {
        if (!ri) return {};
        if (auto it = m.offset.find(ri.get()); it != m.offset.end()) return it->second;
        litehtml::position o = ri->calc_placement();
        const litehtml::position up = ri->is_viewport_fixed() ? viewport_origin() : offset_of(ri->parent(), m);
        o.x += up.x;
        o.y += up.y;
        m.offset.emplace(ri.get(), o);
        return o;
    }
    litehtml::position viewport_origin() const {
        litehtml::position vp;
        get_viewport(vp);
        return litehtml::position(vp.left(), vp.top(), 0, 0);
    }
    litehtml::position placement(const litehtml::shared_ptr<litehtml::render_item> &ri, Placements *m) {
        if (m == nullptr) return ri->get_placement();
        litehtml::position p = ri->pos();
        const litehtml::position up = ri->is_viewport_fixed() ? viewport_origin() : offset_of(ri->parent(), *m);
        p.x += up.x;
        p.y += up.y;
        return p;
    }

    // Whether the element can be seen: not visibility: hidden, nor under opacity 0 (an overlay that
    // shows only when a menu opens is no place for the remote).
    bool shown(lxb_dom_node_t *node) const {
        auto it = el_of_.find(node);
        if (it == el_of_.end()) return false;
        if (it->second->css().get_visibility() != litehtml::visibility_visible) return false;
        for (litehtml::element::ptr e = it->second; e; e = e->parent())
            if (e->css().get_opacity() <= 0.01f) return false;
        return true;
    }

    // An iframe's document box (inside its border and padding), in this document.
    bool frame_box(lxb_dom_node_t *node, double out[4], Placements *memo = nullptr) {
        double r[4];
        if (!rect_of(node, r, memo)) return false;
        auto ri = el_of_.find(node)->second->get_render_item();
        const auto &bd = ri->get_borders();
        const auto &pd = ri->get_paddings();
        const double l = bd.left + pd.left, t = bd.top + pd.top, rt = bd.right + pd.right, b = bd.bottom + pd.bottom;
        out[0] = r[0] + l;
        out[1] = r[1] + t;
        out[2] = std::max(0.0, r[2] - l - rt);
        out[3] = std::max(0.0, r[3] - t - b);
        return true;
    }

    // The node's border box in the document: where it is now, or with a memo where it is in the flow (anchor()
    // then says what sticky box moves it).
    bool rect_of(lxb_dom_node_t *node, double out[4], Placements *memo = nullptr) {
        auto it = el_of_.find(node);
        if (it == el_of_.end()) return false;
        auto main_ri = it->second->get_render_item();
        if (!main_ri) return false;  // display: none
        litehtml::position p = placement(main_ri, memo);  // the content box
        p += main_ri->get_paddings();
        p += main_ri->get_borders();
        // An inline element's box is its line boxes (relative to its parent's position): their union.
        if (auto ri = it->second->get_render_item()) {
            bool any = false;
            litehtml::position u;
            ri->for_inline_boxes([&](const litehtml::position &b, bool, bool) {
                if (static_cast<float>(b.width) <= 0 && static_cast<float>(b.height) <= 0) return true;
                if (!any) {
                    u = b;
                    any = true;
                } else {
                    const auto r = std::max(u.right(), b.right()), btm = std::max(u.bottom(), b.bottom());
                    u.x = std::min(u.x, b.x);
                    u.y = std::min(u.y, b.y);
                    u.width = r - u.x;
                    u.height = btm - u.y;
                }
                return true;
            });
            if (any) {
                litehtml::position base;
                if (auto parent = ri->parent()) base = placement(parent, memo);
                p = litehtml::position(base.x + u.x, base.y + u.y, u.width, u.height);
            }
        }
        const Shift s = memo == nullptr && !stick_of_.empty() ? page_.shift_now(anchor(node).stick) : Shift{};
        out[0] = p.x + s.x;
        out[1] = p.y + s.y;
        out[2] = p.width;
        out[3] = p.height;
        return true;
    }

    // rect_of's box as transforms of it and of what it is in turn and scale it: what bounds it then.
    void shape_rect(lxb_dom_node_t *node, double r[4]) {
        const auto it = el_of_.find(node);
        if (it == el_of_.end()) return;
        std::array<litehtml::pointF, 4> at;
        bool any = false;
        for (auto ri = it->second->get_render_item(); ri; ri = ri->is_viewport_fixed() ? nullptr : ri->parent()) {
            std::array<float, 8> m;
            if (!ri->shape_matrix(m)) continue;
            if (!any)
                for (size_t i = 0; i < 4; ++i) at[i] = litehtml::pointF(static_cast<float>(r[0] + (i & 1 ? r[2] : 0)), static_cast<float>(r[1] + (i & 2 ? r[3] : 0)));
            any = true;
            const litehtml::position p = ri->get_placement();
            const float ox = p.x + m[4], oy = p.y + m[5];
            for (auto &q : at) {
                const float x = q.x - ox, y = q.y - oy;
                q.x = ox + m[0] * x + m[2] * y + m[6], q.y = oy + m[1] * x + m[3] * y + m[7];
            }
        }
        if (!any) return;
        const auto [x0, x1] = std::minmax({at[0].x, at[1].x, at[2].x, at[3].x});
        const auto [y0, y1] = std::minmax({at[0].y, at[1].y, at[2].y, at[3].y});
        r[0] = x0, r[1] = y0, r[2] = x1 - x0, r[3] = y1 - y0;
    }

    // For rect_of's node: its borders and the size of what is in it.
    // getComputedStyle: sizes in pixels where the element has a box, as its styles say where it has none.
    // Scripts read an element's one by one: they are kept until another is asked or something changed.
    const std::vector<std::pair<std::string, std::string>> &computed_style(lxb_dom_node_t *node, int pseudo) {
        if (computed_node_ != node || computed_at_ != looks_version_ || computed_pseudo_ != pseudo) {
            computed_ = make_computed_style(node, pseudo);
            computed_pseudo_ = pseudo;
            computed_node_ = node;
            computed_at_ = looks_version_;
        }
        return computed_;
    }
    std::vector<std::pair<std::string, std::string>> make_computed_style(lxb_dom_node_t *node, int pseudo) const {
        std::vector<std::pair<std::string, std::string>> out;
        const auto found = el_of_.find(node);
        litehtml::element::ptr el = found != el_of_.end() ? found->second : nullptr;
        if (!el) {  // a shape in an inline <svg>
            const auto shape = shape_els_.find(node);
            if (shape == shape_els_.end() || !(el = shape->second.lock())) return out;
        }
        if (pseudo != 0) {  // 1: ::before, 2: ::after
            const auto &in = el->children();
            const auto one = in.empty() ? nullptr : pseudo == 1 ? in.front() : in.back();
            if (one == nullptr || one->tag() != (pseudo == 1 ? litehtml::__tag_before_ : litehtml::__tag_after_)) return {{"content", "none"}, {"display", "inline"}, {"width", "auto"}, {"height", "auto"}};
            el = one;
        }
        const litehtml::css_properties &c = el->css();
        const auto ri = el->get_render_item();
        auto number = [](double v) {
            char s[32];
            std::snprintf(s, sizeof s, "%.4f", v);
            std::string t = s;
            t.erase(t.find_last_not_of('0') + 1);
            if (t.back() == '.') t.pop_back();
            return t == "-0" ? std::string("0") : t;
        };
        auto px = [&](double v) { return number(v) + "px"; };
        auto set = [&](const char *name, std::string v) { out.emplace_back(name, std::move(v)); };
        auto word = [](const auto &names, auto v) { return static_cast<size_t>(v) < std::size(names) ? std::string(names[static_cast<size_t>(v)]) : std::string(); };
        const litehtml::web_color text = c.get_color();
        auto color = [&](litehtml::web_color v) {
            if (v.is_current_color) v = text;
            const std::string rgb = std::to_string(v.red) + ", " + std::to_string(v.green) + ", " + std::to_string(v.blue);
            if (v.alpha == 255) return "rgb(" + rgb + ")";
            const double two = std::round(v.alpha / 255.0 * 100) / 100;  // as few digits as say the same
            return "rgba(" + rgb + ", " + number(std::lround(two * 255) == v.alpha ? two : std::round(v.alpha / 255.0 * 1000) / 1000) + ")";
        };
        auto length = [&](const litehtml::css_length &l, const char *word_for_none) {
            if (l.is_predefined()) return std::string(word_for_none);
            if (double share, pixels; l.is_expression() && l.sum_of(share, pixels)) return pixels < 0 ? "calc(" + number(share) + "% - " + px(-pixels) + ")" : "calc(" + number(share) + "% + " + px(pixels) + ")";
            if (l.units() == litehtml::css_units_percentage) return number(l.val()) + "%";
            return px(l.val());
        };
        const bool boxed = ri != nullptr && c.get_display() != litehtml::display_inline && c.get_display() != litehtml::display_none;
        // Pictures are inline on the web; here their box is an inline-block's.
        const bool picture = node->local_name == LXB_TAG_IMG || node->local_name == LXB_TAG_VIDEO || node->local_name == LXB_TAG_IFRAME || node->local_name == LXB_TAG_CANVAS || node->local_name == LXB_TAG_SVG;
        set("display", c.is_flow_root() && c.get_display() == litehtml::display_block ? "flow-root" : picture && c.get_display() == litehtml::display_inline_block ? "inline" : word(litehtml::style_display_strings, c.get_display()));
        const auto up_el = el->parent();
        const auto up_display = up_el ? up_el->css().get_display() : litehtml::display_block;
        const bool item = up_display == litehtml::display_flex || up_display == litehtml::display_inline_flex || up_display == litehtml::display_grid || up_display == litehtml::display_inline_grid;
        const char *least = item ? "auto" : "0px";
        set("visibility", word(litehtml::visibility_strings, c.get_visibility()));
        set("pointer-events", c.takes_pointer() ? "auto" : "none");
        set("position", word(litehtml::element_position_strings, c.get_position()));
        set("float", word(litehtml::element_float_strings, c.get_float()));
        set("clear", word(litehtml::element_clear_strings, c.get_clear()));
        set("box-sizing", word(litehtml::box_sizing_strings, c.get_box_sizing()));
        set("overflow-x", word(litehtml::overflow_strings, c.get_overflow_x()));
        set("overflow-y", word(litehtml::overflow_strings, c.get_overflow_y()));
        set("overflow", out[out.size() - 2].second == out.back().second ? out.back().second : out[out.size() - 2].second + " " + out.back().second);
        set("opacity", number(std::round(c.get_opacity() * 1e6) / 1e6));
        set("order", std::to_string(c.get_order()));
        double w = 0, h = 0;
        if (boxed) {
            const auto &bd = ri->get_borders();
            const auto &pd = ri->get_paddings();
            w = static_cast<double>(ri->pos().width);
            h = static_cast<double>(ri->pos().height);
            if (c.get_box_sizing() == litehtml::box_sizing_border_box) {
                w += static_cast<double>(bd.left + bd.right + pd.left + pd.right);
                h += static_cast<double>(bd.top + bd.bottom + pd.top + pd.bottom);
            }
        }
        set("width", boxed ? px(w) : length(c.get_width(), "auto"));
        set("height", boxed ? px(h) : length(c.get_height(), "auto"));
        set("min-width", length(c.get_min_width(), least));
        set("min-height", length(c.get_min_height(), least));
        set("max-width", length(c.get_max_width(), "none"));
        set("max-height", length(c.get_max_height(), "none"));
        const char *sides[] = {"top", "right", "bottom", "left"};
        auto four = [&](const std::string &prefix, const std::string &suffix, const std::array<std::string, 4> &v, const char *together) {
            for (int i = 0; i < 4; ++i) out.emplace_back(prefix + sides[i] + suffix, v[static_cast<size_t>(i)]);
            std::string all = v[0];
            if (v[1] != v[3]) all += " " + v[1] + " " + v[2] + " " + v[3];
            else if (v[0] != v[2]) all += " " + v[1] + " " + v[2];
            else if (v[0] != v[1]) all += " " + v[1];
            set(together, all);
        };
        const auto &m = c.get_margins();
        const auto &p = c.get_padding();
        const auto &b = c.get_borders();
        if (ri != nullptr) {
            const auto &um = ri->get_margins();
            const auto &up = ri->get_paddings();
            // As declared, not as they collapsed; what auto and percentages came to is in the box.
            auto used = [&](const litehtml::css_length &l, double v) { return l.is_predefined() || l.units() == litehtml::css_units_percentage || l.is_expression() ? px(v) : px(l.val()); };
            four("margin-", "", {used(m.top, um.top), used(m.right, um.right), used(m.bottom, um.bottom), used(m.left, um.left)}, "margin");
            four("padding-", "", {px(up.top), px(up.right), px(up.bottom), px(up.left)}, "padding");
        } else {
            four("margin-", "", {length(m.top, "auto"), length(m.right, "auto"), length(m.bottom, "auto"), length(m.left, "auto")}, "margin");
            four("padding-", "", {length(p.top, "0px"), length(p.right, "0px"), length(p.bottom, "0px"), length(p.left, "0px")}, "padding");
        }
        auto line = [&](const litehtml::css_border &x) { return x.style == litehtml::border_style_none || x.style == litehtml::border_style_hidden ? std::string("0px") : px(x.width.val()); };
        auto style = [&](const litehtml::css_border &x) { return word(litehtml::border_style_strings, x.style); };
        four("border-", "-width", {line(b.top), line(b.right), line(b.bottom), line(b.left)}, "border-width");
        four("border-", "-style", {style(b.top), style(b.right), style(b.bottom), style(b.left)}, "border-style");
        four("border-", "-color", {color(b.top.color), color(b.right.color), color(b.bottom.color), color(b.left.color)}, "border-color");
        {
            const auto &r = b.radius;
            const std::array<std::pair<std::string, std::string>, 4> corners{{{length(r.top_left_x, "0px"), length(r.top_left_y, "0px")}, {length(r.top_right_x, "0px"), length(r.top_right_y, "0px")},
                                                                              {length(r.bottom_right_x, "0px"), length(r.bottom_right_y, "0px")}, {length(r.bottom_left_x, "0px"), length(r.bottom_left_y, "0px")}}};
            const char *names[] = {"border-top-left-radius", "border-top-right-radius", "border-bottom-right-radius", "border-bottom-left-radius"};
            for (size_t i = 0; i < 4; ++i) set(names[i], corners[i].first == corners[i].second ? corners[i].first : corners[i].first + " " + corners[i].second);
            const auto few = [](const std::string &v0, const std::string &v1, const std::string &v2, const std::string &v3) {
                std::string all = v0;
                if (v1 != v3) all += " " + v1 + " " + v2 + " " + v3;
                else if (v0 != v2) all += " " + v1 + " " + v2;
                else if (v0 != v1) all += " " + v1;
                return all;
            };
            const std::string across = few(corners[0].first, corners[1].first, corners[2].first, corners[3].first), down = few(corners[0].second, corners[1].second, corners[2].second, corners[3].second);
            set("border-radius", across == down ? across : across + " / " + down);
        }
        {
            std::string all;
            for (const auto &s : c.get_box_shadows())
                all += (all.empty() ? "" : ", ") + color(s.color) + " " + px(s.x.val()) + " " + px(s.y.val()) + " " + px(s.blur.val()) + " " + px(s.spread.val()) + (s.inset ? " inset" : "");
            set("box-shadow", all.empty() ? "none" : all);
        }
        const auto &at = c.get_offsets();
        set("top", length(at.top, "auto"));
        set("right", length(at.right, "auto"));
        set("bottom", length(at.bottom, "auto"));
        set("left", length(at.left, "auto"));
        set("color", color(text));
        set("background-color", color(c.get_bg().m_color));
        set("outline-style", word(litehtml::border_style_strings, c.get_outline().style));
        set("outline-width", line(c.get_outline()));
        set("outline-color", color(c.get_outline().color));
        const auto &font = c.get_font_description();
        set("font-family", font.family);
        set("font-size", px(static_cast<double>(c.get_font_size())));
        set("font-weight", std::to_string(font.weight));
        set("font-style", word(litehtml::font_style_strings, font.style));
        set("letter-spacing", c.letter_spacing().is_predefined() ? "normal" : px(c.letter_spacing().val()));
        set("line-height", c.line_height().css_value.is_predefined() ? "normal" : px(static_cast<double>(c.line_height().computed_value)));
        set("text-align", c.get_text_align() == litehtml::text_align_left ? "start" : word(litehtml::text_align_strings, c.get_text_align()));
        {
            const auto &steps = c.shown_transform(), &origin = c.get_transform_origin();
            const litehtml::pixel_t w = ri ? ri->content_width() : litehtml::pixel_t(0), h = ri ? ri->content_height() : litehtml::pixel_t(0);
            constexpr size_t step = litehtml::css_properties::transform_step;
            std::array<double, 6> m{1, 0, 0, 1, 0, 0};
            for (size_t i = c.shown_transform_own(); i + step <= steps.size(); i += step) {
                const double x = static_cast<float>(steps[i].calc_percent(w)), y = static_cast<float>(steps[i + 1].calc_percent(h));
                const double sa = steps[i + 2].val(), sb = steps[i + 3].val(), sc = steps[i + 4].val(), sd = steps[i + 5].val();
                m = {m[0] * sa + m[2] * sb, m[1] * sa + m[3] * sb, m[0] * sc + m[2] * sd, m[1] * sc + m[3] * sd, m[0] * x + m[2] * y + m[4], m[1] * x + m[3] * y + m[5]};
            }
            std::string all;
            for (double v : m) all += (all.empty() ? "matrix(" : ", ") + number(std::abs(v) < 5e-7 ? 0 : v);
            set("transform", (ri || found == el_of_.end()) && steps.size() > c.shown_transform_own() ? all + ")" : "none");
            set("transform-origin", px(origin.size() == 2 ? static_cast<float>(origin[0].calc_percent(w)) : static_cast<float>(w) / 2) + " " +
                                        px(origin.size() == 2 ? static_cast<float>(origin[1].calc_percent(h)) : static_cast<float>(h) / 2));
        }
        if (node->ns == LXB_NS_SVG) paint_styles(node, color, px, number, out);
        set("text-transform", word(litehtml::text_transform_strings, c.get_text_transform()));
        set("text-indent", length(c.get_text_indent(), "0px"));
        std::string lines;
        if (font.decoration_line & litehtml::text_decoration_line_underline) lines += " underline";
        if (font.decoration_line & litehtml::text_decoration_line_overline) lines += " overline";
        if (font.decoration_line & litehtml::text_decoration_line_line_through) lines += " line-through";
        set("text-decoration-line", lines.empty() ? "none" : lines.substr(1));
        set("text-decoration", out.back().second);
        set("text-wrap", c.text_wrap_mode() == 1 ? "nowrap" : word(litehtml::text_wrap_style_strings, c.text_wrap_style()) == "auto" ? "wrap" : word(litehtml::text_wrap_style_strings, c.text_wrap_style()));
        set("white-space", word(litehtml::white_space_strings, c.get_white_space()));
        {
            const auto &shape = c.get_clip_path();
            const auto &v = shape.lengths;
            const auto at = [&](size_t i) { return length(v[i], ""); };
            const auto four = [&](size_t i) {
                const std::string a = at(i), b = at(i + 1), d = at(i + 2), e = at(i + 3);
                return b != e ? a + " " + b + " " + d + " " + e : a != d ? a + " " + b + " " + d : a != b ? a + " " + b : a;
            };
            const auto radius = [&](size_t i) { return !v[i].is_predefined() ? at(i) : v[i].predef() == litehtml::clip_shape::closest_side ? std::string("closest-side") : std::string("farthest-side"); };
            const auto where = [&](size_t i) { return shape.placed ? (radius(0) == "closest-side" && (i == 1 || radius(1) == "closest-side") ? "at " : " at ") + at(i) + " " + at(i + 1) : std::string(); };
            const std::string rule = shape.even_odd ? "evenodd, " : "";
            std::string all;
            switch (shape.kind) {
                case litehtml::clip_shape::none: all = "none"; break;
                case litehtml::clip_shape::box: break;
                case litehtml::clip_shape::inset:
                    all = "inset(" + four(0);
                    if (v.size() == 12)
                        if (const std::string across = four(4), down = four(8); across != "0px" || down != "0px") all += " round " + (across == down ? across : across + " / " + down);
                    all += ")";
                    break;
                case litehtml::clip_shape::circle: all = "circle(" + (radius(0) == "closest-side" ? "" : radius(0)) + where(1) + ")"; break;
                case litehtml::clip_shape::ellipse: {
                    const std::string both = radius(0) + " " + radius(1);
                    all = "ellipse(" + (both == "closest-side closest-side" ? "" : both) + where(2) + ")";
                    break;
                }
                case litehtml::clip_shape::polygon:
                    for (size_t i = 0; i + 1 < v.size(); i += 2) all += (i > 0 ? ", " : "") + at(i) + " " + at(i + 1);
                    all = "polygon(" + rule + all + ")";
                    break;
                case litehtml::clip_shape::path: all = "path(" + rule + "\"" + shape.text + "\")"; break;
                case litehtml::clip_shape::url: all = "url(\"" + shape.text + "\")"; break;
            }
            static const char *const boxes[] = {"", "padding-box", "content-box", "margin-box", "fill-box", "stroke-box", "view-box"};
            set("filter", c.get_filter().empty() ? "none" : c.get_filter());
            set("backdrop-filter", c.get_backdrop_filter().empty() ? "none" : c.get_backdrop_filter());
            set("mix-blend-mode", c.get_blend().empty() ? "normal" : c.get_blend());
            set("isolation", c.isolated() ? "isolate" : "auto");
            const std::string box = shape.kind == litehtml::clip_shape::box && shape.of == litehtml::clip_shape::border ? "border-box" : boxes[shape.of];
            set("clip-path", all.empty() ? box : box.empty() ? all : all + " " + box);
        }
        set("object-fit", word(litehtml::object_fit_strings, c.get_object_fit()));
        {
            const auto type = word(litehtml::container_type_strings, c.get_container_type());
            const std::string names = c.container_names().empty() ? "none" : c.container_names();
            set("container-type", type);
            set("container-name", names);
            set("container", type == "normal" ? names : names + " / " + type);
        }
        set("content", pseudo == 0 ? "normal" : c.get_content().empty() ? "none" : c.get_content());
        set("text-overflow", c.ellipsis() ? "ellipsis" : "clip");
        set("overflow-wrap", word(litehtml::overflow_wrap_strings, c.overflow_wrap()));
        set("word-break", word(litehtml::word_break_strings, c.word_break()));
        set("-webkit-line-clamp", c.line_clamp() > 0 ? std::to_string(c.line_clamp()) : "none");
        set("vertical-align", word(litehtml::vertical_align_strings, c.get_vertical_align()));
        set("direction", word(litehtml::css_direction_strings, c.get_direction()));
        set("cursor", c.get_cursor().empty() ? "auto" : c.get_cursor());
        set("flex-direction", word(litehtml::flex_direction_strings, c.get_flex_direction()));
        set("flex-wrap", word(litehtml::flex_wrap_strings, c.get_flex_wrap()));
        set("flex-grow", number(c.get_flex_grow()));
        set("flex-shrink", number(c.get_flex_shrink()));
        set("flex-basis", item ? length(c.get_flex_basis(), "auto") : "auto");
        set("z-index", c.get_z_index() != 0 ? std::to_string(c.get_z_index()) : "auto");
        set("column-gap", length(c.get_column_gap(), "normal"));
        set("row-gap", length(c.get_row_gap(), "normal"));
        set("list-style-type", word(litehtml::list_style_type_strings, c.get_list_style_type()));
        set("table-layout", word(litehtml::table_layout_strings, c.get_table_layout()));
        set("border-collapse", word(litehtml::border_collapse_strings, c.get_border_collapse()));
        return out;
    }
    // How shapes are painted: what the nearest around says of it, in a style or an attribute.
    template <class Colour, class Px, class Number>
    void paint_styles(lxb_dom_node_t *node, Colour color, Px px, Number number, std::vector<std::pair<std::string, std::string>> &out) const {
        static const std::pair<const char *, const char *> kAll[] = {
            {"fill", "rgb(0, 0, 0)"}, {"stroke", "none"}, {"stroke-width", "1px"}, {"stroke-dasharray", "none"}, {"stroke-dashoffset", "0px"}, {"stroke-linecap", "butt"},
            {"stroke-linejoin", "miter"}, {"stroke-miterlimit", "4"}, {"fill-opacity", "1"}, {"stroke-opacity", "1"}, {"fill-rule", "nonzero"}};
        for (const auto &[name, nothing] : kAll) {
            std::string value = nothing;
            const auto id = litehtml::_id(name);
            for (lxb_dom_node_t *n = node; n != nullptr && n->ns == LXB_NS_SVG; n = n->parent) {
                const auto shape = shape_els_.find(n);
                const auto el = shape != shape_els_.end() ? shape->second.lock() : nullptr;
                const auto at = el_of_.find(n);
                const auto *tag = dynamic_cast<const litehtml::html_tag *>(el ? el.get() : at != el_of_.end() ? at->second.get() : nullptr);
                const litehtml::property_value *v = tag != nullptr ? tag->own_style().find_property(id) : nullptr;
                litehtml::style given;
                if (v == nullptr && has_attr(n, name)) given.add(std::string(name) + ":" + attr(n, name), "", nullptr), v = given.find_property(id);
                if (v == nullptr) continue;
                if (v->is<litehtml::svg_paint>()) {
                    const auto &paint = v->get<litehtml::svg_paint>();
                    value = paint.type == litehtml::svg_paint::paint_color ? color(paint.color) : paint.type == litehtml::svg_paint::paint_none ? "none" : "url(\"" + paint.url + "\")";
                } else if (v->is<std::string>()) {
                    value = v->get<std::string>();
                    char *end = nullptr;
                    const double is = std::strtod(value.c_str(), &end);
                    if (end != value.c_str() && *end == '\0') value = std::strstr(name, "width") != nullptr || std::strstr(name, "dash") != nullptr ? px(is) : number(is);
                }
                break;
            }
            out.emplace_back(name, value);
        }
    }
    std::string custom_property(lxb_dom_node_t *node, const std::string &name) const {
        const auto found = el_of_.find(node);
        litehtml::css_token_vector value;
        return found != el_of_.end() && found->second->get_custom_property(litehtml::_id(name), value) ? litehtml::get_repr(value, 0, -1, true) : std::string();
    }
    void list_faces(std::vector<std::string> &out) const {
        for (const FaceRule &f : faces_) {
            const auto it = page_.web_fonts.find(f.source_key());
            using State = Page::Impl::WebFont::State;
            const State is = it != page_.web_fonts.end() ? it->second.state : State::None;
            out.insert(out.end(), {f.name, std::to_string(f.weight_low) + (f.weight_high != f.weight_low ? " " + std::to_string(f.weight_high) : ""), f.italic ? "italic" : "normal",
                                   is == State::Ready ? "loaded" : is == State::Loading ? "loading" : is == State::Failed ? "error" : "unloaded"});
        }
    }
    std::vector<double> line_boxes(lxb_dom_node_t *node) const {
        std::vector<double> out;
        const auto it = el_of_.find(node);
        const auto ri = it != el_of_.end() ? it->second->get_render_item() : nullptr;
        if (!ri) return out;
        double x = 1e9, y = 1e9;
        ri->for_inline_boxes([&](const litehtml::position &b, bool, bool) {
            const double w = static_cast<float>(b.width), h = static_cast<float>(b.height);
            if (w <= 0 && h <= 0) return true;
            x = std::min<double>(x, static_cast<float>(b.x)), y = std::min<double>(y, static_cast<float>(b.y));
            for (double v : {double{static_cast<float>(b.x)}, double{static_cast<float>(b.y)}, w, h}) out.push_back(v);
            return true;
        });
        for (size_t i = 0; i < out.size(); i += 4) out[i] -= x, out[i + 1] -= y;
        return out;
    }
    void measure(lxb_dom_node_t *node, Browser::Impl::LayoutBox &out) const {
        const auto &el = el_of_.find(node)->second;
        auto ri = el->get_render_item();
        const auto &bd = ri->get_borders();
        const auto &pd = ri->get_paddings();
        out.left = bd.left;
        out.top = bd.top;
        out.right = bd.right;
        out.bottom = bd.bottom;
        out.positioned = el->css().get_position() != litehtml::element_position_static;
        out.fixed = ri->is_viewport_fixed();
        out.scroll_w = std::max(0.0, out.w - out.left - out.right);
        out.scroll_h = std::max(0.0, out.h - out.top - out.bottom);
        for (const auto &c : ri->children()) {
            if (c->is_viewport_fixed() || c->skip()) continue;
            // (a text's line is as high as line-height says)
            const auto &cc = c->css();
            const float below = cc.get_display() == litehtml::display_inline_text ? std::max(0.0f, static_cast<float>(cc.line_height().computed_value - cc.get_font_metrics().height) / 2) : 0.0f;
            out.scroll_w = std::max<double>(out.scroll_w, pd.left + c->bounds().right());
            const bool in_flow = !litehtml::is_one_of(c->css().get_position(), litehtml::element_position_absolute, litehtml::element_position_fixed);
            out.scroll_h = std::max<double>(out.scroll_h, pd.top + c->bounds().bottom() + below + (in_flow ? static_cast<float>(pd.bottom) : 0.0f));
        }
        if (ri->uses_overflow_scroll_view()) {  // as far as it scrolls, to agree with scrollTop
            const float x = ri->get_scroll_left(), y = ri->get_scroll_top();
            const float most_x = ri->h_scroll(1e7f), most_y = ri->v_scroll(1e7f);
            ri->h_scroll(-most_x);
            ri->v_scroll(-most_y);
            out.scroll_w = std::max(0.0, out.w - out.left - out.right) + x + most_x;
            out.scroll_h = std::max(0.0, out.h - out.top - out.bottom) + y + most_y;
        }
        if (!ri->parent()) {  // the page itself
            out.scroll_w = width();
            out.scroll_h = height();
        }
    }

    // What the node is in that does not scroll as the page does.
    Anchor anchor(lxb_dom_node_t *node) const {
        if (fixed(node)) return {true, -1};
        auto it = el_of_.find(node);
        if (stick_of_.empty() || it == el_of_.end()) return {};
        for (auto ri = it->second->get_render_item(); ri; ri = ri->parent())
            if (auto s = stick_of_.find(ri.get()); s != stick_of_.end()) return {false, s->second};
        return {};
    }

    // Whether the node is, or is in, a box fixed to this frame's viewport: rect_of is then in the viewport.
    bool fixed(lxb_dom_node_t *node) const {
        auto it = el_of_.find(node);
        if (it == el_of_.end()) return false;
        for (auto ri = it->second->get_render_item(); ri; ri = ri->parent())
            if (ri->is_viewport_fixed()) return true;
        return false;
    }

    // --- document_container -------------------------------------------------------------------------
    litehtml::uint_ptr create_font(const litehtml::font_description &d, const litehtml::document *,
                                   litehtml::font_metrics *fm) override {
        const bool italic = d.style == litehtml::font_style_italic;
        std::string key = d.family + "|" + std::to_string(static_cast<float>(d.size)) + "|" + std::to_string(d.weight) +
                          (italic ? "|i" : "") + "|" + std::to_string(d.decoration_line) + (static_cast<float>(d.letter_spacing) != 0 ? "|s" + std::to_string(static_cast<float>(d.letter_spacing)) : "");
        std::vector<Page::Impl::FontPart> parts;
        std::string families = d.family;
        if (!faces_.empty()) {
            const auto names = family_names(d.family);
            size_t i = 0;
            for (; i < names.size(); ++i) {
                const auto rules = match_faces(faces_, names[i], d.weight, italic);
                if (rules.empty() && page_.fonts.has(names[i])) break;
                for (const FaceRule *r : rules)
                    parts.push_back({*r, std::clamp(static_cast<int>(d.weight), r->weight_low, r->weight_high), italic && !r->italic, d.weight >= 600 && r->weight_high < 600, 0});
            }
            if (!parts.empty()) {
                families.clear();
                for (; i < names.size(); ++i) families += (families.empty() ? "\"" : ",\"") + names[i] + "\"";
                key += "|" + std::to_string(faces_sig_) + "|" + std::to_string(page_.fonts_version);
            }
        }
        auto it = page_.font_index.find(key);
        size_t index;
        if (it != page_.font_index.end()) {
            index = it->second;
        } else {
            Page::Impl::FontEntry e{};
            e.size = d.size;
            e.decoration = d.decoration_line;
            e.spacing = d.letter_spacing;
            e.handle = page_.fonts.open(families, d.size, d.weight, italic, &e.info);
            e.frame = frame_;
            e.parts = std::move(parts);
            bool first = true;
            for (auto &p : e.parts) {
                FontInfo info;
                p.handle = page_.open_part(p, d.size, &info);
                if (p.handle > 0 && first && p.rule.has(' ')) {  // the lines are its height
                    e.info = info;
                    first = false;
                }
            }
            e.up = e.info.ascent;
            e.down = e.info.descent;
            // The line gap goes half above and half below, so that fonts with different ones share a baseline.
            const float gap = e.info.height - e.info.ascent - e.info.descent;
            e.info.ascent += std::floor(gap / 2);
            e.info.descent = e.info.height - e.info.ascent;
            index = page_.font_entries.size();
            page_.font_entries.push_back(e);
            page_.font_index[key] = index;
        }
        auto &e = page_.font_entries[index];
        if (fm != nullptr) {
            fm->font_size = d.size;
            fm->ascent = e.info.ascent;
            fm->descent = e.info.descent;
            fm->height = e.info.height;
            fm->x_height = e.info.x_height;
            fm->ch_width = page_.text_width(e, "0") - e.spacing;
            fm->draw_spaces = e.decoration != 0;  // underlines run under the spaces too
            fm->sub_shift = d.size / 5;
            fm->super_shift = d.size / 3;
        }
        return index + 1;
    }
    // The same for a canvas: 1 more than its place in the page's fonts.
    size_t font_for(const std::string &families, float size, int weight, bool italic) {
        litehtml::font_description d;
        d.family = families;
        d.size = size;
        d.weight = weight;
        d.style = italic ? litehtml::font_style_italic : litehtml::font_style_normal;
        d.decoration_line = 0;
        d.letter_spacing = 0;
        litehtml::font_metrics fm;
        return create_font(d, nullptr, &fm);
    }
    void delete_font(litehtml::uint_ptr) override {}
    litehtml::pixel_t text_width(const char *text, litehtml::uint_ptr font) override {
        if (font == 0 || font > page_.font_entries.size()) return 0;
        return page_.text_width(page_.font_entries[font - 1], text);
    }
    // Backgrounds that are seen through text (background-clip: text): kept as what they look like, by element.
    struct Ground {
        Box box, tile;  // where; one of its pictures
        Color color{};
        std::shared_ptr<const Image> image;
    };
    std::map<const litehtml::element *, std::vector<Ground>> grounds_;
    std::vector<Ground> *ground_made_ = nullptr;
    const std::vector<Ground> *ground_ = nullptr;
    const litehtml::element *ground_last_ = nullptr;  // whose layers came last
    uint64_t ground_time_ = 0;
    void begin_text_ground(const litehtml::element *el) override {
        if (grounds_.size() > 2000) grounds_.clear(), ground_last_ = nullptr;
        ground_made_ = &grounds_[el];
        if (ground_last_ != el || ground_time_ != page_.recording) ground_made_->clear();  // (its first layer this time)
        ground_last_ = el, ground_time_ = page_.recording;
    }
    void end_text_ground() override { ground_made_ = nullptr; }
    void on_text_ground(const litehtml::element *el) override {
        const auto it = grounds_.find(el);
        ground_ = el != nullptr && it != grounds_.end() && !it->second.empty() ? &it->second : nullptr;
    }
    // What the ground has at a point, under so much of the text's own colour.
    Color ground_at(float x, float y, Color text) const {
        float r = 0, g = 0, b = 0, a = 0;  // (premultiplied, 0..1)
        const auto over = [&](float cr, float cg, float cb, float ca) {
            r = cr * ca + r * (1 - ca), g = cg * ca + g * (1 - ca), b = cb * ca + b * (1 - ca), a = ca + a * (1 - ca);
        };
        for (const Ground &one : *ground_) {
            const float px = std::clamp(x, one.box.x, one.box.x + std::max(0.0f, one.box.w - 0.5f)), py = std::clamp(y, one.box.y, one.box.y + std::max(0.0f, one.box.h - 0.5f));
            if (!one.image || one.image->rgba.empty() || one.tile.w <= 0 || one.tile.h <= 0) {
                if (!one.image) over(one.color.r / 255.f, one.color.g / 255.f, one.color.b / 255.f, one.color.a / 255.f);
                continue;
            }
            float u = (px - one.tile.x) / one.tile.w, v = (py - one.tile.y) / one.tile.h;
            u -= std::floor(u), v -= std::floor(v);
            const int w = one.image->width, h = one.image->height, ix = std::clamp(static_cast<int>(u * static_cast<float>(w)), 0, w - 1), iy = std::clamp(static_cast<int>(v * static_cast<float>(h)), 0, h - 1);
            const uint8_t *c = &one.image->rgba[(static_cast<size_t>(iy) * static_cast<size_t>(w) + static_cast<size_t>(ix)) * 4];
            over(c[0] / 255.f, c[1] / 255.f, c[2] / 255.f, c[3] / 255.f * (one.color.a / 255.f));
        }
        over(text.r / 255.f, text.g / 255.f, text.b / 255.f, text.a / 255.f);
        const auto byte = [](float v) { return static_cast<uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255)); };
        return a <= 0 ? Color{0, 0, 0, 0} : Color{byte(r / a), byte(g / a), byte(b / a), byte(a)};
    }
    // Letter by letter, each in strips of the colours it lies on.
    void draw_text_on_ground(Page::Impl::FontEntry &e, std::string_view text, const litehtml::position &pos, Color own, const litehtml::clipping *clip) {
        const float top = static_cast<float>(pos.y), tall = static_cast<float>(pos.height), baseline = top + static_cast<float>(e.info.ascent);
        const auto apart = [](Color p, Color q) { return std::max({std::abs(p.r - q.r), std::abs(p.g - q.g), std::abs(p.b - q.b), std::abs(p.a - q.a)}); };
        for (size_t at = 0; at < text.size();) {
            const size_t from = at;
            next_char(text, at);
            const float x = static_cast<float>(pos.x) + page_.text_width(e, text.substr(0, from)), w = page_.text_width(e, text.substr(from, at - from)), my = top + tall / 2;
            const std::string_view letter = text.substr(from, at - from);
            const int across = apart(ground_at(x, my, own), ground_at(x + w, my, own)), down = apart(ground_at(x + w / 2, top, own), ground_at(x + w / 2, top + tall, own));
            const bool lines = down > across;
            const int strips = std::clamp(std::max(across, down) / 8 + 1, 1, 12);
            for (int i = 0; i < strips; ++i) {
                const float k = (static_cast<float>(i) + 0.5f) / static_cast<float>(strips);
                const Color c = lines ? ground_at(x + w / 2, top + tall * k, own) : ground_at(x + w * k, my, own);
                if (c.a == 0) continue;
                // (the outer ones go on: letters lean out of their places)
                const float lo = static_cast<float>(i) / static_cast<float>(strips), hi = static_cast<float>(i + 1) / static_cast<float>(strips);
                Box part{x - tall, top - tall, w + 2 * tall, 3 * tall};
                if (lines) part.y = i == 0 ? top - tall : std::round(top + tall * lo), part.h = (i == strips - 1 ? top + 2 * tall : std::round(top + tall * hi)) - part.y;
                else part.x = i == 0 ? x - tall : std::round(x + w * lo), part.w = (i == strips - 1 ? x + w + tall : std::round(x + w * hi)) - part.x;
                if (part.w <= 0 || part.h <= 0) continue;
                const litehtml::position only(part.x, part.y, part.w, part.h);
                push_text(e, letter, x, baseline, w, tall, c, clip, strips > 1 ? &only : nullptr);
            }
        }
    }
    void draw_text(litehtml::uint_ptr, const char *text, litehtml::uint_ptr font, litehtml::web_color color,
                   const litehtml::position &pos, const litehtml::clipping *clip) override {
        if (font == 0 || font > page_.font_entries.size()) return;
        auto &e = page_.font_entries[font - 1];
        if (ground_ != nullptr) {
            Color own = color_of(color, 1);
            draw_text_on_ground(e, text, pos, own, clip);
            return;
        }
        Op op;
        op.color = color_of(color, opacity());
        const float baseline = pos.y + e.info.ascent;
        push_text(e, text, pos.x, baseline, pos.width, pos.height, op.color, clip);
        const float thick = std::max(1.0f, e.size / 14);
        auto line = [&](float y) {
            Op l;
            l.kind = Op::Kind::Fill;
            l.box = Box{pos.x, y, pos.width, thick};
            l.color = op.color;
            push(l, clip);
        };
        if (e.decoration & litehtml::text_decoration_line_underline) line(baseline + std::max(1.0f, e.info.descent / 3));
        if (e.decoration & litehtml::text_decoration_line_line_through) line(baseline - e.info.x_height / 2);
        if (e.decoration & litehtml::text_decoration_line_overline) line(pos.y);
    }
    // A text's pieces, each in the font that has its characters.
    void push_text(Page::Impl::FontEntry &e, std::string_view text, float x, float baseline, float width, float height, Color color, const litehtml::clipping *clip, const litehtml::position *part_only = nullptr) {
        page_.each_run(e, text, [&](int part, std::string_view piece) {
            const bool whole = piece.size() == text.size();
            Op op;
            op.kind = Op::Kind::Text;
            op.font = part >= 0 ? e.parts[part].handle : e.handle;
            op.spacing = e.spacing;
            const float w = whole ? width : page_.fonts.width(op.font, piece) + e.spacing * static_cast<float>(letters_in(piece));
            op.text = piece;
            op.box = Box{x, baseline, w, height};
            op.color = color;
            x += w;
            // An icon whose font is on its way: nothing, not the box for a missing character, nor its name.
            size_t at = 0;
            const char32_t c = next_char(piece, at);
            if (part < 0 && c >= 0xE000 && c < 0xF900 && !e.parts.empty() && page_.fonts_pending > 0) return;
            if (part < 0 && page_.fonts_pending > 0 && std::any_of(e.parts.begin(), e.parts.end(), [&](const auto &p) { return p.rule.block && p.handle == 0 && p.rule.has(c); })) return;
            if (part >= 0 && e.parts[part].thicken) {
                Op again = op;
                again.box.x += std::max(0.6f, e.size / 28);
                push(again, clip, part_only);
            }
            push(op, clip, part_only);
        });
    }
    litehtml::pixel_t pt_to_px(float pt) const override { return pt * 96 / 72; }
    litehtml::pixel_t get_default_font_size() const override { return 16; }
    const char *get_default_font_name() const override { return "serif"; }

    // The arrow of a <select>: square, in the middle of the marker's box.
    void draw_combobox_marker(litehtml::uint_ptr, const litehtml::position &pos, const litehtml::web_color &color,
                              const litehtml::clipping *clip) override {
        Op op;
        op.kind = Op::Kind::Image;
        op.image = page_.arrow(color_of(color, 1));
        const Box m = box_of(pos);
        const float side = std::max(m.w, m.h);
        op.box = Box{m.x + (m.w - side) / 2, m.y + (m.h - side) / 2, side, side};
        op.color = Color{255, 255, 255, static_cast<uint8_t>(std::lround(255 * opacity()))};
        if (op.image) push(op, clip);
    }
    void draw_list_marker(litehtml::uint_ptr, const litehtml::list_marker &m, const litehtml::clipping *clip) override {
        if (m.image_id) {
            draw_image_id(*m.image_id, box_of(m.pos), clip);
            return;
        }
        Op op;
        op.color = color_of(m.color, opacity());
        switch (m.marker_type) {
            case litehtml::list_style_type_circle:
                op.kind = Op::Kind::Border;
                op.box = box_of(m.pos);
                op.width = 1;
                op.radius = m.pos.width / 2;
                push(op, clip);
                return;
            case litehtml::list_style_type_disc:
            case litehtml::list_style_type_square:
                op.kind = Op::Kind::Fill;
                op.box = box_of(m.pos);
                op.radius = m.marker_type == litehtml::list_style_type_disc ? static_cast<float>(m.pos.width) / 2 : 0.0f;
                push(op, clip);
                return;
            case litehtml::list_style_type_none: return;
            default:
                if (m.font != 0 && m.font <= page_.font_entries.size()) {
                    auto &e = page_.font_entries[m.font - 1];
                    const std::string number = list_number(m.marker_type, m.index) + ".";
                    const float w = page_.text_width(e, number);
                    push_text(e, number, m.pos.x + m.pos.width - w, m.pos.y + e.info.ascent, w, m.pos.height, op.color, clip);
                }
                return;
        }
    }

    litehtml::uint_ptr load_image(const std::string &src, const std::string &baseurl, bool) override {
        const size_t id = page_.image_id(frame_, src, baseurl);
        return id == 0 ? 0 : id;
    }
    void get_image_size(litehtml::uint_ptr id, litehtml::size &sz) override {
        sz = {};
        if (id == 0 || id > page_.images.size()) return;
        const auto &e = page_.images[id - 1];
        switch (e.kind) {
            case Page::Impl::ImageEntry::Kind::Url:
                sz = {e.natural_width, e.natural_height};
                return;
            case Page::Impl::ImageEntry::Kind::Media: {
                auto it = page_.b.media.find(e.media);
                if (it != page_.b.media.end() && it->second.state.video_width > 0) {
                    sz = {static_cast<float>(it->second.state.video_width), static_cast<float>(it->second.state.video_height)};
                } else {
                    sz = {kDefaultReplacedW, kDefaultReplacedH};
                }
                return;
            }
            case Page::Impl::ImageEntry::Kind::Frame: sz = {kDefaultReplacedW, kDefaultReplacedH}; return;
            case Page::Impl::ImageEntry::Kind::Canvas: sz = {e.width, e.height}; return;
        }
    }
    bool image_has_only_shape(litehtml::uint_ptr id) override {
        if (id == 0 || id > page_.images.size()) return false;
        const auto &e = page_.images[id - 1];
        return e.kind == Page::Impl::ImageEntry::Kind::Url && e.shape_only;
    }
    // Inline <svg>: parsed once per distinct markup (ids are shared by the page's frames and builds).
    litehtml::uint_ptr svg_load(const char *code) override {
        std::string source(code);
        auto it = page_.svg_ids.find(source);
        if (it != page_.svg_ids.end()) return it->second;
        if (page_.svgs.size() >= kMaxSvgs) return 0;  // a page making new markup without end: draw no more
        auto svg = Svg::parse(source);
        page_.svgs.push_back(svg);
        const litehtml::uint_ptr id = svg ? page_.svgs.size() : 0;
        page_.svg_ids.emplace(std::move(source), id);
        return id;
    }
    litehtml::size svg_size(litehtml::uint_ptr id) override {
        if (id == 0 || id > page_.svgs.size() || !page_.svgs[id - 1]) return {};
        const auto &s = page_.svgs[id - 1];
        return {s->width(), s->height()};
    }
    void svg_draw(litehtml::uint_ptr, litehtml::uint_ptr id, const litehtml::position &pos, const litehtml::web_color &current,
                  const litehtml::svg_paint &fill, const litehtml::clipping *clip) override {
        const float pw = static_cast<float>(pos.width), ph = static_cast<float>(pos.height);
        if (id == 0 || id > page_.svgs.size() || !page_.svgs[id - 1] || pw <= 0 || ph <= 0) return;
        const Color cur = color_of(current, 1);
        Svg::Fill mode = Svg::Fill::Keep;
        Color fc{};
        if (fill.type == litehtml::svg_paint::paint_none) {
            mode = Svg::Fill::None;
        } else if (fill.type == litehtml::svg_paint::paint_color) {
            mode = Svg::Fill::Color;
            fc = fill.color.is_current_color ? cur : color_of(fill.color, 1);
        }
        // Twice the CSS size: sharp at the 1.5x a 1280 px page is shown at on a 1920 px screen.
        std::shared_ptr<Svg> own = page_.svgs[id - 1];
        if (!own->has_view()) {
            if (page_.svgs_in_boxes.size() > 300) page_.svgs_in_boxes.clear();
            auto &in = page_.svgs_in_boxes[{id, std::lround(pw * 4), std::lround(ph * 4)}];
            if (!in && !(in = own->in_box(pw, ph))) in = own;
            own = in;
        }
        const Svg &drawing = *own;
        const int sw = static_cast<int>(std::ceil(pw * kSvgDensity)), sh = static_cast<int>(std::ceil(ph * kSvgDensity));
        std::shared_ptr<const Image> pic;
        if (Svg::text_in_mask(drawing.source())) {
            std::string how = "svg " + std::to_string(id) + " " + std::to_string(sw) + " " + std::to_string(sh) + " " + std::to_string(static_cast<int>(mode)) + " " + std::to_string(page_.fonts_version);
            for (const Color &c : {cur, fc}) how += {static_cast<char>(c.r), static_cast<char>(c.g), static_cast<char>(c.b), static_cast<char>(c.a)};
            pic = page_.change(page_.plain, how, [&] { const auto text = page_.text_source(frame_); return drawing.raster(sw, sh, cur, mode, fc, kSvgDensity, &text); });
        } else {
            pic = drawing.raster(sw, sh, cur, mode, fc, kSvgDensity);
        }
        if (!pic) return;
        if (const Svg &svg = drawing; Svg::has_text(svg.source())) {
            pic = page_.change(pic, "letters " + std::to_string(page_.fonts_version), [&] {
                return Svg::lettered(pic, svg.source(), svg.width(), svg.height(), cur, mode, fc, page_.text_source(frame_));
            });
        }
        Op op;
        op.kind = Op::Kind::Image;
        op.box = box_of(pos);
        op.color = Color{255, 255, 255, static_cast<uint8_t>(std::lround(255 * opacity()))};
        op.image = std::move(pic);
        push(std::move(op), clip);
    }

    void draw_image(litehtml::uint_ptr, const litehtml::background_layer &layer, litehtml::uint_ptr id,
                    const litehtml::clipping *clip) override {
        if (id == 0 || id > page_.images.size()) return;
        if (ground_made_ != nullptr) {
            const Box o = box_of(layer.origin_box);
            const auto seen = page_.pixels(id - 1, o.w, o.h);
            if (seen && !seen->rgba.empty()) ground_made_->push_back({box_of(layer.border_box), o, Color{255, 255, 255, static_cast<uint8_t>(std::lround(255 * opacity()))}, seen});
            return;
        }
        const auto kind = page_.images[id - 1].kind;
        if (kind != Page::Impl::ImageEntry::Kind::Url || layer.repeat == litehtml::background_repeat_no_repeat) {
            const RoundBox own = round_of(layer.border_box, layer.border_radius);
            draw_image_id(id, box_of(layer.origin_box), clip, &layer.clip_box, &own);
            return;
        }
        // Tiled backgrounds, within the clip box.
        if (page_.images[id - 1].natural_width <= 0) return;
        const Box o = box_of(layer.origin_box);
        Box area = box_of(layer.clip_box);
        if (o.w <= 0 || o.h <= 0) return;
        const bool rx = layer.repeat == litehtml::background_repeat_repeat || layer.repeat == litehtml::background_repeat_repeat_x;
        const bool ry = layer.repeat == litehtml::background_repeat_repeat || layer.repeat == litehtml::background_repeat_repeat_y;
        float x0 = o.x, y0 = o.y;
        if (rx) x0 -= std::ceil((o.x - area.x) / o.w) * o.w;
        if (ry) y0 -= std::ceil((o.y - area.y) / o.h) * o.h;
        int tiles = 0;
        for (float y = y0; y < (ry ? area.y + area.h : y0 + 1); y += o.h) {
            for (float x = x0; x < (rx ? area.x + area.w : x0 + 1); x += o.w) {
                if (++tiles > 400) return;
                draw_image_id(id, Box{x, y, o.w, o.h}, clip, &layer.clip_box);
            }
        }
    }
    void draw_solid_fill(litehtml::uint_ptr, const litehtml::background_layer &layer, const litehtml::web_color &color,
                         const litehtml::clipping *clip) override {
        if (ground_made_ != nullptr) {
            ground_made_->push_back({box_of(layer.border_box), {}, color_of(color, opacity()), nullptr});
            return;
        }
        if (layer.is_root) background_ = color_of(color, 1);
        Op op;
        op.kind = Op::Kind::Fill;
        op.box = box_of(layer.border_box);
        op.color = color_of(color, opacity());
        const RoundBox own = round_of(layer.border_box, layer.border_radius);
        const bool same = std::all_of(own.r.begin(), own.r.end(), [&](float v) { return std::fabs(v - own.r[0]) < 0.6f; });
        if (same) op.radius = own.r[0];
        push(op, clip, &layer.clip_box, same ? nullptr : &own);
    }
    void draw_linear_gradient(litehtml::uint_ptr, const litehtml::background_layer &layer,
                              const litehtml::background_layer::linear_gradient &g, const litehtml::clipping *clip) override {
        const Box b = box_of(layer.border_box);
        draw_gradient(Gradient::Linear, g, {g.start.x - b.x, g.start.y - b.y, g.end.x - b.x, g.end.y - b.y}, layer, clip);
    }
    void draw_radial_gradient(litehtml::uint_ptr, const litehtml::background_layer &layer,
                              const litehtml::background_layer::radial_gradient &g, const litehtml::clipping *clip) override {
        const Box b = box_of(layer.border_box);
        draw_gradient(Gradient::Radial, g, {g.position.x - b.x, g.position.y - b.y, g.radius.x, g.radius.y}, layer, clip);
    }
    void draw_conic_gradient(litehtml::uint_ptr, const litehtml::background_layer &layer,
                             const litehtml::background_layer::conic_gradient &g, const litehtml::clipping *clip) override {
        const Box b = box_of(layer.border_box);
        draw_gradient(Gradient::Conic, g, {g.position.x - b.x, g.position.y - b.y, g.angle, 0}, layer, clip);
    }
    // A picture of it, with the box's round corners: as large as it is drawn where it has edges, else smaller, as
    // nothing in it is fine; one pixel wide where it runs straight up or across.
    enum class Gradient { Linear, Radial, Conic };
    void draw_gradient(Gradient kind, const litehtml::background_layer::gradient_base &g, std::array<float, 4> at,
                       const litehtml::background_layer &layer, const litehtml::clipping *clip) {
        const Box b = box_of(layer.border_box), o = box_of(layer.origin_box);
        if (out_ == nullptr || b.w <= 0 || b.h <= 0) return;
        Op op;
        op.kind = Op::Kind::Image;
        op.color = Color{255, 255, 255, static_cast<uint8_t>(std::lround(255 * opacity()))};
        // background-size: a picture of that size, again and again or once
        if (o.w > 0 && o.h > 0 && (std::abs(b.w - o.w) > 2.5f || std::abs(b.h - o.h) > 2.5f || std::abs(b.x - o.x) > 2.5f || std::abs(b.y - o.y) > 2.5f)) {
            op.image = gradient_picture(kind, g, {at[0] + b.x - o.x, at[1] + b.y - o.y, kind == Gradient::Linear ? at[2] + b.x - o.x : at[2], kind == Gradient::Linear ? at[3] + b.y - o.y : at[3]}, o, {});
            if (!op.image) return;
            if (ground_made_ != nullptr) {
                ground_made_->push_back({b, o, op.color, op.image});
                return;
            }
            const RoundBox own = round_of(layer.border_box, layer.border_radius);
            const bool cornered = std::any_of(own.r.begin(), own.r.end(), [](float r) { return r > 0.5f; });
            for (const Box &tile : tiles_of(o, box_of(layer.clip_box), layer.repeat)) {
                op.box = tile;
                push(op, clip, &layer.clip_box, cornered ? &own : nullptr);
            }
            return;
        }
        op.box = b;
        // (the corners of a large one are cut from it as it is drawn: they are sharp then)
        const RoundBox own = round_of(layer.border_box, layer.border_radius);
        const bool apart = b.h > 1024 && std::any_of(own.r.begin(), own.r.end(), [](float r) { return r > 0.5f; });
        op.image = gradient_picture(kind, g, at, b, ground_made_ != nullptr || apart ? litehtml::border_radiuses{} : layer.border_radius);
        if (ground_made_ != nullptr) {
            if (op.image) ground_made_->push_back({b, b, op.color, op.image});
            return;
        }
        if (op.image) push(op, clip, &layer.clip_box, apart ? &own : nullptr);
    }
    // Where the picture at `o` is again and again within `area`.
    static std::vector<Box> tiles_of(const Box &o, const Box &area, litehtml::background_repeat repeat) {
        const bool rx = repeat == litehtml::background_repeat_repeat || repeat == litehtml::background_repeat_repeat_x;
        const bool ry = repeat == litehtml::background_repeat_repeat || repeat == litehtml::background_repeat_repeat_y;
        const float x0 = rx ? o.x - std::ceil((o.x - area.x) / o.w) * o.w : o.x, y0 = ry ? o.y - std::ceil((o.y - area.y) / o.h) * o.h : o.y;
        std::vector<Box> all;
        for (float y = y0; y < (ry ? area.y + area.h : y0 + 1); y += o.h)
            for (float x = x0; x < (rx ? area.x + area.w : x0 + 1); x += o.w) {
                if (all.size() >= 1500) return all;
                all.push_back(Box{x, y, o.w, o.h});
            }
        return all;
    }
    std::shared_ptr<const Image> gradient_picture(Gradient kind, const litehtml::background_layer::gradient_base &g, std::array<float, 4> at, const Box &b,
                                                  const litehtml::border_radiuses &rd) {
        const auto &pts = g.color_points;
        if (pts.empty() || b.w <= 0 || b.h <= 0) return nullptr;
        const std::array<float, 8> round{rd.top_left_x, rd.top_left_y, rd.top_right_x, rd.top_right_y, rd.bottom_right_x, rd.bottom_right_y, rd.bottom_left_x, rd.bottom_left_y};
        const bool cornered = std::any_of(round.begin(), round.end(), [](float r) { return r > 0.5f; });
        bool sharp = cornered;
        for (size_t i = 1; i < pts.size(); ++i) sharp = sharp || (pts[i].offset - pts[i - 1].offset < 0.02f && pts[i].offset > 0 && pts[i].offset < 1);
        const float dx = at[2] - at[0], dy = at[3] - at[1];
        const bool down = kind == Gradient::Linear && !cornered && std::abs(dx) < 0.01f, across = kind == Gradient::Linear && !cornered && std::abs(dy) < 0.01f;
        const float most = sharp || down || across ? 1600.f : 480.f, scale = std::min(kSvgDensity, most / std::max(b.w, b.h));
        const int w = down ? 1 : std::clamp(static_cast<int>(std::ceil(b.w * scale)), 1, 1600), h = across ? 1 : std::clamp(static_cast<int>(std::ceil(b.h * scale)), 1, 1600);
        std::string key(1, static_cast<char>('0' + static_cast<int>(kind)));
        const auto add = [&key](float v) { key.append(reinterpret_cast<const char *>(&v), sizeof v); };
        for (float v : {b.w, b.h, at[0], at[1], at[2], at[3]}) add(v);
        if (cornered) for (float v : round) add(v);
        for (const auto &p : pts) add(p.offset), key += {static_cast<char>(p.color.red), static_cast<char>(p.color.green), static_cast<char>(p.color.blue), static_cast<char>(p.color.alpha)};
        if (page_.gradients.size() > 200) page_.gradients.clear();
        auto &image = page_.gradients[key];
        if (!image) {
            // Its colours along the way, mixed as they are seen (with their alpha), kept without it
            constexpr int kSteps = 2048;
            const float lo = std::min(0.0f, pts.front().offset), span = std::max(1e-6f, std::max(1.0f, pts.back().offset) - lo);
            std::vector<std::array<uint8_t, 4>> along(kSteps + 1);
            size_t s = 0;
            for (int i = 0; i <= kSteps; ++i) {
                const float t = lo + span * static_cast<float>(i) / kSteps;
                while (s < pts.size() && pts[s].offset <= t) ++s;
                const auto &p = pts[s == 0 ? 0 : s - 1], &q = pts[std::min(s, pts.size() - 1)];
                const float k = s > 0 && q.offset > p.offset ? (t - p.offset) / (q.offset - p.offset) : 0;
                const float pa = static_cast<float>(p.color.alpha) * (1 - k), qa = static_cast<float>(q.color.alpha) * k, a = pa + qa;
                const auto mix = [&](uint8_t x, uint8_t y) { return static_cast<uint8_t>(std::lround(a > 0 ? (x * pa + y * qa) / a : x)); };
                along[static_cast<size_t>(i)] = {mix(p.color.red, q.color.red), mix(p.color.green, q.color.green), mix(p.color.blue, q.color.blue), static_cast<uint8_t>(std::lround(a))};
            }
            // Where nothing shows, the colour next to it: drawing mixes neighbouring pixels
            for (int i = 1; i <= kSteps; ++i)
                if (along[i][3] == 0 && along[i - 1][3] != 0) for (int j = i; j <= kSteps && along[j][3] == 0; ++j) std::copy_n(along[i - 1].begin(), 3, along[j].begin());
            for (int i = kSteps; i-- > 0;)
                if (along[i][3] == 0 && along[i + 1][3] != 0) for (int j = i, n = 0; j >= 0 && along[j][3] == 0 && n < kSteps / 16; --j, ++n) std::copy_n(along[i + 1].begin(), 3, along[j].begin());
            auto img = std::make_shared<Image>();
            img->width = w, img->height = h;
            img->rgba.resize(static_cast<size_t>(w) * h * 4);
            const float len2 = dx * dx + dy * dy, sx = b.w / static_cast<float>(w), sy = b.h / static_cast<float>(h);
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    const float px = (static_cast<float>(x) + 0.5f) * sx, py = (static_cast<float>(y) + 0.5f) * sy, ux = px - at[0], uy = py - at[1];
                    float t;
                    if (kind == Gradient::Linear) t = len2 > 0 ? (ux * dx + uy * dy) / len2 : 1;
                    else if (kind == Gradient::Radial) t = std::hypot(ux / std::max(at[2], 1e-3f), uy / std::max(at[3], 1e-3f));
                    else t = std::atan2(ux, -uy) / 6.2831853f - at[2] / 360, t -= std::floor(t);
                    auto c = along[static_cast<size_t>(std::clamp((t - lo) / span, 0.0f, 1.0f) * kSteps + 0.5f)];
                    if (cornered) {
                        // Which corner's ellipse it is in the square of, and how much of the pixel is within
                        const bool r = px > b.w / 2, l = py > b.h / 2;
                        const size_t n = l ? (r ? 4 : 6) : (r ? 2 : 0);
                        const float rx = round[n], ry = round[n + 1], ex = rx - (r ? b.w - px : px), ey = ry - (l ? b.h - py : py);
                        if (rx > 0 && ry > 0 && ex > 0 && ey > 0) {
                            const float d = (std::hypot(ex / rx, ey / ry) - 1) * std::min(rx, ry) / sx;
                            c[3] = static_cast<uint8_t>(std::lround(static_cast<float>(c[3]) * std::clamp(0.5f - d, 0.0f, 1.0f)));
                        }
                    }
                    std::copy(c.begin(), c.end(), &img->rgba[(static_cast<size_t>(y) * w + x) * 4]);
                }
            }
            image = std::move(img);
        }
        return image;
    }
    // Nine pieces of a picture: corners, sides, and the middle if it is asked for.
    bool draw_border_image(litehtml::uint_ptr, const litehtml::border_image &how, const litehtml::clipping *clip) override {
        litehtml::mask_layer layer;
        layer.source = *how.source;
        layer.origin_box = layer.border_box = layer.clip_box = how.area;
        const Box p = box_of(how.area);
        const auto image = p.w > 0 && p.h > 0 ? mask_picture(layer) : nullptr;
        if (!image || image->width <= 0 || image->height <= 0) return false;
        const bool drawn = how.source->type != litehtml::image::type_url;  // (as large as the area)
        const float density = image->density > 0 ? image->density : 1;
        const float natural[2] = {drawn ? p.w : static_cast<float>(image->width) / density, drawn ? p.h : static_cast<float>(image->height) / density};
        std::array<float, 4> slice{}, width = how.width;
        for (size_t i = 0; i < 4; ++i) {
            slice[i] = std::clamp(how.fraction[i] ? how.slice[i] : how.slice[i] / natural[i % 2 == 0 ? 1 : 0], 0.0f, 1.0f);
            if (how.natural[i]) width[i] = slice[i] * natural[i % 2 == 0 ? 1 : 0];
        }
        const float fit = std::min({1.0f, p.w / std::max(0.01f, width[1] + width[3]), p.h / std::max(0.01f, width[0] + width[2])});
        for (float &w : width) w *= fit;
        const float xs[4] = {p.x, p.x + width[3], p.x + p.w - width[1], p.x + p.w}, ys[4] = {p.y, p.y + width[0], p.y + p.h - width[2], p.y + p.h};
        const float us[4] = {0, slice[3], 1 - slice[1], 1}, vs[4] = {0, slice[0], 1 - slice[2], 1};
        for (int j = 0; j < 3; ++j)
            for (int i = 0; i < 3; ++i) {
                if (i == 1 && j == 1 && !how.fill) continue;
                const Box to{xs[i], ys[j], xs[i + 1] - xs[i], ys[j + 1] - ys[j]}, from{us[i], vs[j], us[i + 1] - us[i], vs[j + 1] - vs[j]};
                if (to.w <= 0 || to.h <= 0 || from.w <= 0.0001f || from.h <= 0.0001f) continue;
                int across = 1, down = 1;
                const float sx = from.w * natural[0], sy = from.h * natural[1];
                if (i == 1 && how.repeat[0]) across = std::clamp(static_cast<int>(std::lround(to.w / (j == 1 ? sx : sx * to.h / sy))), 1, 200);
                if (j == 1 && how.repeat[1]) down = std::clamp(static_cast<int>(std::lround(to.h / (i == 1 ? sy : sy * to.w / sx))), 1, 200);
                for (int y = 0; y < down; ++y)
                    for (int x = 0; x < across; ++x) {
                        Op op;
                        op.kind = Op::Kind::Image;
                        op.image = image;
                        op.color = Color{255, 255, 255, static_cast<uint8_t>(std::lround(255 * opacity()))};
                        op.box = Box{to.x + to.w * static_cast<float>(x) / static_cast<float>(across), to.y + to.h * static_cast<float>(y) / static_cast<float>(down), to.w / static_cast<float>(across), to.h / static_cast<float>(down)};
                        op.uv = from;
                        push(std::move(op), clip);
                    }
            }
        return true;
    }
    void draw_borders(litehtml::uint_ptr, const litehtml::borders &bd, const litehtml::position &pos, bool,
                      const litehtml::clipping *clip) override {
        auto visible = [](const litehtml::border &b) {
            return static_cast<float>(b.width) > 0 && b.style != litehtml::border_style_none && b.style != litehtml::border_style_hidden && b.color.alpha > 0;
        };
        auto same = [](const litehtml::border &a, const litehtml::border &b) {
            return a.width == b.width && a.style == b.style && a.color.red == b.color.red && a.color.green == b.color.green &&
                   a.color.blue == b.color.blue && a.color.alpha == b.color.alpha;
        };
        const auto plain = [](const litehtml::border &b) { return !is_one_of(b.style, litehtml::border_style_dotted, litehtml::border_style_dashed, litehtml::border_style_double); };
        const Box p = box_of(pos);
        if (p.w <= 0 || p.h <= 0) return;
        // Double: two borders, each a third as wide, one in the other.
        const std::array<const litehtml::border *, 4> sides{&bd.left, &bd.top, &bd.right, &bd.bottom};
        if (std::all_of(sides.begin(), sides.end(), [&](const litehtml::border *b) { return !visible(*b) || (b->style == litehtml::border_style_double && static_cast<float>(b->width) >= 3); }) &&
            std::any_of(sides.begin(), sides.end(), [&](const litehtml::border *b) { return visible(*b); })) {
            litehtml::borders one = bd;
            std::array<float, 4> in{};  // how far in the inner one is
            size_t n = 0;
            for (litehtml::border *b : {&one.left, &one.top, &one.right, &one.bottom}) {
                const float w = visible(*b) ? static_cast<float>(b->width) : 0, line = std::round(w / 3);
                in[n++] = w - line;
                b->width = line;
                b->style = w > 0 ? litehtml::border_style_solid : litehtml::border_style_none;
            }
            draw_borders(0, one, pos, false, clip);
            litehtml::position inner = pos;
            inner.x += in[0], inner.y += in[1], inner.width -= in[0] + in[2], inner.height -= in[1] + in[3];
            const auto less = [](litehtml::pixel_t &r, float by) { r = std::max(0.0f, static_cast<float>(r) - by); };
            less(one.radius.top_left_x, in[0]), less(one.radius.bottom_left_x, in[0]), less(one.radius.top_right_x, in[2]), less(one.radius.bottom_right_x, in[2]);
            less(one.radius.top_left_y, in[1]), less(one.radius.top_right_y, in[1]), less(one.radius.bottom_left_y, in[3]), less(one.radius.bottom_right_y, in[3]);
            draw_borders(0, one, inner, false, clip);
            return;
        }
        const RoundBox rounded = round_of(pos, bd.radius);
        const bool even = std::all_of(rounded.r.begin(), rounded.r.end(), [&](float r) { return std::fabs(r - rounded.r[0]) < 0.6f; });
        if (visible(bd.top) && even && plain(bd.top) && same(bd.top, bd.left) && same(bd.top, bd.right) && same(bd.top, bd.bottom)) {
            Op op;
            op.kind = Op::Kind::Border;
            op.box = p;
            op.width = bd.top.width;
            op.radius = rounded.r[0];
            op.color = color_of(bd.top.color, opacity());
            push(op, clip);
            return;
        }
        // Each corner by itself, where two sides meet on a slant or it is round; and the sides between them.
        const auto width = [&](const litehtml::border &b) { return b.style == litehtml::border_style_none || b.style == litehtml::border_style_hidden ? 0.0f : static_cast<float>(b.width); };
        const float wt = width(bd.top), wr = width(bd.right), wb = width(bd.bottom), wl = width(bd.left);
        if (wt + wr + wb + wl <= 0) return;
        const auto &r = rounded.r;
        struct Corner { float w, h; };  // what of the sides it takes: left and right ones h, top and bottom ones w
        const auto corner = [&](const litehtml::border &across, const litehtml::border &down, float wa, float wd, float rx, float ry, bool right, bool bottom) -> Corner {
            if (wa <= 0 && wd <= 0) return {0, 0};
            const bool round = rx >= 0.6f && ry >= 0.6f;
            if (!round && (wa <= 0 || wd <= 0)) return {0, 0};
            if (!round && (!plain(across) || !plain(down))) return {0, 0};
            const Corner c{std::min(p.w, round ? std::max(rx, wd) : wd), std::min(p.h, round ? std::max(ry, wa) : wa)};
            const Color ca = visible(across) ? color_of(across.color, 1) : Color{0, 0, 0, 0}, cd = visible(down) ? color_of(down.color, 1) : Color{0, 0, 0, 0};
            if (ca.a == 0 && cd.a == 0) return c;
            Op op;
            op.box = Box{right ? p.x + p.w - c.w : p.x, bottom ? p.y + p.h - c.h : p.y, c.w, c.h};
            if (!round && ca.r == cd.r && ca.g == cd.g && ca.b == cd.b && ca.a == cd.a) {
                op.kind = Op::Kind::Fill;
                op.color = color_of(across.color, opacity());
                push(op, clip);
                return c;
            }
            op.kind = Op::Kind::Image;
            op.image = corner_picture(c.w, c.h, wa, wd, round ? rx : 0, round ? ry : 0, ca, cd, right, bottom);
            op.color = Color{255, 255, 255, static_cast<uint8_t>(std::lround(255 * opacity()))};
            push(op, clip);
            return c;
        };
        const Corner tl = corner(bd.top, bd.left, wt, wl, r[0], r[1], false, false), tr = corner(bd.top, bd.right, wt, wr, r[2], r[3], true, false);
        const Corner br = corner(bd.bottom, bd.right, wb, wr, r[4], r[5], true, true), bl = corner(bd.bottom, bd.left, wb, wl, r[6], r[7], false, true);
        const auto side = [&](const litehtml::border &b, Box at, bool lies) {
            if (!visible(b) || at.w <= 0 || at.h <= 0) return;
            Op op;
            op.color = color_of(b.color, opacity());
            const float w = lies ? at.h : at.w, length = lies ? at.w : at.h;
            const bool dots = b.style == litehtml::border_style_dotted;
            if ((dots || b.style == litehtml::border_style_dashed) && length > w * 2 && length < 8000) {
                op.kind = Op::Kind::Image;
                op.box = at;
                op.image = dash_picture(w, length, dots, lies, op.color);
                op.color = Color{255, 255, 255, op.color.a};
                push(op, clip);
                return;
            }
            op.kind = Op::Kind::Fill;
            op.box = at;
            push(op, clip);
        };
        side(bd.top, Box{p.x + tl.w, p.y, p.w - tl.w - tr.w, wt}, true);
        side(bd.bottom, Box{p.x + bl.w, p.y + p.h - wb, p.w - bl.w - br.w, wb}, true);
        side(bd.left, Box{p.x, p.y + tl.h, wl, p.h - tl.h - bl.h}, false);
        side(bd.right, Box{p.x + p.w - wr, p.y + tr.h, wr, p.h - tr.h - br.h}, false);
    }
    template <class Make>
    std::shared_ptr<const Image> shape_picture(const std::string &key, Make make) {
        if (page_.gradients.size() > 200) page_.gradients.clear();
        auto &image = page_.gradients[key];
        if (!image) image = make();
        return image;
    }
    // A corner of a border: `wa` the width of the side that goes across, `wd` of the one that goes down; the side
    // of a point is told by the slant from the outer corner to the inner one.
    std::shared_ptr<const Image> corner_picture(float w, float h, float wa, float wd, float rx, float ry, Color across, Color down, bool right, bool bottom) {
        std::string key = "corner";
        for (float v : {w, h, wa, wd, rx, ry}) key.append(reinterpret_cast<const char *>(&v), sizeof v);
        for (const Color &c : {across, down}) key += {static_cast<char>(c.r), static_cast<char>(c.g), static_cast<char>(c.b), static_cast<char>(c.a)};
        key += {static_cast<char>(right), static_cast<char>(bottom)};
        return shape_picture(key, [&] {
            const float scale = std::min(2.0f, 800 / std::max(w, h));
            auto img = std::make_shared<Image>();
            img->width = std::max(1, static_cast<int>(std::ceil(w * scale))), img->height = std::max(1, static_cast<int>(std::ceil(h * scale)));
            img->rgba.resize(static_cast<size_t>(img->width) * img->height * 4);
            const float irx = rx - wd, iry = ry - wa;
            constexpr int kSub = 4;
            for (int y = 0; y < img->height; ++y)
                for (int x = 0; x < img->width; ++x) {
                    int na = 0, nd = 0;
                    bool is_across = false;
                    for (int s = 0; s < kSub * kSub; ++s) {
                        float px = (static_cast<float>(x) + (static_cast<float>(s % kSub) + 0.5f) / kSub) * w / static_cast<float>(img->width);
                        float py = (static_cast<float>(y) + (static_cast<float>(s / kSub) + 0.5f) / kSub) * h / static_cast<float>(img->height);
                        if (right) px = w - px;
                        if (bottom) py = h - py;
                        is_across = wd <= 0 || (wa > 0 && py * wd < px * wa);
                        if (px < rx && py < ry && std::hypot((rx - px) / rx, (ry - py) / ry) > 1) continue;
                        if (px >= wd && py >= wa) {
                            if (irx <= 0 || iry <= 0 || px >= rx || py >= ry) continue;
                            if (std::hypot((rx - px) / irx, (ry - py) / iry) < 1) continue;
                        }
                        ++(is_across ? na : nd);
                    }
                    const float a = static_cast<float>(na * across.a), d = static_cast<float>(nd * down.a), all = a + d;
                    const Color &of = a > 0 || (d <= 0 && (across.a > 0 && (is_across || down.a == 0))) ? across : down;
                    uint8_t *to = &img->rgba[(static_cast<size_t>(y) * img->width + x) * 4];
                    const auto mix = [&](uint8_t m, uint8_t n, uint8_t one) { return all > 0 ? static_cast<uint8_t>(std::lround((m * a + n * d) / all)) : one; };
                    to[0] = mix(across.r, down.r, of.r), to[1] = mix(across.g, down.g, of.g), to[2] = mix(across.b, down.b, of.b);
                    to[3] = static_cast<uint8_t>(std::lround(all / (kSub * kSub)));
                }
            return img;
        });
    }
    // A side of a border in dashes or dots, as many as fit with the same gaps between them, one at each end.
    std::shared_ptr<const Image> dash_picture(float w, float length, bool dots, bool lies, Color color) {
        std::string key = "dashes";
        for (float v : {w, length}) key.append(reinterpret_cast<const char *>(&v), sizeof v);
        key += {static_cast<char>(dots), static_cast<char>(lies), static_cast<char>(color.r), static_cast<char>(color.g), static_cast<char>(color.b)};
        return shape_picture(key, [&] {
            const float on = dots ? w : w >= 3 ? w * 2 : w * 3, want = dots || w >= 3 ? w : w * 2;
            const float n = std::max(1.0f, std::floor((length + want) / (on + want))), more = (length - (n + 1) * on) / n;
            float gap = n > 1 ? (length - n * on) / (n - 1) : length;
            if (more > 0 && std::abs(more - want) <= std::abs(gap - want)) gap = more;
            const bool balls = dots && w >= 2;
            const float scale = std::min(2.0f, 4096 / length);
            const int along = std::max(1, static_cast<int>(std::ceil(length * scale))), thick = balls ? std::max(1, static_cast<int>(std::ceil(w * scale))) : 1;
            auto img = std::make_shared<Image>();
            img->width = lies ? along : thick, img->height = lies ? thick : along;
            img->rgba.resize(static_cast<size_t>(along) * thick * 4);
            for (int i = 0; i < along; ++i)
                for (int j = 0; j < thick; ++j) {
                    const float at = (static_cast<float>(i) + 0.5f) * length / static_cast<float>(along), in = std::fmod(at, on + gap);
                    float a = std::clamp((on - in) * scale + 0.5f, 0.0f, 1.0f);
                    if (balls) a = std::clamp(0.5f - (std::hypot(in - w / 2, (static_cast<float>(j) + 0.5f) * w / static_cast<float>(thick) - w / 2) - w / 2) * scale, 0.0f, 1.0f);
                    uint8_t *to = &img->rgba[(static_cast<size_t>(lies ? j : i) * img->width + (lies ? i : j)) * 4];
                    to[0] = color.r, to[1] = color.g, to[2] = color.b, to[3] = static_cast<uint8_t>(std::lround(255 * a));
                }
            return img;
        });
    }
    // CSS masks, in their commonest use: icons, a box of solid colour cut out by one mask image
    // (mask-image: url(icon.svg); background: currentColor). What an element drew between push_mask and
    // pop_mask becomes the mask image in that colour; a mask image not loaded yet hides it, as in
    // browsers. Masks of gradients or several layers, and masks over pictures: see mask_ops.
    void push_mask(litehtml::uint_ptr, const std::vector<litehtml::mask_layer> &layers) override {
        masks_.push_back({out_ != nullptr ? out_->size() : 0, layers});
    }
    void pop_mask(litehtml::uint_ptr) override {
        if (masks_.empty()) return;
        MaskScope m = std::move(masks_.back());
        masks_.pop_back();
        if (out_ == nullptr || m.start >= out_->size() || m.layers.empty()) return;
        const litehtml::mask_layer &layer = m.layers[0];
        std::vector<Op> &ops = *out_;
        if (m.layers.size() > 1 || layer.source.type != litehtml::image::type_url ||
            std::any_of(ops.begin() + static_cast<std::ptrdiff_t>(m.start), ops.end(), [](const Op &op) { return op.kind == Op::Kind::Image && !op.live; })) {
            mask_ops(m.start, m.layers);
            return;
        }
        if (!layer.source.image_id) return;
        const size_t id = *layer.source.image_id;
        std::vector<Op> fills(std::make_move_iterator(ops.begin() + static_cast<std::ptrdiff_t>(m.start)),
                              std::make_move_iterator(ops.end()));
        ops.resize(m.start);
        if (std::none_of(fills.begin(), fills.end(), [](const Op &op) { return op.kind == Op::Kind::Fill; })) {
            ops.insert(ops.end(), std::make_move_iterator(fills.begin()), std::make_move_iterator(fills.end()));
            return;  // no colour to cut out: drawn as it is
        }
        struct Rest {  // what is not a colour (a label for screen readers in an icon) is drawn as it is, after it
            std::vector<Op> &ops, &all;
            ~Rest() {
                for (Op &op : all)
                    if (op.kind != Op::Kind::Fill) ops.push_back(std::move(op));
            }
        } rest{ops, fills};
        if (id == 0 || id > page_.images.size() || page_.images[id - 1].kind != Page::Impl::ImageEntry::Kind::Url) return;
        const Box o = box_of(layer.origin_box);
        const auto mask = page_.pixels(id - 1, o.w, o.h);
        if (!mask || mask->width <= 0 || mask->height <= 0) return;  // not loaded (yet): nothing shows
        if (o.w <= 0 || o.h <= 0) return;
        Box area = layer.no_clip ? box_of(layer.border_box) : box_of(layer.clip_box);
        const bool rx = layer.repeat == litehtml::background_repeat_repeat || layer.repeat == litehtml::background_repeat_repeat_x;
        const bool ry = layer.repeat == litehtml::background_repeat_repeat || layer.repeat == litehtml::background_repeat_repeat_y;
        float x0 = o.x, y0 = o.y;
        if (rx) x0 -= std::ceil((o.x - area.x) / o.w) * o.w;
        if (ry) y0 -= std::ceil((o.y - area.y) / o.h) * o.h;
        for (const Op &fill : fills) {
            if (fill.kind != Op::Kind::Fill) continue;
            Box c = fill.box;  // the coloured box, within its own clip and the mask's painting area
            if (fill.clipped) intersect(c, fill.clip);
            intersect(c, area);
            if (c.w <= 0 || c.h <= 0) continue;
            std::shared_ptr<const Image> image = tint(mask, fill.color);
            int tiles = 0;
            for (float y = y0; y < (ry ? c.y + c.h : y0 + 1); y += o.h) {
                for (float x = x0; x < (rx ? c.x + c.w : x0 + 1); x += o.w) {
                    if (++tiles > 400) break;
                    Op op;
                    op.kind = Op::Kind::Image;
                    op.box = Box{x, y, o.w, o.h};
                    op.color = Color{255, 255, 255, fill.color.a};
                    op.image = image;
                    op.clipped = true;
                    op.clip = c;
                    ops.push_back(std::move(op));
                }
            }
        }
    }
    // clip-path: of what was drawn between push_clip_path and pop_clip_path, what is all in the shape stays as it is,
    // what is all outside goes, and the rest is drawn on a picture through it (videos and canvases, and what an upright
    // box cuts, are only clipped).
    struct Cut {
        canvas::Path path;
        bool even_odd = false;
        Box bounds{0, 0, 0, 0};
        std::vector<canvas::Path::Contour> lines;
        void ready() {
            lines = path.flatten({});
            double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
            for (const auto &line : lines)
                for (const auto &p : line.points) x0 = std::min(x0, p.x), y0 = std::min(y0, p.y), x1 = std::max(x1, p.x), y1 = std::max(y1, p.y);
            if (x1 > x0 && y1 > y0) bounds = Box{static_cast<float>(x0), static_cast<float>(y0), static_cast<float>(x1 - x0), static_cast<float>(y1 - y0)};
        }
        bool has(double x, double y) const {
            int turns = 0;
            for (const auto &line : lines)
                for (size_t i = 0; i < line.points.size(); ++i) {
                    const auto &a = line.points[i], &b = line.points[(i + 1) % line.points.size()];
                    if ((a.y <= y) == (b.y <= y)) continue;
                    if (a.x + (y - a.y) * (b.x - a.x) / (b.y - a.y) > x) turns += a.y <= y ? 1 : -1;
                }
            return even_odd ? (turns & 1) != 0 : turns != 0;
        }
        // Whether a line of it goes through a box.
        bool crosses(const Box &q) const {
            const double x0 = q.x + 0.05, y0 = q.y + 0.05, x1 = q.x + q.w - 0.05, y1 = q.y + q.h - 0.05;
            for (const auto &line : lines)
                for (size_t i = 0; i < line.points.size(); ++i) {
                    const auto &a = line.points[i], &b = line.points[(i + 1) % line.points.size()];
                    double from = 0, to = 1;
                    const auto side = [&](double d, double room) {  // Liang-Barsky
                        if (std::abs(d) < 1e-12) return room >= 0;
                        const double t = room / d;
                        if (d < 0) from = std::max(from, t);
                        else to = std::min(to, t);
                        return from <= to;
                    };
                    const double dx = b.x - a.x, dy = b.y - a.y;
                    if (side(-dx, a.x - x0) && side(dx, x1 - a.x) && side(-dy, a.y - y0) && side(dy, y1 - a.y)) return true;
                }
            return false;
        }
    };
    // The shape of a <clipPath> element: false if it is none.
    bool cut_by(const std::string &ref, const Box &box, Cut *out) const {
        if (ref.empty() || ref[0] != '#' || frame_->doc == nullptr) return false;
        lxb_dom_node_t *root = lxb_dom_interface_node(frame_->doc), *found = nullptr;
        const std::string id = ref.substr(1);
        const auto next = [](lxb_dom_node_t *n, const lxb_dom_node_t *top, bool in) {
            if (in && n->first_child != nullptr) return n->first_child;
            while (n != top && n->next == nullptr) n = n->parent;
            return n == top ? nullptr : n->next;
        };
        for (lxb_dom_node_t *n = root; n != nullptr && found == nullptr; n = next(n, root, true))
            if (n->type == LXB_DOM_NODE_TYPE_ELEMENT && tag_name(n) == "clippath" && attr(n, "id") == id) found = n;
        if (found == nullptr) return false;
        canvas::Matrix m{1, 0, 0, 1, box.x, box.y};
        if (attr(found, "clipPathUnits") == "objectBoundingBox") m = m.times({box.w, 0, 0, box.h, 0, 0});
        if (has_attr(found, "transform")) m = m.times(svg_transform(attr(found, "transform")));
        for (lxb_dom_node_t *n = found->first_child; n != nullptr; n = n->next) {
            if (n->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
            const std::string tag = tag_name(n);
            const auto num = [&](const char *name) { return static_cast<double>(std::strtof(attr(n, name).c_str(), nullptr)); };
            canvas::Path one;
            if (tag == "path") {
                one.svg(attr(n, "d"));
            } else if (tag == "rect") {
                double rx = num("rx"), ry = has_attr(n, "ry") ? num("ry") : rx;
                if (!has_attr(n, "rx")) rx = ry;
                rx = std::min(rx, num("width") / 2), ry = std::min(ry, num("height") / 2);
                if (rx > 0 && ry > 0) one.round_rect({}, num("x"), num("y"), num("width"), num("height"), {canvas::Point{rx, ry}, {rx, ry}, {rx, ry}, {rx, ry}});
                else one.rect({}, num("x"), num("y"), num("width"), num("height"));
            } else if (tag == "circle" || tag == "ellipse") {
                const bool round = tag == "circle";
                one.ellipse({}, num("cx"), num("cy"), num(round ? "r" : "rx"), num(round ? "r" : "ry"), 0, 0, 2 * 3.14159265358979, false);
            } else if (tag == "polygon" || tag == "polyline") {
                one.svg("M" + attr(n, "points") + "Z");
            } else {
                continue;
            }
            out->even_odd = out->even_odd || attr(n, "clip-rule") == "evenodd";
            out->path.add(one, has_attr(n, "transform") ? m.times(svg_transform(attr(n, "transform"))) : m);
        }
        return true;
    }
    bool make_cut(const litehtml::clip_outline &shape, Cut *out) const {
        const Box at = box_of(shape.at), box = box_of(shape.box);
        out->even_odd = shape.even_odd;
        switch (shape.kind) {
            case litehtml::clip_shape::inset: {
                const auto &c = shape.corners;
                if (at.w <= 0 || at.h <= 0) break;
                if (std::all_of(c.begin(), c.end(), [](float v) { return v <= 0; })) out->path.rect({}, at.x, at.y, at.w, at.h);
                else out->path.round_rect({}, at.x, at.y, at.w, at.h, {canvas::Point{c[0], c[1]}, {c[2], c[3]}, {c[4], c[5]}, {c[6], c[7]}});
                break;
            }
            case litehtml::clip_shape::ellipse:
                if (at.w > 0 && at.h > 0) out->path.ellipse({}, at.x + at.w / 2, at.y + at.h / 2, at.w / 2, at.h / 2, 0, 0, 2 * 3.14159265358979, false);
                break;
            case litehtml::clip_shape::polygon:
                for (const auto &p : shape.points) out->path.empty() ? out->path.move({p[0], p[1]}) : out->path.line({p[0], p[1]});
                out->path.close();
                break;
            case litehtml::clip_shape::path: {
                canvas::Path one;
                one.svg(shape.text);
                out->path.add(one, {1, 0, 0, 1, box.x, box.y});
                break;
            }
            case litehtml::clip_shape::url:
                if (!cut_by(shape.text, box, out)) return false;
                break;
            default: return false;
        }
        out->ready();
        return true;
    }
    bool in_clip_path(const litehtml::clip_outline &shape, float x, float y) override {
        Cut cut;
        return !make_cut(shape, &cut) || cut.has(x, y);
    }
    void push_clip_path(litehtml::uint_ptr, const litehtml::clip_outline &shape) override {
        cuts_.push_back({out_ != nullptr ? out_->size() : 0, shape});
    }
    void pop_clip_path(litehtml::uint_ptr) override {
        if (cuts_.empty()) return;
        const auto [start, shape] = std::move(cuts_.back());
        cuts_.pop_back();
        Cut cut;
        if (out_ == nullptr || start >= out_->size() || !make_cut(shape, &cut)) return;
        std::vector<Op> ops = take_from(start);
        if (cut.bounds.w <= 0 || cut.bounds.h <= 0) return;
        const bool upright = shape.kind == litehtml::clip_shape::inset && std::all_of(shape.corners.begin(), shape.corners.end(), [](float v) { return v <= 0; });
        const RoundBox round{cut.bounds, shape.corners};
        for (Op &op : ops) {
            Box seen = extent(op);
            if (op.clipped && !intersect(seen, op.clip)) continue;
            if (seen.w <= 0 || seen.h <= 0) continue;
            if (!cut.crosses(seen)) {
                if (cut.has(seen.x + seen.w / 2, seen.y + seen.h / 2)) out_->push_back(std::move(op));
                continue;
            }
            if (op.clipped) { if (!intersect(op.clip, cut.bounds)) continue; }
            else op.clipped = true, op.clip = cut.bounds;
            if (upright || op.kind == Op::Kind::Video || op.kind == Op::Kind::Backdrop || op.live) {
                out_->push_back(std::move(op));
                continue;
            }
            if (shape.kind == litehtml::clip_shape::inset && (op.kind == Op::Kind::Fill || op.kind == Op::Kind::Image) && op.radius <= 0) {
                cut_and_add(std::move(op), {round});
                continue;
            }
            Op made = turned({op}, {}, [](const Box &q) { return q; }, nullptr, &cut);
            if (!made.image) continue;
            made.blend = op.blend;
            made.fixed = op.fixed, made.stick = op.stick;
            out_->push_back(std::move(made));
        }
    }
    // Any mask over any drawing: colours and pictures become pictures with the mask's alpha in them; a run of
    // text or a border has the alpha of its middle.
    struct MaskPart {
        std::shared_ptr<const Image> image;  // null: nothing of it (yet)
        Box at, area;                        // one picture; where the mask is
        bool rx, ry, luminance;
        litehtml::mask_composite composite;
        float alpha(float x, float y) const {
            if (!image || x < area.x || y < area.y || x >= area.x + area.w || y >= area.y + area.h) return 0;
            float u = (x - at.x) / at.w, v = (y - at.y) / at.h;
            if (rx) u -= std::floor(u);
            if (ry) v -= std::floor(v);
            if (u < 0 || v < 0 || u >= 1 || v >= 1) return 0;
            const float px = std::clamp(u * static_cast<float>(image->width) - 0.5f, 0.0f, static_cast<float>(image->width - 1));
            const float py = std::clamp(v * static_cast<float>(image->height) - 0.5f, 0.0f, static_cast<float>(image->height - 1));
            const int x0 = static_cast<int>(px), y0 = static_cast<int>(py), x1 = std::min(x0 + 1, image->width - 1), y1 = std::min(y0 + 1, image->height - 1);
            const auto one = [&](int cx, int cy) {
                const uint8_t *c = &image->rgba[(static_cast<size_t>(cy) * image->width + cx) * 4];
                return luminance ? (0.2125f * c[0] + 0.7154f * c[1] + 0.0721f * c[2]) * c[3] / 65025.0f : c[3] / 255.0f;
            };
            const float fx = px - static_cast<float>(x0), fy = py - static_cast<float>(y0);
            return (one(x0, y0) * (1 - fx) + one(x1, y0) * fx) * (1 - fy) + (one(x0, y1) * (1 - fx) + one(x1, y1) * fx) * fy;
        }
    };
    void mask_ops(size_t start, const std::vector<litehtml::mask_layer> &layers) {
        std::vector<Op> &ops = *out_;
        std::vector<MaskPart> parts;
        std::string how = "mask";  // all that makes it, but where it is
        const auto add = [&how](float v) { how.append(reinterpret_cast<const char *>(&v), sizeof v); };
        const Box base = box_of(layers[0].border_box);
        for (const litehtml::mask_layer &layer : layers) {
            MaskPart p;
            p.at = box_of(layer.origin_box);
            p.area = box_of(layer.no_clip ? layer.border_box : layer.clip_box);
            if (layer.no_clip) p.area = {-1e9f, -1e9f, 2e9f, 2e9f};
            p.rx = layer.repeat == litehtml::background_repeat_repeat || layer.repeat == litehtml::background_repeat_repeat_x;
            p.ry = layer.repeat == litehtml::background_repeat_repeat || layer.repeat == litehtml::background_repeat_repeat_y;
            p.luminance = layer.mode == litehtml::mask_mode_luminance;
            p.composite = layer.composite;
            if (p.at.w > 0 && p.at.h > 0) p.image = mask_picture(layer);
            if (p.image && (p.image->width <= 0 || p.image->height <= 0)) p.image = nullptr;
            const Image *of = p.image.get();
            how.append(reinterpret_cast<const char *>(&of), sizeof of);
            for (float v : {p.at.x - base.x, p.at.y - base.y, p.at.w, p.at.h, layer.no_clip ? 0.0f : p.area.x - base.x, p.area.y - base.y, p.area.w, p.area.h}) add(v);
            how += {static_cast<char>(p.rx), static_cast<char>(p.ry), static_cast<char>(p.luminance), static_cast<char>(p.composite)};
            page_.masks_kept.insert(p.image);  // or its address would be another's
            parts.push_back(std::move(p));
        }
        const auto alpha = [&parts](float x, float y) {
            float below = parts.back().alpha(x, y);  // the last is at the bottom
            for (size_t i = parts.size() - 1; i-- > 0;) {
                const float a = parts[i].alpha(x, y);
                switch (parts[i].composite) {
                    case litehtml::mask_composite_intersect: below = a * below; break;
                    case litehtml::mask_composite_subtract: below = a * (1 - below); break;
                    case litehtml::mask_composite_exclude: below = a + below - 2 * a * below; break;
                    default: below = a + below - a * below;
                }
            }
            return below;
        };
        const auto dim = [](Op &op, float a) { op.color.a = static_cast<uint8_t>(std::lround(op.color.a * std::clamp(a, 0.0f, 1.0f))); };
        std::vector<Op> done;
        for (size_t i = start; i < ops.size(); ++i) {
            Op &op = ops[i];
            const Box b = op.box;
            const bool picture = op.kind == Op::Kind::Image && !op.live && op.image && op.image->width > 0;
            if (op.kind == Op::Kind::Video || op.kind == Op::Kind::Backdrop || (op.kind == Op::Kind::Image && !picture)) {
                done.push_back(std::move(op));
                continue;
            }
            if (op.kind == Op::Kind::Text) {
                float x = b.x + b.w / 2, y = b.y - b.h * 0.35f;  // its baseline is in y
                dim(op, alpha(x, y));
                if (op.color.a > 0) done.push_back(std::move(op));
                continue;
            }
            Box seen = b;
            if (op.clipped && !intersect(seen, op.clip)) continue;
            if (seen.w <= 0 || seen.h <= 0) continue;
            float least = 1, most = 0;
            for (int gy = 0; gy <= 16; ++gy)
                for (int gx = 0; gx <= 16; ++gx) {
                    const float a = alpha(seen.x + 0.01f + (seen.w - 0.02f) * static_cast<float>(gx) / 16, seen.y + 0.01f + (seen.h - 0.02f) * static_cast<float>(gy) / 16);
                    least = std::min(least, a), most = std::max(most, a);
                }
            const bool even = most - least < 0.01f && parts.size() == 1 && parts[0].at.w > 32 && parts[0].at.h > 32;
            if (even || op.kind == Op::Kind::Border) {
                dim(op, even ? most : alpha(b.x + b.w / 2, b.y + b.h / 2));
                if (op.color.a > 0) done.push_back(std::move(op));
                continue;
            }
            // A picture of what is seen of it: as fine as the screen, less so when it is large
            const float scale = std::min(1.5f, 960.0f / std::max(seen.w, seen.h));
            const int w = std::max(1, static_cast<int>(std::ceil(seen.w * scale))), h = std::max(1, static_cast<int>(std::ceil(seen.h * scale)));
            std::string key = how;
            const auto more = [&key](float v) { key.append(reinterpret_cast<const char *>(&v), sizeof v); };
            for (float v : {seen.x - base.x, seen.y - base.y, seen.w, seen.h, b.x - base.x, b.y - base.y, b.w, b.h, op.radius, op.uv.x, op.uv.y, op.uv.w, op.uv.h}) more(v);
            const Color color = op.color;
            if (!picture) key += {static_cast<char>(color.r), static_cast<char>(color.g), static_cast<char>(color.b)};
            const std::shared_ptr<const Image> source = picture ? op.image : page_.plain;
            op.image = page_.change(source, key, [&] {
                auto out = std::make_shared<Image>();
                out->width = w, out->height = h;
                out->rgba.resize(static_cast<size_t>(w) * h * 4);
                for (int y = 0; y < h; ++y)
                    for (int x = 0; x < w; ++x) {
                        const float sx = seen.x + (static_cast<float>(x) + 0.5f) * seen.w / static_cast<float>(w), sy = seen.y + (static_cast<float>(y) + 0.5f) * seen.h / static_cast<float>(h);
                        float a = alpha(sx, sy);
                        uint8_t *to = &out->rgba[(static_cast<size_t>(y) * w + x) * 4];
                        if (picture) {
                            const float u = op.uv.x + (sx - b.x) / b.w * op.uv.w, v = op.uv.y + (sy - b.y) / b.h * op.uv.h;
                            const float px = std::clamp(u * static_cast<float>(source->width) - 0.5f, 0.0f, static_cast<float>(source->width - 1));
                            const float py = std::clamp(v * static_cast<float>(source->height) - 0.5f, 0.0f, static_cast<float>(source->height - 1));
                            const int x0 = static_cast<int>(px), y0 = static_cast<int>(py), x1 = std::min(x0 + 1, source->width - 1), y1 = std::min(y0 + 1, source->height - 1);
                            const float fx = px - static_cast<float>(x0), fy = py - static_cast<float>(y0);
                            const auto at = [&](int cx, int cy) { return &source->rgba[(static_cast<size_t>(cy) * source->width + cx) * 4]; };
                            const uint8_t *c[4] = {at(x0, y0), at(x1, y0), at(x0, y1), at(x1, y1)};
                            const float k[4] = {(1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy};
                            float sum[3] = {0, 0, 0}, sa = 0;
                            for (int n = 0; n < 4; ++n) {
                                const float ka = k[n] * c[n][3];
                                sa += ka;
                                for (int j = 0; j < 3; ++j) sum[j] += ka * c[n][j];
                            }
                            for (int j = 0; j < 3; ++j) to[j] = static_cast<uint8_t>(std::lround(sa > 0 ? sum[j] / sa : 0));
                            a *= sa / 255;
                        } else {
                            to[0] = color.r, to[1] = color.g, to[2] = color.b;
                            if (op.radius > 0) {
                                const float r = std::min({op.radius, b.w / 2, b.h / 2});
                                const float ex = std::max({b.x + r - sx, sx - (b.x + b.w - r), 0.0f}), ey = std::max({b.y + r - sy, sy - (b.y + b.h - r), 0.0f});
                                if (ex > 0 && ey > 0) a *= std::clamp(0.5f - (std::hypot(ex, ey) - r) * scale, 0.0f, 1.0f);
                            }
                        }
                        to[3] = static_cast<uint8_t>(std::lround(255 * std::clamp(a, 0.0f, 1.0f)));
                    }
                return out;
            });
            op.kind = Op::Kind::Image;
            if (!picture) op.color = Color{255, 255, 255, color.a};
            op.box = seen;
            op.uv = Op{}.uv;
            op.radius = 0;
            done.push_back(std::move(op));
        }
        ops.resize(start);
        ops.insert(ops.end(), std::make_move_iterator(done.begin()), std::make_move_iterator(done.end()));
    }
    std::shared_ptr<const Image> mask_picture(const litehtml::mask_layer &layer) {
        const Box o = box_of(layer.origin_box);
        if (layer.source.type == litehtml::image::type_url) {
            if (!layer.source.image_id) return nullptr;
            const size_t id = *layer.source.image_id;
            if (id == 0 || id > page_.images.size() || page_.images[id - 1].kind != Page::Impl::ImageEntry::Kind::Url) return nullptr;
            return page_.pixels(id - 1, o.w, o.h);
        }
        if (layer.source.type != litehtml::image::type_gradient) return nullptr;
        litehtml::background of;
        of.m_image = {layer.source};
        litehtml::background_layer at;
        at.border_box = at.clip_box = at.origin_box = layer.origin_box;
        if (const auto g = of.get_linear_gradient_layer(0, at)) return gradient_picture(Gradient::Linear, *g, {g->start.x - o.x, g->start.y - o.y, g->end.x - o.x, g->end.y - o.y}, o, {});
        if (const auto g = of.get_radial_gradient_layer(0, at)) return gradient_picture(Gradient::Radial, *g, {g->position.x - o.x, g->position.y - o.y, g->radius.x, g->radius.y}, o, {});
        if (const auto g = of.get_conic_gradient_layer(0, at)) return gradient_picture(Gradient::Conic, *g, {g->position.x - o.x, g->position.y - o.y, g->angle, 0}, o, {});
        return nullptr;
    }
    // transform: what was drawn between push_transform and pop_transform is scaled as it is when it is only that, else
    // drawn on a bitmap, turned (videos and canvases keep their boxes' bounds).
    void push_transform(litehtml::uint_ptr, const std::array<float, 8> &matrix, const std::array<const litehtml::clipping *, 4> &outer) override {
        shapes_.push_back({out_ != nullptr ? out_->size() : 0, matrix, outer, frame_clip_});
    }
    void pop_transform(litehtml::uint_ptr) override {
        if (shapes_.empty()) return;
        const Shape s = shapes_.back();
        shapes_.pop_back();
        if (out_ == nullptr || s.start >= out_->size()) return;
        shape(s, take_from(s.start));
    }
    std::vector<Op> take_from(size_t start) {
        std::vector<Op> ops(std::make_move_iterator(out_->begin() + static_cast<std::ptrdiff_t>(start)), std::make_move_iterator(out_->end()));
        out_->resize(start);
        return ops;
    }
    // One in motion: what it draws is kept as it is laid out, and drawn as it is now; the next step takes it from there
    // (draw_again) when nothing around it does something to it as well.
    void push_motion(litehtml::uint_ptr, const litehtml::element::ptr &el, const std::array<float, 8> &matrix, float opacity,
                     const std::array<const litehtml::clipping *, 4> &outer) override {
        const bool alone = frame_ == page_.b.main && in_motion_.empty() && shapes_.empty() && masks_.empty() && cuts_.empty() && filters_.empty() && blends_.empty() && this->opacity() >= 1;
        in_motion_.push_back({el, opacity, alone});
        shapes_.push_back({out_ != nullptr ? out_->size() : 0, matrix, outer, frame_clip_});
        opacity_.push_back(this->opacity());
    }
    void pop_motion(litehtml::uint_ptr) override {
        if (in_motion_.empty() || shapes_.empty()) return;
        const auto m = in_motion_.back();
        const Shape s = shapes_.back();
        in_motion_.pop_back();
        shapes_.pop_back();
        opacity_.pop_back();
        if (out_ == nullptr) return;
        std::vector<Op> ops = take_from(std::min(s.start, out_->size()));
        if (m.alone) {
            Drawn d;
            d.el = m.el;
            d.start = s.start;
            d.anchor = anchors_.back();
            d.within = s.frame ? *s.frame : Box{-1e9f, -1e9f, 2e9f, 2e9f};
            bool seen = true;
            for (const litehtml::clipping *cl = s.outer[0]; cl != nullptr && seen; cl = cl->parent()) {
                Box r = box_of(cl->pos());
                if (!cl->clips_x()) r.x = -1e9f, r.w = 2e9f;
                if (!cl->clips_y()) r.y = -1e9f, r.h = 2e9f;
                seen = intersect(d.within, r);
                for (float v : cl->clips_x() && cl->clips_y() ? round_of(cl->pos(), cl->radius()).r : std::array<float, 8>{}) d.round = d.round || v >= 1;
            }
            d.seen = seen;
            d.at = {s.matrix[4], s.matrix[5]};
            d.ops = ops;
            fade(ops, m.opacity);
            if (m.opacity > 0) shape(s, std::move(ops));
            d.count = out_->size() - s.start;
            drawn_.push_back(std::move(d));
            return;
        }
        fade(ops, m.opacity);
        if (m.opacity > 0) shape(s, std::move(ops));
    }
    static void fade(std::vector<Op> &ops, float opacity) {
        if (opacity >= 1) return;
        for (Op &op : ops) op.color.a = static_cast<uint8_t>(std::lround(static_cast<float>(op.color.a) * opacity));
    }
    // The elements that moved since `ops` was recorded, drawn as they are now in their places in it. False: record it all.
    bool draw_again(std::vector<Op> &ops) {
        if (again_all_) return false;
        for (const auto &el : again_)
            if (std::none_of(drawn_.begin(), drawn_.end(), [&](const Drawn &d) { return d.el == el && !d.round; })) return false;
        std::ptrdiff_t more = 0;
        for (Drawn &d : drawn_) {
            d.start = static_cast<size_t>(static_cast<std::ptrdiff_t>(d.start) + more);
            if (again_.count(d.el) == 0) continue;
            if (d.start + d.count > ops.size()) return false;
            const auto ri = d.el->get_render_item();
            Shape s{0, {1, 0, 0, 1, 0, 0, 0, 0}, {nullptr, nullptr, nullptr, nullptr}, d.within};
            if (!ri) return false;
            ri->shape_matrix(s.matrix);
            s.matrix[4] = d.at[0], s.matrix[5] = d.at[1];
            const float opacity = d.el->css().get_opacity();
            std::vector<Op> now;
            if (opacity > 0 && d.seen) {
                std::vector<Op> raw = d.ops;
                fade(raw, opacity);
                out_ = &now;
                anchors_ = {d.anchor};
                opacity_ = {1};
                const auto saved = frame_clip_;
                frame_clip_ = d.within;
                shape(s, std::move(raw));
                frame_clip_ = saved;
                out_ = nullptr;
            }
            const auto at = ops.begin() + static_cast<std::ptrdiff_t>(d.start);
            const size_t same = std::min(d.count, now.size());
            std::move(now.begin(), now.begin() + static_cast<std::ptrdiff_t>(same), at);
            if (now.size() < d.count) ops.erase(at + static_cast<std::ptrdiff_t>(same), at + static_cast<std::ptrdiff_t>(d.count));
            else ops.insert(at + static_cast<std::ptrdiff_t>(same), std::make_move_iterator(now.begin() + static_cast<std::ptrdiff_t>(same)), std::make_move_iterator(now.end()));
            more += static_cast<std::ptrdiff_t>(now.size()) - static_cast<std::ptrdiff_t>(d.count);
            d.count = now.size();
        }
        return true;
    }
    template <class How>  // (a Shape)
    void shape(const How &s, std::vector<Op> ops) {
        const auto [a, b, c, d, ox, oy, tx, ty] = s.matrix;
        if (std::abs(a * d - b * c) < 1e-5f) return;  // nothing is left of it
        const float ma = a, mb = b, mc = c, md = d, mx = ox - a * ox - c * oy + tx, my = oy - b * ox - d * oy + ty;
        const auto bounds = [&](const Box &q) {
            float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
            for (int i = 0; i < 4; ++i) {
                const float x = q.x + (i & 1 ? q.w : 0), y = q.y + (i & 2 ? q.h : 0), px = ma * x + mc * y + mx, py = mb * x + md * y + my;
                x0 = std::min(x0, px), y0 = std::min(y0, py), x1 = std::max(x1, px), y1 = std::max(y1, py);
            }
            return Box{x0, y0, x1 - x0, y1 - y0};
        };
        const auto around = [&](Op op) {  // the clippings around it, as push has them
            if (s.frame) {
                if (op.clipped) { if (!intersect(op.clip, *s.frame)) return; }
                else op.clipped = true, op.clip = *s.frame;
            }
            push(std::move(op), s.outer[0]);
        };
        const bool upright = std::abs(b) < 1e-4f && std::abs(c) < 1e-4f;
        const bool text = std::any_of(ops.begin(), ops.end(), [](const Op &op) { return op.kind == Op::Kind::Text; });
        const bool even = std::abs(a - d) < 0.02f * std::abs(a);
        if (upright && (!text || (even && a > 0))) {
            const float k = std::min(std::abs(a), std::abs(d));
            for (Op &op : ops) {
                if (op.kind == Op::Kind::Text) {
                    op.box = Box{a * op.box.x + mx, d * op.box.y + my, a * op.box.w, d * op.box.h};
                    op.scale *= a;
                } else {
                    op.box = bounds(op.box);
                    op.radius *= k, op.width *= k;
                    if (a < 0) op.uv.x += op.uv.w, op.uv.w = -op.uv.w;
                    if (d < 0) op.uv.y += op.uv.h, op.uv.h = -op.uv.h;
                }
                if (op.clipped) op.clip = bounds(op.clip);
                around(std::move(op));
            }
            return;
        }
        // Pieces between videos are pictures of their own, in their order.
        std::vector<Op> piece;
        const auto flush = [&] {
            if (piece.empty()) return;
            Op op = turned(piece, {ma, mb, mc, md, mx, my}, bounds, s.outer[0]);
            piece.clear();
            if (op.image) around(std::move(op));
        };
        for (Op &op : ops) {
            if (op.kind == Op::Kind::Backdrop) continue;  // (what is turned has none)
            if (op.kind != Op::Kind::Video && !op.live) {
                piece.push_back(std::move(op));
                continue;
            }
            flush();
            op.box = bounds(op.box);
            if (op.clipped) op.clip = bounds(op.clip);
            around(std::move(op));
        }
        flush();
    }
    static Box extent(const Op &op) { return op.kind == Op::Kind::Text ? Box{op.box.x - 2, op.box.y - op.box.h, op.box.w + 4, op.box.h * 1.5f} : op.box; }
    template <class Bounds>
    Op turned(const std::vector<Op> &ops, const canvas::Matrix &m, Bounds bounds, const litehtml::clipping *outer, const Cut *cut = nullptr, float fine = 1.5f) {
        Op made;
        made.kind = Op::Kind::Image;
        made.color = Color{255, 255, 255, 255};
        Box all{0, 0, 0, 0};
        for (const Op &op : ops) {
            Box q = extent(op);
            if (op.kind == Op::Kind::Backdrop || (op.clipped && !intersect(q, op.clip))) continue;
            q = bounds(q);
            if (all.w <= 0) { all = q; continue; }
            const float x1 = std::max(all.x + all.w, q.x + q.w), y1 = std::max(all.y + all.h, q.y + q.h);
            all.x = std::min(all.x, q.x), all.y = std::min(all.y, q.y), all.w = x1 - all.x, all.h = y1 - all.y;
        }
        for (const litehtml::clipping *cl = outer; cl != nullptr; cl = cl->parent()) {
            Box r = box_of(cl->pos());
            if (!cl->clips_x()) r.x = -1e9f, r.w = 2e9f;
            if (!cl->clips_y()) r.y = -1e9f, r.h = 2e9f;
            if (!intersect(all, r)) return made;
        }
        if (all.w <= 0 || all.h <= 0) return made;
        if (cut != nullptr) {
            if (!intersect(all, cut->bounds)) return made;
            // (of one very large, what is near the screen)
            if (std::max(all.w, all.h) > 2048 && !anchors_.back().fixed && !intersect(all, box_of(window_))) return made;
        }
        all = Box{std::floor(all.x) - 1, std::floor(all.y) - 1, std::ceil(all.w) + 3, std::ceil(all.h) + 3};
        const float scale = std::min({fine, 2048 / std::max(all.w, all.h), std::sqrt(2.5e6f / (all.w * all.h))});
        const int w = std::max(1, static_cast<int>(std::lround(all.w * scale))), h = std::max(1, static_cast<int>(std::lround(all.h * scale)));
        // By all that makes it, where it is apart
        std::string key = "turned";
        const auto add = [&key](float v) { v = std::round(v * 64) / 64; key.append(reinterpret_cast<const char *>(&v), sizeof v); };
        const auto put = [&](const Box &q) { add(q.x - all.x), add(q.y - all.y), add(q.w), add(q.h); };
        for (double v : {m.a, m.b, m.c, m.d}) { const float f = static_cast<float>(v); key.append(reinterpret_cast<const char *>(&f), sizeof f); }
        add(static_cast<float>(m.a * all.x + m.c * all.y + m.e) - all.x), add(static_cast<float>(m.b * all.x + m.d * all.y + m.f) - all.y);
        add(all.w), add(all.h), add(scale);
        std::vector<std::shared_ptr<const Image>> sources;
        for (const Op &op : ops) {
            key += {static_cast<char>(op.kind), static_cast<char>(op.blend)};
            put(op.box);
            key += {static_cast<char>(op.color.r), static_cast<char>(op.color.g), static_cast<char>(op.color.b), static_cast<char>(op.color.a), static_cast<char>(op.clipped)};
            if (op.clipped) put(op.clip);
            for (float v : {op.radius, op.width, op.spacing, op.scale, op.uv.x, op.uv.y, op.uv.w, op.uv.h}) add(v);
            const Image *of = op.image.get();
            key.append(reinterpret_cast<const char *>(&of), sizeof of);
            key.append(reinterpret_cast<const char *>(&op.font), sizeof op.font);
            key += op.text, key += '\0';
            if (op.image) sources.push_back(op.image);
        }
        if (cut != nullptr) {
            key += cut->even_odd ? "evenodd" : "cut";
            for (const auto &line : cut->lines) {
                for (const auto &p : line.points) add(static_cast<float>(p.x) - all.x), add(static_cast<float>(p.y) - all.y);
                key += ';';
            }
        }
        if (page_.turned.size() > 200 || page_.turned_bytes > (size_t{64} << 20)) page_.turned.clear(), page_.turned_bytes = 0;
        auto &kept = page_.turned[key];
        if (!kept.image) {
            kept.sources = std::move(sources);
            canvas::Canvas on(w, h);
            const canvas::Matrix place{scale, 0, 0, scale, -all.x * scale, -all.y * scale}, full = place.times(m);
            if (cut != nullptr) on.clip(cut->path, place, cut->even_odd);
            for (const Op &op : ops) {
                if (op.kind == Op::Kind::Backdrop) continue;
                on.save();
                auto &st = on.state();
                st.matrix = full;
                for (const auto &[name, of] : kBlends)
                    if (of == op.blend && op.blend != Blend::Normal && ops.size() > 1) st.op = of == Blend::PlusLighter ? "lighter" : name;
                if (op.clipped) {
                    canvas::Path clip;
                    // (within what there is: a clip open to a side reaches very far)
                    Box q = extent(op);
                    if (!intersect(q, op.clip)) { on.restore(); continue; }
                    if (q.w < extent(op).w || q.h < extent(op).h) {
                        clip.rect({}, q.x, q.y, q.w, q.h);
                        on.clip(clip, full, false);
                    }
                }
                auto paint = std::make_shared<canvas::Paint>();
                paint->color = {op.color.r, op.color.g, op.color.b, op.color.a};
                st.fill = paint;
                const auto rounded = [&](canvas::Path &p, const Box &q, double r) {
                    r = std::clamp<double>(r, 0, std::min(q.w, q.h) / 2);
                    if (r > 0) p.round_rect({}, q.x, q.y, q.w, q.h, {canvas::Point{r, r}, {r, r}, {r, r}, {r, r}});
                    else p.rect({}, q.x, q.y, q.w, q.h);
                };
                if (op.kind == Op::Kind::Fill || op.kind == Op::Kind::Border) {
                    canvas::Path p;
                    rounded(p, op.box, op.radius);
                    const float t = op.width;
                    if (op.kind == Op::Kind::Border && op.box.w > 2 * t && op.box.h > 2 * t) rounded(p, Box{op.box.x + t, op.box.y + t, op.box.w - 2 * t, op.box.h - 2 * t}, op.radius - t);
                    on.fill(p, full, true);
                } else if (op.kind == Op::Kind::Text) {
                    const float px = op.box.h > 0 ? op.box.h : 16;
                    st.font.size = px;
                    st.letter_spacing = op.spacing;
                    st.matrix = full.times({op.scale, 0, 0, op.scale, op.box.x, op.box.y});
                    on.draw_text([&](const canvas::Font &, const std::string &text, float at, std::vector<canvas::Glyph> *glyphs) {
                        canvas::TextSize size;
                        size.width = page_.fonts.width(op.font, text);
                        if (glyphs != nullptr)
                            page_.fonts.letters(op.font, text, at, [&](float pen, int gw, int gh, int left, int top, std::shared_ptr<const std::vector<uint8_t>> alpha) {
                                glyphs->push_back({pen, gw, gh, static_cast<float>(left), static_cast<float>(top), std::move(alpha)});
                            });
                        return size;
                    }, op.text, 0, 0, INFINITY, false);
                } else if (op.image && op.image->width > 0 && op.image->height > 0) {
                    std::shared_ptr<const canvas::Bitmap> picture;
                    if (op.color.r == 255 && op.color.g == 255 && op.color.b == 255) {
                        picture = canvas::premultiplied(op.image->rgba.data(), op.image->width, op.image->height);
                    } else {
                        std::vector<uint8_t> px = op.image->rgba;
                        for (size_t i = 0; i + 3 < px.size(); i += 4)
                            px[i] = static_cast<uint8_t>(px[i] * op.color.r / 255), px[i + 1] = static_cast<uint8_t>(px[i + 1] * op.color.g / 255), px[i + 2] = static_cast<uint8_t>(px[i + 2] * op.color.b / 255);
                        picture = canvas::premultiplied(px.data(), op.image->width, op.image->height);
                    }
                    st.alpha = op.color.a / 255.0;
                    Box q = op.box, uv = op.uv;
                    if (uv.w < 0 || uv.h < 0) {  // mirrored within
                        const float fx = uv.w < 0 ? -1.f : 1.f, fy = uv.h < 0 ? -1.f : 1.f;
                        st.matrix = full.times({fx, 0, 0, fy, fx < 0 ? 2 * q.x + q.w : 0, fy < 0 ? 2 * q.y + q.h : 0});
                        if (fx < 0) uv.x += uv.w, uv.w = -uv.w;
                        if (fy < 0) uv.y += uv.h, uv.h = -uv.h;
                    }
                    // (one row or column of it, all along: the straight sides of a shadow)
                    const float one_w = 1 / static_cast<float>(op.image->width), one_h = 1 / static_cast<float>(op.image->height);
                    if (uv.w <= 0) uv.x = std::clamp(uv.x - one_w / 2, 0.0f, 1 - one_w), uv.w = one_w;
                    if (uv.h <= 0) uv.y = std::clamp(uv.y - one_h / 2, 0.0f, 1 - one_h), uv.h = one_h;
                    on.draw_image(picture, uv.x * op.image->width, uv.y * op.image->height, uv.w * op.image->width, uv.h * op.image->height, q.x, q.y, q.w, q.h);
                }
                on.restore();
            }
            auto img = std::make_shared<Image>();
            img->width = w, img->height = h;
            img->rgba = on.get(0, 0, w, h);
            page_.turned_bytes += img->rgba.size();
            kept.image = std::move(img);
        }
        made.box = all;
        made.image = kept.image;
        return made;
    }
    // mix-blend-mode: what an element drew is mixed with what the stacking context around it drew before: by the app as
    // it draws, or, when that is not all behind it, on a picture of that whole context.
    void begin_context(litehtml::uint_ptr) override {
        contexts_.push_back({out_ != nullptr ? out_->size() : 0, false});
    }
    void end_context(litehtml::uint_ptr) override {
        if (contexts_.empty()) return;
        const Context c = contexts_.back();
        contexts_.pop_back();
        if (!c.apart || out_ == nullptr || c.start >= out_->size()) return;
        Box all{0, 0, 0, 0};
        for (size_t i = c.start; i < out_->size(); ++i) {
            const Op &op = (*out_)[i];
            Box q = extent(op);
            if (op.clipped && !intersect(q, op.clip)) continue;
            if (op.kind == Op::Kind::Video || op.live) return;
            all = all.w <= 0 ? q : around(all, q);
        }
        if (all.w > 2048 || all.h > 2048) return;  // (it would not be sharp)
        flatten(c.start, Blend::Normal);
    }
    void push_blend(litehtml::uint_ptr, const std::string &mode) override {
        blends_.push_back({out_ != nullptr ? out_->size() : 0, blend_of(mode)});
    }
    void pop_blend(litehtml::uint_ptr) override {
        if (blends_.empty()) return;
        const auto [start, mode] = blends_.back();
        blends_.pop_back();
        if (out_ == nullptr || start >= out_->size() || mode == Blend::Normal) return;
        std::vector<Box> boxes;
        Box all{0, 0, 0, 0};
        for (size_t i = start; i < out_->size(); ++i) {
            Op &op = (*out_)[i];
            Box q = extent(op);
            if (op.clipped) intersect(q, op.clip);
            if (q.w > 0 && q.h > 0) all = all.w <= 0 ? q : around(all, q);
            boxes.push_back(q);
        }
        if (all.w <= 0) return;
        if (!contexts_.empty()) {  // (the page itself has its background behind it)
            bool any = false, behind = false;
            for (size_t i = contexts_.back().start; i < start && !behind; ++i) {
                const Op &op = (*out_)[i];
                Box q = op.box;
                if (op.clipped && !intersect(q, op.clip)) continue;
                const auto over = [](const Box &a, const Box &b) { return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h; };
                if (!over(op.kind == Op::Kind::Text ? extent(op) : q, all)) continue;
                any = true;
                const bool solid = op.kind == Op::Kind::Fill ? op.color.a == 255 && op.radius <= 0 : op.kind == Op::Kind::Video;
                behind = solid && q.x <= all.x + 0.5f && q.y <= all.y + 0.5f && q.x + q.w >= all.x + all.w - 0.5f && q.y + q.h >= all.y + all.h - 0.5f;
            }
            if (!any) return;
            contexts_.back().apart = contexts_.back().apart || !behind;
        }
        // One by one when none is over another, else all of it as one picture.
        bool alone = boxes.size() <= 64;
        for (size_t i = 0; i < boxes.size() && alone; ++i)
            for (size_t j = i + 1; j < boxes.size() && alone; ++j) {
                Box q = boxes[i];
                alone = q.w <= 0 || q.h <= 0 || boxes[j].w <= 0 || boxes[j].h <= 0 || !intersect(q, boxes[j]) || q.w < 0.01f || q.h < 0.01f;
            }
        const bool moving = std::any_of(out_->begin() + static_cast<std::ptrdiff_t>(start), out_->end(), [](const Op &op) { return op.kind == Op::Kind::Video || op.live; });
        if (!alone && !moving) return flatten(start, mode);
        std::vector<Op> ops = take_from(start);
        for (Op &op : ops) {
            const bool plain = (op.kind == Op::Kind::Fill && op.radius <= 0) || op.kind == Op::Kind::Image;
            out_->push_back(std::move(op));
            if (plain) out_->back().blend = mode;
            else if (out_->back().kind != Op::Kind::Video && out_->back().kind != Op::Kind::Backdrop) flatten(out_->size() - 1, mode);
        }
    }
    static Blend blend_of(const std::string &mode) {
        for (const auto &[name, of] : kBlends)
            if (mode == name) return of;
        return Blend::Normal;
    }
    static constexpr std::pair<const char *, Blend> kBlends[] = {
        {"multiply", Blend::Multiply}, {"screen", Blend::Screen}, {"overlay", Blend::Overlay}, {"darken", Blend::Darken}, {"lighten", Blend::Lighten},
        {"color-dodge", Blend::ColorDodge}, {"color-burn", Blend::ColorBurn}, {"hard-light", Blend::HardLight}, {"soft-light", Blend::SoftLight},
        {"difference", Blend::Difference}, {"exclusion", Blend::Exclusion}, {"hue", Blend::Hue}, {"saturation", Blend::Saturation},
        {"color", Blend::Color}, {"luminosity", Blend::Luminosity}, {"plus-lighter", Blend::PlusLighter}};
    static Box around(const Box &a, const Box &b) {
        const float x = std::min(a.x, b.x), y = std::min(a.y, b.y);
        return Box{x, y, std::max(a.x + a.w, b.x + b.w) - x, std::max(a.y + a.h, b.y + b.h) - y};
    }
    // What was drawn since `start` becomes one picture, as it is.
    void flatten(size_t start, Blend mode, float fine = 1.5f) {
        std::vector<Op> ops = take_from(start);
        const bool fixed = !ops.empty() && ops[0].fixed;
        const int stick = ops.empty() ? -1 : ops[0].stick;
        if (!fixed)  // of what is very large, what is near the screen
            for (Op &op : ops) {
                const Box q = extent(op), near = box_of(window_);
                if (std::max(q.w, q.h) <= 2048) continue;
                if (op.clipped) intersect(op.clip, near);
                else op.clipped = true, op.clip = near;
            }
        Op made = turned(ops, {}, [](const Box &q) { return q; }, nullptr, nullptr, fine);
        // (what was in motion in it is not in the list any more)
        std::erase_if(drawn_, [start](const Drawn &d) { return d.start >= start; });
        if (!made.image) return;
        made.fixed = fixed, made.stick = stick, made.blend = mode;
        out_->push_back(std::move(made));
    }
    // backdrop-filter: the app does it as it draws.
    void draw_backdrop(litehtml::uint_ptr, const std::string &value, const litehtml::position &box, const litehtml::border_radiuses &radius,
                       const litehtml::clipping *clip) override {
        auto how = std::make_shared<Backdrop>();
        std::string colours;
        float spread = 0;
        for (const FilterStep &s : filter_steps(value)) {
            if (s.kind == FilterStep::Kind::Colours) colours += s.value, how->colours_first = how->colours_first || spread <= 0;
            else if (s.kind == FilterStep::Kind::Blur) spread += s.deviation * s.deviation;
        }
        how->blur = std::sqrt(spread);
        const Filter filter(colours);
        how->colours = filter.colours();
        if (how->blur < 0.1f && filter.empty()) return;
        Op op;
        op.kind = Op::Kind::Backdrop;
        op.box = box_of(box);
        op.radius = std::max({static_cast<float>(radius.top_left_x), static_cast<float>(radius.top_right_x), static_cast<float>(radius.bottom_left_x), static_cast<float>(radius.bottom_right_x)});
        op.color = Color{255, 255, 255, static_cast<uint8_t>(std::lround(255 * opacity() * filter.apply(Color{0, 0, 0, 255}).a / 255))};
        op.backdrop = std::move(how);
        push(std::move(op), clip);
    }
    // filter: what was drawn between push_filter and pop_filter has its colours changed; blurred, it is one picture; a
    // shadow is a picture under it.
    void push_filter(litehtml::uint_ptr, const std::string &value, const std::array<const litehtml::clipping *, 4> &outer) override {
        FilterScope f{out_ != nullptr ? out_->size() : 0, filter_steps(value), false};
        f.spreads = std::any_of(f.steps.begin(), f.steps.end(), [](const FilterStep &s) { return s.kind != FilterStep::Kind::Colours; });
        // (it is clipped by what is around it only after that, as what is turned is)
        if (f.spreads) shapes_.push_back({f.start, {1, 0, 0, 1, 0, 0, 0, 0}, outer, frame_clip_});
        filters_.push_back(std::move(f));
    }
    void pop_filter(litehtml::uint_ptr) override {
        if (filters_.empty()) return;
        const FilterScope f = std::move(filters_.back());
        filters_.pop_back();
        std::optional<Shape> around;
        if (f.spreads && !shapes_.empty()) {
            around = shapes_.back();
            shapes_.pop_back();
        }
        if (out_ == nullptr || f.start >= out_->size()) return;
        for (const FilterStep &s : f.steps) {
            if (s.kind == FilterStep::Kind::Colours) recolour(f.start, s.value);
            else spread(f.start, s);
        }
        if (around) shape(*around, take_from(f.start));
    }
    void recolour(size_t start, const std::string &value) {
        const Filter filter(value);
        if (filter.empty()) return;
        for (size_t i = start; i < out_->size(); ++i) {
            Op &op = (*out_)[i];
            if (op.kind == Op::Kind::Video || op.kind == Op::Kind::Backdrop || op.live) continue;
            const bool tinted = op.color.r < 255 || op.color.g < 255 || op.color.b < 255;  // a shape in a colour
            if (op.kind == Op::Kind::Image && !tinted) {
                if (!op.image) continue;
                op.image = page_.change(op.image, value, [&] { return filter.apply(*op.image); });
            } else {
                op.color = filter.apply(op.color);
            }
        }
    }
    // A blur or a shadow of all that was drawn since `start`; not of videos and canvases, which stay as they are.
    void spread(size_t start, const FilterStep &s) {
        const bool blur = s.kind == FilterStep::Kind::Blur;
        const auto moves = [](const Op &op) { return op.kind == Op::Kind::Video || op.live; };
        std::vector<Op> all = take_from(start), still;
        for (Op &op : all) {
            if (moves(op)) continue;
            if (blur) still.push_back(std::move(op));
            else still.push_back(op);
        }
        const size_t at = out_->size();
        for (Op &op : still) out_->push_back(std::move(op));
        // A wide blur has nothing fine in it: its picture is made smaller.
        if (!still.empty()) flatten(at, Blend::Normal, std::min(1.5f, 6 / std::max(0.1f, s.deviation)));
        if (out_->size() > at) {
            Op &op = out_->back();
            const float sx = static_cast<float>(op.image->width) / op.box.w, sy = static_cast<float>(op.image->height) / op.box.h;
            const float deviation = std::min(s.deviation * sx, 12.0f);
            const int pad = deviation > 0.05f ? static_cast<int>(std::ceil(deviation * 3)) : 0;
            std::optional<Color> color;
            if (!blur) {
                litehtml::web_color c(0, 0, 0);
                const auto tokens = litehtml::normalize(s.value, litehtml::f_componentize | litehtml::f_remove_whitespace);
                if (tokens.size() == 1) litehtml::parse_color(tokens[0], c, this);
                color = color_of(c, 1);
            }
            std::string how = "blur " + std::to_string(deviation);
            if (color)
                for (uint8_t v : {color->r, color->g, color->b, color->a}) how += ' ' + std::to_string(v);
            op.image = page_.change(op.image, how, [&] { return blurred(*op.image, deviation, pad, color ? &*color : nullptr); });
            const float px = static_cast<float>(pad) / sx, py = static_cast<float>(pad) / sy;
            op.box = Box{op.box.x - px + s.x, op.box.y - py + s.y, op.box.w + 2 * px, op.box.h + 2 * py};
        }
        for (Op &op : all)
            if (!blur || moves(op)) out_->push_back(std::move(op));
    }
    // The mask image in a colour: its alpha (CSS mask-mode: match-source, an image's alpha) over that
    // colour, opaque; the op's alpha carries the colour's own.
    std::shared_ptr<const Image> tint(const std::shared_ptr<const Image> &mask, Color color) {
        const uint32_t rgb = (uint32_t(color.r) << 16) | (uint32_t(color.g) << 8) | color.b;
        auto &cache = page_.tinted;
        auto it = cache.find({mask.get(), rgb});
        if (it != cache.end()) return it->second.image;
        if (cache.size() >= 512) cache.clear();
        auto out = std::make_shared<Image>();
        out->width = mask->width;
        out->height = mask->height;
        out->density = mask->density;
        out->rgba.resize(mask->rgba.size());
        for (size_t i = 0; i + 3 < mask->rgba.size(); i += 4) {
            out->rgba[i] = color.r;
            out->rgba[i + 1] = color.g;
            out->rgba[i + 2] = color.b;
            out->rgba[i + 3] = mask->rgba[i + 3];
        }
        cache[{mask.get(), rgb}] = {mask, out};
        return out;
    }

    // System colours, and names litehtml lacks.
    std::string resolve_color(const std::string &name) const override { return system_color(name); }
    static std::string system_color(const std::string &name) {
        static const std::map<std::string, std::string> all{
            {"canvas", "#fff"}, {"canvastext", "#000"}, {"linktext", "#0000ee"}, {"visitedtext", "#551a8b"}, {"activetext", "#f00"},
            {"buttonface", "#efefef"}, {"buttontext", "#000"}, {"buttonborder", "#000"}, {"field", "#fff"}, {"fieldtext", "#000"},
            {"highlight", "#b3d4fc"}, {"highlighttext", "#000"}, {"selecteditem", "#1967d2"}, {"selecteditemtext", "#fff"},
            {"mark", "#ff0"}, {"marktext", "#000"}, {"graytext", "#808080"}, {"accentcolor", "#0075ff"}, {"accentcolortext", "#fff"},
            {"rebeccapurple", "#639"}, {"-webkit-link", "#0000ee"}, {"windowtext", "#000"}, {"window", "#fff"}};
        std::string low = name;
        for (char &c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const auto it = all.find(low);
        return it != all.end() ? it->second : std::string();
    }
    // One picture serves every size of box: corners as they are, the rest stretched from its middle pixel.
    void draw_box_shadow(litehtml::uint_ptr, const litehtml::position &box, const litehtml::border_radiuses &radius, const litehtml::shadow_paint &shadow,
                         const litehtml::clipping *clip) override {
        if (out_ == nullptr || shadow.color.alpha == 0) return;
        Box b = box_of(box);
        if (b.w <= 0 || b.h <= 0) return;
        // A wide blur has nothing fine in it: its picture is made smaller.
        const float small = std::min(1.0f, 32 / std::max<float>(1, shadow.blur));
        for (float *v : {&b.x, &b.y, &b.w, &b.h}) *v *= small;
        const float blur = std::min<float>(shadow.blur, 400) * small, spread = shadow.spread * small, dx = shadow.x * small, dy = shadow.y * small;
        const float r = std::min({static_cast<float>(radius.top_left_x) * small, b.w / 2, b.h / 2});
        // What it covers: outside the box, all it blurs to; inside, the box itself.
        const float reach = shadow.inset ? 0 : blur * 1.5f + std::max(0.0f, spread);
        Box area{b.x + std::min(0.0f, dx) - reach, b.y + std::min(0.0f, dy) - reach, 0, 0};
        area.w = b.x + b.w + std::max(0.0f, dx) + reach - area.x;
        area.h = b.y + b.h + std::max(0.0f, dy) + reach - area.y;
        if (shadow.inset) area = b;
        // How much at each side varies along it: past that the picture repeats.
        const float vary = blur * 1.5f + std::abs(spread) + r + 2;
        // (a small box has a picture of its own size)
        auto pixels = [&](float size, float shift) {
            const int corners = static_cast<int>(std::ceil(vary + reach + std::abs(shift))) * 2 + 1;
            return std::max(1, size <= static_cast<float>(corners) ? static_cast<int>(std::ceil(size)) : corners);
        };
        const int iw = pixels(area.w, dx), ih = pixels(area.h, dy);
        const float gapx = std::max(0.0f, area.w - static_cast<float>(iw)), gapy = std::max(0.0f, area.h - static_cast<float>(ih));  // left out of the middle
        char key[200];
        std::snprintf(key, sizeof key, "%d %d %.1f %.1f %.1f %.1f %.1f %d %.1f %.1f", iw, ih, dx, dy, blur, spread, r, shadow.inset ? 1 : 0, b.w - gapx, b.h - gapy);
        auto &image = page_.shadows[key];
        if (!image) {
            if (page_.shadows.size() > 256) {
                page_.shadows.clear();
                return draw_box_shadow(0, box, radius, shadow, clip);
            }
            auto pic = std::make_shared<Image>();
            pic->width = iw;
            pic->height = ih;
            pic->rgba.assign(static_cast<size_t>(iw) * ih * 4, 255);
            // How far a point is outside a rounded box (inside: negative)
            auto distance = [](float x, float y, const Box &of, float round) {
                round = std::min({std::max(0.0f, round), of.w / 2, of.h / 2});
                const float qx = std::abs(x - of.x - of.w / 2) - of.w / 2 + round, qy = std::abs(y - of.y - of.h / 2) - of.h / 2 + round;
                return std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - round;
            };
            const Box in{b.x - area.x, b.y - area.y, b.w - gapx, b.h - gapy};  // the box, in the picture
            const float grow = shadow.inset ? -spread : spread;
            const Box cast{in.x + dx - grow, in.y + dy - grow, std::max(0.0f, in.w + 2 * grow), std::max(0.0f, in.h + 2 * grow)};
            const float sigma = blur / 2, round = r > 0 ? std::max(0.0f, r + grow) : 0;
            // The shape cast, blurred across and then down (with room around the picture for what comes in from there).
            const int pad = sigma < 0.5f ? 0 : static_cast<int>(std::ceil(sigma * 3)), pw = iw + 2 * pad, ph = ih + 2 * pad;
            std::vector<float> shape(static_cast<size_t>(pw) * ph), across(shape.size());
            for (int y = 0; y < ph; ++y)
                for (int x = 0; x < pw; ++x)
                    shape[static_cast<size_t>(y) * pw + x] = std::clamp(0.5f - distance(static_cast<float>(x - pad) + 0.5f, static_cast<float>(y - pad) + 0.5f, cast, round), 0.0f, 1.0f);
            if (pad > 0) {
                std::vector<float> weight(static_cast<size_t>(pad) + 1);
                float sum = 0;
                for (int k = 0; k <= pad; ++k) {
                    weight[k] = std::exp(-static_cast<float>(k * k) / (2 * sigma * sigma));
                    sum += k == 0 ? weight[k] : 2 * weight[k];
                }
                for (float &w : weight) w /= sum;
                auto blurred = [&](const std::vector<float> &from, size_t at, size_t step) {
                    float a = from[at] * weight[0];
                    for (int k = 1; k <= pad; ++k) a += (from[at - k * step] + from[at + k * step]) * weight[k];
                    return a;
                };
                for (int y = 0; y < ph; ++y)
                    for (int x = pad; x < pad + iw; ++x) across[static_cast<size_t>(y) * pw + x] = blurred(shape, static_cast<size_t>(y) * pw + x, 1);
                for (int y = pad; y < pad + ih; ++y)
                    for (int x = pad; x < pad + iw; ++x) shape[static_cast<size_t>(y) * pw + x] = blurred(across, static_cast<size_t>(y) * pw + x, static_cast<size_t>(pw));
            }
            for (int y = 0; y < ih; ++y) {
                for (int x = 0; x < iw; ++x) {
                    const float px = static_cast<float>(x) + 0.5f, py = static_cast<float>(y) + 0.5f;
                    float a = shape[static_cast<size_t>(y + pad) * pw + x + pad];
                    const float inside = std::clamp(0.5f - distance(px, py, in, r), 0.0f, 1.0f);
                    a = shadow.inset ? (1 - a) * inside : a * (1 - inside);
                    pic->rgba[(static_cast<size_t>(y) * iw + x) * 4 + 3] = static_cast<uint8_t>(std::lround(std::clamp(a, 0.0f, 1.0f) * 255));
                }
            }
            image = std::move(pic);
        }
        const std::shared_ptr<const Image> pic = image;
        const Color color = color_of(shadow.color, opacity());
        const float cx = static_cast<float>(iw / 2), cy = static_cast<float>(ih / 2), fw = static_cast<float>(iw), fh = static_cast<float>(ih);
        const float xs[4] = {0, cx, cx + 1, fw}, ys[4] = {0, cy, cy + 1, fh};
        const float ox[4] = {0, cx, cx + 1 + gapx, fw + gapx}, oy[4] = {0, cy, cy + 1 + gapy, fh + gapy};
        for (int j = 0; j < 3; ++j) {
            for (int i = 0; i < 3; ++i) {
                if (i == 1 && j == 1 && pic->rgba[(static_cast<size_t>(ih / 2) * iw + iw / 2) * 4 + 3] == 0) continue;
                Op op;
                op.kind = Op::Kind::Image;
                op.image = pic;
                op.color = color;
                op.box = Box{(area.x + ox[i]) / small, (area.y + oy[j]) / small, (ox[i + 1] - ox[i]) / small, (oy[j + 1] - oy[j]) / small};
                op.uv = Box{xs[i] / fw, ys[j] / fh, (xs[i + 1] - xs[i]) / fw, (ys[j + 1] - ys[j]) / fh};
                if (i == 1) op.uv.x = (cx + 0.5f) / fw, op.uv.w = 0;
                if (j == 1) op.uv.y = (cy + 0.5f) / fh, op.uv.h = 0;
                if (op.box.w > 0 && op.box.h > 0) push(op, clip);
            }
        }
    }

    void push_opacity(litehtml::uint_ptr, float o) override { opacity_.push_back(opacity() * o); }
    void pop_opacity(litehtml::uint_ptr) override {
        if (opacity_.size() > 1) opacity_.pop_back();
    }
    void draw_checkbox_marker(litehtml::uint_ptr, const litehtml::position &pos, const litehtml::web_color &color,
                              const litehtml::clipping *clip) override {
        Op op;
        op.kind = Op::Kind::Image;
        op.image = page_.tick(color_of(color, 1));
        op.box = box_of(pos);
        op.color = Color{255, 255, 255, static_cast<uint8_t>(std::lround(255 * opacity()))};
        if (op.image) push(op, clip);
    }
    void set_caption(const char *caption) override { title_ = caption != nullptr ? caption : ""; }
    void set_base_url(const char *) override {}
    void link(const litehtml::shared_ptr<litehtml::document> &, const litehtml::element::ptr &) override {}
    void on_anchor_click(const char *, const litehtml::element::ptr &) override {}
    void on_mouse_event(const litehtml::element::ptr &, litehtml::mouse_event) override {}
    void set_cursor(const char *) override {}
    void transform_text(std::string &text, litehtml::text_transform tt) override {
        if (tt == litehtml::text_transform_uppercase) {
            for (char &c : text) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        } else if (tt == litehtml::text_transform_lowercase) {
            for (char &c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        } else if (tt == litehtml::text_transform_capitalize && !text.empty()) {
            text[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(text[0])));
        }
    }
    void import_css(std::string &text, const std::string &url, std::string &baseurl) override {
        const std::string full = resolve_url(url, baseurl.empty() ? frame_->base_url : baseurl);
        if (full.empty()) return;
        auto it = page_.css.find(full);
        if (it != page_.css.end()) {
            text = it->second;
            baseurl = full;
            return;
        }
        page_.fetch_sheet(frame_, full);
    }
    void get_viewport(litehtml::position &viewport) const override {
        viewport = litehtml::position(0, 0, width_ > 0 ? width_ : page_.b.opt.viewport_width, vh_ > 0 ? vh_ : page_.b.opt.viewport_height);
    }
    litehtml::element::ptr create_element(const char *tag, const litehtml::string_map &,
                                          const litehtml::shared_ptr<litehtml::document> &doc) override {
        if (!std::strcmp(tag, "video") || !std::strcmp(tag, "audio") || !std::strcmp(tag, "iframe") || !std::strcmp(tag, "frame") ||
            !std::strcmp(tag, "embed") || !std::strcmp(tag, "canvas")) {
            return litehtml::make_shared<litehtml::el_image>(doc);
        }
        return nullptr;
    }
    void get_media_features(litehtml::media_features &m) const override {
        m.type = litehtml::media_type_screen;
        m.width = width_ > 0 ? width_ : page_.b.opt.viewport_width;
        m.height = vh_ > 0 ? vh_ : page_.b.opt.viewport_height;
        m.device_width = page_.b.opt.viewport_width;
        m.device_height = page_.b.opt.viewport_height;
        m.color = 8;
        m.color_index = 256;
        m.monochrome = 0;
        m.resolution = 96;
    }
    void get_language(std::string &language, std::string &culture) const override {
        language = "en";
        culture = "US";
    }

 private:
    // Only the main document scrolls, so in a child frame a fixed box is like any other in that frame.
    litehtml::position begin_fixed(litehtml::uint_ptr) override {
        anchors_.push_back(frame_ == page_.b.main ? Anchor{true, -1} : anchors_.front());
        widen(frame_ == page_.b.main);
        return origin_;
    }
    void end_fixed(litehtml::uint_ptr) override { leave_anchor(); }
    void begin_sticky(litehtml::uint_ptr, const litehtml::shared_ptr<litehtml::render_item> &el, const litehtml::position &box,
                      const litehtml::position &limit) override {
        Anchor in = anchors_.back();
        const int outer = in.stick;
        if (frame_ == page_.b.main && !in.fixed && !in_scroller(el)) {
            const auto &css = el->src_el()->css();
            litehtml::position vp;
            get_viewport(vp);
            auto inset = [&](const litehtml::css_length &v, litehtml::pixel_t of) -> std::optional<float> {
                if (v.is_predefined()) return std::nullopt;
                return static_cast<float>(doc_->to_pixels(v, css.get_font_metrics(), of));
            };
            const auto &o = css.get_offsets();
            Sticky s{box_of(box), box_of(limit), inset(o.top, vp.height), inset(o.right, vp.width), inset(o.bottom, vp.height),
                     inset(o.left, vp.width), in.stick};
            if (s.top || s.right || s.bottom || s.left) {
                in.stick = static_cast<int>(page_.sticks.size());
                page_.sticks.push_back(s);
                stick_of_[el.get()] = in.stick;
            }
        }
        anchors_.push_back(in);
        widen(in.stick != outer);
    }
    void end_sticky(litehtml::uint_ptr) override { leave_anchor(); }
    // The window while in such a box: all of the document, if the box moves with the screen.
    void widen(bool all) {
        windows_.push_back(window_);
        if (all && frame_clip_) window_ = litehtml::position(frame_clip_->x, frame_clip_->y, frame_clip_->w, frame_clip_->h);
    }
    void leave_anchor() {
        anchors_.pop_back();
        window_ = windows_.back();
        windows_.pop_back();
    }
    Box window_of(Box w) const {
        if (frame_clip_ && !intersect(w, *frame_clip_)) return {};
        return w;
    }
    litehtml::position sticky_shift(const litehtml::render_item *el) override {
        auto it = stick_of_.find(el);
        if (it == stick_of_.end()) return {};
        const Shift own = page_.shift_now(it->second), up = page_.shift_now(page_.sticks[it->second].parent);
        return litehtml::position(own.x - up.x, own.y - up.y, 0, 0);
    }
    // In an element that scrolls (or cuts) its content, a sticky box sticks to that and not to the page;
    // the engine does not scroll those.
    static bool in_scroller(const litehtml::shared_ptr<litehtml::render_item> &el) {
        for (auto p = el->parent(); p && p->parent(); p = p->parent())  // (the root's own is the viewport's)
            if (p->clips_overflow_x() || p->clips_overflow_y()) return true;
        return false;
    }
    litehtml::element::ptr backdrop(lxb_dom_node_t *c);
    int tree_id(lxb_dom_node_t *root) const;
    int tree_of(lxb_dom_node_t *n) const;
    int style_place(lxb_dom_node_t *c) const;
    mutable std::map<std::string, int> tree_ids_;                     // by the trees' style sheets
    mutable std::unordered_map<lxb_dom_node_t *, int> root_tree_;     // of the shadow roots, for the build at hand
    std::set<std::pair<int, int>> styled_;                            // the style elements put in, by tree and place
    void gather_faces();
    std::map<std::string, std::shared_ptr<const Keyframes>> keyframes_;
    std::vector<FaceRule> faces_;  // the document's @font-face rules, as last built
    uint64_t faces_sig_ = 0;
    bool pointer_in_ = false;  // at the last sync_pointer()
    bool in_place_ = false, restyled_ = false;  // what the last update() did: only styles, and whether any changed
    uint64_t looks_version_ = 0;                 // counts the times styles or boxes may have changed
    int computed_pseudo_ = 0;
    lxb_dom_node_t *computed_node_ = nullptr;     // computed_style: whose the kept ones are, and of when
    uint64_t computed_at_ = 0;
    std::vector<std::pair<std::string, std::string>> computed_;
    lxb_dom_node_t *focus_node_ = nullptr;  // focused at the last sync_focus(); to compare, not to follow
    std::vector<Anchor> anchors_{Anchor{}};  // while recording
    std::unordered_map<const litehtml::render_item *, int> stick_of_;  // of the last recording, in page_.sticks
    std::unordered_map<lxb_dom_node_t *, Shift> scrolls_;  // the elements scrolled, and where to
    std::unordered_set<lxb_dom_node_t *> scrollers_;       // those a person can scroll, as last laid out
    litehtml::position origin_;  // while recording: where this frame's document starts

    float opacity() const { return opacity_.empty() ? 1.0f : opacity_.back(); }
    std::optional<Box> frame_clip_;  // while recording: the frame's box, which nothing it draws leaves
    litehtml::position window_;      // while recording: what is outside it is not drawn
    std::vector<litehtml::position> windows_;

    static RoundBox round_of(const litehtml::position &pos, const litehtml::border_radiuses &r) {
        return {box_of(pos),
                {static_cast<float>(r.top_left_x), static_cast<float>(r.top_left_y), static_cast<float>(r.top_right_x), static_cast<float>(r.top_right_y),
                 static_cast<float>(r.bottom_right_x), static_cast<float>(r.bottom_right_y), static_cast<float>(r.bottom_left_x), static_cast<float>(r.bottom_left_y)}};
    }
    // One that is long is cut in bands: only those with a corner are made pictures.
    void cut_and_add(Op op, const std::vector<RoundBox> &rounds) {
        Box seen = op.box;
        if (op.clipped) intersect(seen, op.clip);
        const bool can = (op.kind == Op::Kind::Fill || (op.kind == Op::Kind::Image && op.image && !op.live)) && op.radius <= 0 && op.box.w > 0 && op.box.h > 0;
        if (!can || seen.h <= 1024) {
            cut(&op, rounds);
            out_->push_back(std::move(op));
            return;
        }
        std::vector<float> at{seen.y, seen.y + seen.h};
        for (const RoundBox &r : rounds)
            for (const float y : {r.box.y + std::ceil(std::max(r.r[1], r.r[3])), r.box.y + r.box.h - std::ceil(std::max(r.r[5], r.r[7]))})
                if (y > seen.y && y < seen.y + seen.h) at.push_back(y);
        std::sort(at.begin(), at.end());
        for (size_t i = 0; i + 1 < at.size(); ++i) {
            if (at[i + 1] - at[i] < 0.01f) continue;
            Op band = op;
            band.box = Box{seen.x, at[i], seen.w, at[i + 1] - at[i]};
            band.clipped = false;
            band.uv = Box{op.uv.x + (band.box.x - op.box.x) / op.box.w * op.uv.w, op.uv.y + (band.box.y - op.box.y) / op.box.h * op.uv.h, band.box.w / op.box.w * op.uv.w, band.box.h / op.box.h * op.uv.h};
            cut(&band, rounds);
            out_->push_back(std::move(band));
        }
    }
    // Round corners cut what is in their box: a fill of it all is a round fill, the others are made pictures.
    // (Text, borders and moving pictures are left as they are.)
    void cut(Op *op, const std::vector<RoundBox> &rounds) {
        if ((op->kind != Op::Kind::Fill && op->kind != Op::Kind::Image) || op->live || (op->kind == Op::Kind::Image && !op->image)) return;
        Box seen = op->box;
        if (op->clipped) intersect(seen, op->clip);
        std::vector<RoundBox> cutting;
        for (const RoundBox &r : rounds)
            if (r.cuts(seen, op->kind == Op::Kind::Fill ? op->radius : 0)) cutting.push_back(r);
        if (cutting.empty() || seen.w <= 0 || seen.h <= 0 || seen.w > 4096 || seen.h > 4096) return;
        const RoundBox &r = cutting[0];
        const auto near = [](float a, float b) { return std::fabs(a - b) < 0.6f; };
        if (op->kind == Op::Kind::Fill && cutting.size() == 1 && near(seen.x, r.box.x) && near(seen.y, r.box.y) && near(seen.w, r.box.w) &&
            near(seen.h, r.box.h) && std::all_of(r.r.begin(), r.r.end(), [&](float v) { return near(v, r.r[0]); })) {
            op->box = r.box;
            op->radius = std::min({r.r[0], r.box.w / 2, r.box.h / 2});
            op->clipped = false;
            return;
        }
        // Where the picture is cut, from its own corner: the same wherever on the page it is.
        const bool fill = op->kind == Op::Kind::Fill;
        const Box at = fill ? seen : op->box;
        if (at.w > 4096 || at.h > 4096) return;
        std::string how = "round";
        const auto add = [&](float v) { how += ' ' + std::to_string(std::lround(v * 8)); };
        for (const float v : {at.w, at.h}) add(v);
        if (!fill)
            for (const float v : {op->uv.x, op->uv.y, op->uv.w, op->uv.h}) add(v * 1000);
        for (RoundBox &c : cutting) {
            for (const float v : {c.box.x - at.x, c.box.y - at.y, c.box.w, c.box.h}) add(v);
            for (const float v : c.r) add(v);
        }
        const std::shared_ptr<const Image> source = fill ? nullptr : op->image;
        const auto image = page_.change(source, how, [&] { return cut_round(source.get(), op->uv, at, cutting); });
        if (!image) return;
        op->kind = Op::Kind::Image;
        op->box = at;
        op->image = image;
        op->uv = Box{0, 0, 1, 1};
        op->radius = 0;
    }

    void push(Op op, const litehtml::clipping *clip, const litehtml::position *extra = nullptr, const RoundBox *own = nullptr) {
        if (out_ == nullptr) return;
        op.fixed = anchors_.back().fixed;
        op.stick = anchors_.back().stick;
        if (op.color.a == 0 && op.kind != Op::Kind::Image && op.kind != Op::Kind::Video) return;
        bool clipped = op.clipped;
        std::vector<RoundBox> rounds;
        if (own != nullptr) rounds.push_back(*own);
        Box c = clipped ? op.clip : Box{-1e9f, -1e9f, 2e9f, 2e9f};
        // Within a transform, only the clippings in it: those around come when it is shaped (pop_transform).
        const auto around = [&](const litehtml::clipping *cl) { return !shapes_.empty() && std::find(shapes_.back().outer.begin(), shapes_.back().outer.end(), cl) != shapes_.back().outer.end(); };
        for (const litehtml::clipping *each = clip; each != nullptr && !around(each); each = each->parent()) {
            const litehtml::clipping &cl = *each;
            Box r = box_of(cl.pos());
            if (!cl.clips_x()) {
                r.x = -1e9f;
                r.w = 2e9f;
            }
            if (!cl.clips_y()) {
                r.y = -1e9f;
                r.h = 2e9f;
            }
            intersect(c, r);
            clipped = true;
            if (cl.clips_x() && cl.clips_y()) {
                const RoundBox round = round_of(cl.pos(), cl.radius());
                if (std::any_of(round.r.begin(), round.r.end(), [](float v) { return v >= 1; })) rounds.push_back(round);
            }
        }
        if (extra != nullptr && static_cast<float>(extra->width) > 0 && static_cast<float>(extra->height) > 0) {
            intersect(c, box_of(*extra));
            clipped = true;
        }
        const auto same = [](const std::optional<Box> &x, const std::optional<Box> &y) { return x && y && x->x == y->x && x->y == y->y && x->w == y->w && x->h == y->h; };
        if (frame_clip_ && (shapes_.empty() || !same(frame_clip_, shapes_.back().frame))) {
            intersect(c, *frame_clip_);
            clipped = true;
        }
        if (clipped) {
            if (c.w <= 0 || c.h <= 0) return;
            Box visible = op.box;
            // (letters lean out of theirs, which begins at their line)
            if (op.kind == Op::Kind::Text) visible = Box{visible.x - visible.h, visible.y - 2 * visible.h, visible.w + 2 * visible.h, 3 * visible.h};
            if ((op.kind != Op::Kind::Text || visible.h > 0) && !intersect(visible, c)) return;
            op.clipped = true;
            op.clip = c;
        }
        if (!rounds.empty()) return cut_and_add(std::move(op), rounds);
        out_->push_back(std::move(op));
    }

    void draw_image_id(size_t id, const Box &box, const litehtml::clipping *clip, const litehtml::position *extra = nullptr,
                       const RoundBox *own = nullptr) {
        const auto &e = page_.images[id - 1];
        Op op;
        op.box = box;
        op.color = Color{255, 255, 255, static_cast<uint8_t>(std::lround(255 * opacity()))};
        switch (e.kind) {
            case Page::Impl::ImageEntry::Kind::Url:
                op.image = page_.pixels(id - 1, box.w, box.h);
                if (!op.image) return;
                op.kind = Op::Kind::Image;
                push(op, clip, extra, own);
                return;
            case Page::Impl::ImageEntry::Kind::Canvas:
                op.kind = Op::Kind::Image;
                op.live = page_.show_canvas(frame_, e.canvas);
                push(op, clip, extra);
                return;
            case Page::Impl::ImageEntry::Kind::Media: {
                const int media = e.media;  // (e goes when image_id below adds an entry)
                auto m = page_.b.media.find(media);
                if (m != page_.b.media.end() && shows_poster(m->second.state) && has_attr(m->second.node, "poster") &&
                    tag_name(m->second.node) == "video") {
                    // its poster, fitted in the box (object-fit: contain) on black
                    Op bg;
                    bg.kind = Op::Kind::Fill;
                    bg.box = box;
                    bg.color = Color{0, 0, 0, static_cast<uint8_t>(std::lround(255 * opacity()))};
                    push(bg, clip, extra);
                    const size_t pid = page_.image_id(frame_, attr(m->second.node, "poster"), "");
                    if (pid == 0 || pid > page_.images.size()) return;
                    const float iw = page_.images[pid - 1].natural_width, ih = page_.images[pid - 1].natural_height;
                    if (iw <= 0 || ih <= 0) return;
                    const float k = std::min(box.w / iw, box.h / ih);
                    op.box = Box{box.x + (box.w - iw * k) / 2, box.y + (box.h - ih * k) / 2, iw * k, ih * k};
                    const litehtml::position whole(box.x, box.y, box.w, box.h);
                    if (const auto el = el_of_.find(m->second.node); el != el_of_.end() && el->second->css().get_object_fit() != litehtml::object_fit_fill)
                        op.box = box_of(el->second->css().fit_object(whole, {iw, ih}));
                    const auto img = page_.pixels(pid - 1, op.box.w, op.box.h);
                    if (!img) return;
                    op.kind = Op::Kind::Image;
                    op.image = img;
                    push(op, clip, extra != nullptr ? extra : &whole);
                    if (has_attr(m->second.node, "controls")) draw_controls(box, m->second, clip, extra);
                    return;
                }
                if (m == page_.b.media.end() || tag_name(m->second.node) != "audio") {
                    op.kind = Op::Kind::Video;
                    op.media = media;
                    push(op, clip, extra);
                }
                if (m != page_.b.media.end() && has_attr(m->second.node, "controls")) draw_controls(box, m->second, clip, extra);
                return;
            }
            case Page::Impl::ImageEntry::Kind::Frame: {
                View *child = e.frame != nullptr ? page_.view(e.frame) : nullptr;
                if (child == nullptr || out_ == nullptr) return;
                child->ensure(box.w, box.h);
                if (child->background().a > 0) {
                    Op bg;
                    bg.kind = Op::Kind::Fill;
                    bg.box = box;
                    bg.color = child->background();
                    push(bg, clip, extra);
                }
                Box c = box;
                litehtml::clipping::apply(clip, [&](const litehtml::clipping &cl) { intersect(c, box_of(cl.pos())); });
                if (frame_clip_) intersect(c, *frame_clip_);  // a frame in a frame: inside both
                if (c.w <= 0 || c.h <= 0) return;
                std::vector<Op> &ops = *out_;
                const float op_opacity = opacity();
                auto saved = opacity_;
                child->record(ops, box.x, box.y, c, box_of(window_), op_opacity, anchors_.back());
                out_ = &ops;
                opacity_ = saved;
                // Everything the child drew stays inside the iframe's box.
                return;
            }
        }
    }

    // The browser's controls of a <video controls> or <audio controls>: play or pause, the time and a
    // progress bar, along the bottom of a video (shown while it is not playing or has the remote's focus)
    // or across an audio element's own bar. The remote's OK plays and pauses (the prelude's click).
    void draw_controls(const Box &box, const Browser::Impl::MediaElement &m, const litehtml::clipping *clip,
                       const litehtml::position *extra) {
        const bool audio = tag_name(m.node) == "audio";
        const auto phase = m.state.phase;
        const bool playing = phase == MediaState::Phase::Playing || phase == MediaState::Phase::Seeking;
        if (!audio && playing && frame_->focused != m.node) return;
        const float h = audio ? box.h : std::min(box.h, 36.0f);
        if (h < 16 || box.w < 60) return;
        const Box bar{box.x, box.y + box.h - h, box.w, h};
        const float a = opacity();
        const Color ink = audio ? Color{51, 51, 51, 255} : Color{255, 255, 255, 255};
        auto fill = [&](const Box &b, Color c, float radius = 0) {
            Op op;
            op.kind = Op::Kind::Fill;
            op.box = b;
            op.color = Color{c.r, c.g, c.b, static_cast<uint8_t>(std::lround(c.a * a))};
            op.radius = radius;
            push(op, clip, extra);
        };
        if (!audio) fill(bar, Color{0, 0, 0, 150});
        // play or pause
        auto &P = page_;
        const int icon = (playing ? 1 : 0) + (audio ? 2 : 0);
        if (!P.controls_icons[icon]) {
            const char *colour = audio ? "#333" : "#fff";
            const std::string svg = std::string("<svg xmlns='http://www.w3.org/2000/svg' width='24' height='24' viewBox='0 0 24 24'>") +
                                    (playing ? "<rect x='6' y='5' width='4' height='14' fill='" + std::string(colour) +
                                                   "'/><rect x='14' y='5' width='4' height='14' fill='" + colour + "'/>"
                                             : "<path d='M7 4.5v15l12.5-7.5z' fill='" + std::string(colour) + "'/>") +
                                    "</svg>";
            if (auto pic = Svg::parse(svg)) P.controls_icons[icon] = pic->raster(48, 48, ink, Svg::Fill::Keep, {}, kSvgDensity);
        }
        const float is = std::min(24.0f, h - 8);
        float x = bar.x + 10;
        if (P.controls_icons[icon]) {
            Op op;
            op.kind = Op::Kind::Image;
            op.box = Box{x, bar.y + (h - is) / 2, is, is};
            op.color = Color{255, 255, 255, static_cast<uint8_t>(std::lround(255 * a))};
            op.image = P.controls_icons[icon];
            push(op, clip, extra);
        }
        x += is + 10;
        // the time
        if (P.controls_font == 0) P.controls_font = P.fonts.open("sans-serif", 13, 400, false, &P.controls_info);
        auto clock = [](double t) {
            if (!std::isfinite(t) || t < 0) return std::string("--:--");
            const long s = static_cast<long>(t);
            char out[24];
            if (s >= 3600) std::snprintf(out, sizeof out, "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
            else std::snprintf(out, sizeof out, "%ld:%02ld", s / 60, s % 60);
            return std::string(out);
        };
        const double d = m.state.duration;
        const double t = phase == MediaState::Phase::Ended && std::isfinite(d) ? d : m.state.position;
        const bool live = std::isinf(d);
        const std::string text = live ? clock(t) + " / live" : clock(t) + " / " + clock(d);
        const float tw = P.fonts.width(P.controls_font, text);
        Op op;
        op.kind = Op::Kind::Text;
        op.font = P.controls_font;
        op.text = text;
        op.box = Box{x, bar.y + h / 2 + (P.controls_info.ascent - P.controls_info.descent) / 2, tw, P.controls_info.height};
        op.color = Color{ink.r, ink.g, ink.b, static_cast<uint8_t>(std::lround(255 * a))};
        push(op, clip, extra);
        x += tw + 14;
        // how far it has played
        const float right = bar.x + bar.w - 14;
        if (live || right - x < 30) return;
        const Color track = audio ? Color{0, 0, 0, 50} : Color{255, 255, 255, 90};
        fill(Box{x, bar.y + h / 2 - 2, right - x, 4}, track, 2);
        if (std::isfinite(d) && d > 0) {
            const float done = static_cast<float>(std::clamp(t / d, 0.0, 1.0)) * (right - x);
            fill(Box{x, bar.y + h / 2 - 2, done, 4}, ink, 2);
            fill(Box{x + done - 6, bar.y + h / 2 - 6, 12, 12}, ink, 6);
        }
    }

    litehtml::position content_box(const litehtml::element::ptr &el) const {
        return el->get_placement();
    }

    void build();
    void add_children(lxb_dom_node_t *parent, const litehtml::element::ptr &into, bool in_pre);
    void add_shapes(lxb_dom_node_t *svg, const litehtml::element::ptr &e, const litehtml::string_map &attrs);
    // <use>: the inline <svg>s that have some, those of which something is not there (yet), and the elements used.
    std::unordered_set<lxb_dom_node_t *> uses_, uses_missing_, used_;
    std::unordered_map<lxb_dom_node_t *, litehtml::weak_ptr<litehtml::element>> shape_els_;  // what is in inline <svg>s, by node
    void uses_changed(std::vector<lxb_dom_node_t *> &wanted) const;
 public:
    void sprite_came() {
        for (lxb_dom_node_t *n : std::vector<lxb_dom_node_t *>(uses_missing_.begin(), uses_missing_.end())) page_.b.children_changed(frame_, n);
    }
 private:
    litehtml::element::ptr make_element(lxb_dom_node_t *node, bool in_pre);  // with its subtree; null if not shown
    // Rebuilds only what changed since the last build (Frame::changes); false if it cannot (build() then).
    bool update();
    enum class Why { Style, Root, Big, Has, Siblings, Other };
    bool fail(Why why);  // counts why a partial update could not be made; false
    std::string changes_text() const;
    void forget(const litehtml::element::ptr &el);  // drops a subtree from node_of_ and el_of_
    std::set<std::string> selector_attrs_;  // attribute names selectors test, from the last build
    uint64_t style_signature() const;        // of everything the page's styles come from
    uint64_t style_sig_ = 0;                 // at the last build
    // The compounds with :has() of the page's selectors, with the keys of what their arguments match.
    struct HasCompound {
        litehtml::has_compound h;
        std::set<std::string> subject, inner;
    };
    std::vector<HasCompound> has_;
    // Which of them: by the keys of what their arguments match, and by their own; [name] keys apart.
    std::unordered_map<std::string, std::vector<size_t>> has_inner_, has_subject_;
    std::vector<std::string> has_attrs_;
    struct SiblingSelector {
        litehtml::sibling_selector s;
        std::set<std::string> subject;
    };
    std::vector<SiblingSelector> sibling_sel_;
    size_t nodes_ = 0;                      // elements in the last build
    std::vector<lxb_dom_node_t *> flat_children(lxb_dom_node_t *parent) const;

    Page::Impl &page_;
    Frame *frame_;
    litehtml::shared_ptr<litehtml::document> doc_;
    uint64_t built_version_ = ~0ull, built_gen_ = ~0ull;
    lxb_html_document_t *built_doc_ = nullptr;
    float width_ = 0, vh_ = 0;
    std::vector<Op> *out_ = nullptr;
    std::vector<float> opacity_{1};
    struct MaskScope {
        size_t start;  // the first op the masked element drew
        std::vector<litehtml::mask_layer> layers;
    };
    std::vector<MaskScope> masks_;
    std::vector<std::pair<size_t, litehtml::clip_outline>> cuts_;
    struct Context {
        size_t start;  // the first op of a stacking context
        bool apart;    // something in it is mixed with what is not all behind it: it is to be a picture
    };
    std::vector<Context> contexts_;
    std::vector<std::pair<size_t, Blend>> blends_;
    struct Shape {
        size_t start;                                    // where in the list it began
        std::array<float, 8> matrix;
        std::array<const litehtml::clipping *, 4> outer;  // the clippings around it
        std::optional<Box> frame;
    };
    std::vector<Shape> shapes_;
    struct InMotion {
        litehtml::element::ptr el;
        float opacity;
        bool alone;
    };
    std::vector<InMotion> in_motion_;
    struct Drawn {
        litehtml::element::ptr el;
        size_t start = 0, count = 0;  // in the page's list
        std::vector<Op> ops;          // as it is laid out, not faded
        Anchor anchor;
        Box within;                   // what clips it
        std::array<float, 2> at{};    // the point it turns about
        bool seen = true, round = false;
    };
    std::vector<Drawn> drawn_;
    std::set<litehtml::element::ptr> again_;  // moved since then
    bool again_all_ = false;
    struct FilterScope {
        size_t start;  // the first op of the filtered element
        std::vector<FilterStep> steps;
        bool spreads;  // more than its colours: it has an entry in shapes_ too
    };
    std::vector<FilterScope> filters_;
    Color background_{255, 255, 255, 255};
    std::string title_;
    std::unordered_map<const litehtml::element *, lxb_dom_node_t *> node_of_;
    std::unordered_map<lxb_dom_node_t *, litehtml::element::ptr> el_of_;

    static std::string resolve_url(const std::string &url, const std::string &base);
};

std::string View::resolve_url(const std::string &url, const std::string &base) {
    Frame tmp;
    tmp.base_url = base;
    return tmp.resolve(url);
}

void View::build() {
    built_version_ = frame_->dom_version;
    built_doc_ = frame_->doc;
    built_gen_ = frame_->generation;
    node_of_.clear();
    el_of_.clear();
    slid_.clear();
    root_tree_.clear();
    styled_.clear();
    background_ = Color{255, 255, 255, 255};
    doc_ = litehtml::make_shared<litehtml::document>(this);
    lxb_dom_node_t *root = lxb_dom_interface_node(frame_->doc);
    // A doctype means standards mode, as browsers decide it (closely enough).
    bool doctype = false;
    lxb_dom_node_t *html = nullptr;
    for (lxb_dom_node_t *c = root->first_child; c != nullptr; c = c->next) {
        if (c->type == LXB_DOM_NODE_TYPE_DOCUMENT_TYPE) doctype = true;
        if (c->type == LXB_DOM_NODE_TYPE_ELEMENT) html = c;
    }
    doc_->set_document_mode(doctype ? litehtml::no_quirks_mode : litehtml::quirks_mode);
    if (html == nullptr) {
        doc_.reset();
        return;
    }
    litehtml::string_map attrs;
    lxb_dom_element_t *el = lxb_dom_interface_element(html);
    for (lxb_dom_attr_t *a = lxb_dom_element_first_attribute(el); a != nullptr; a = lxb_dom_element_next_attribute(a)) {
        size_t nl = 0, vl = 0;
        const lxb_char_t *n = lxb_dom_attr_qualified_name(a, &nl);
        const lxb_char_t *v = lxb_dom_attr_value(a, &vl);
        attrs[std::string(reinterpret_cast<const char *>(n), nl)] = v != nullptr ? std::string(reinterpret_cast<const char *>(v), vl) : "";
    }
    auto top = doc_->create_element("html", attrs);
    node_of_[top.get()] = html;
    el_of_[html] = top;
    add_children(html, top, false);
    // adoptedStyleSheets of the document and of shadow roots (":host" already rewritten by the prelude).
    std::string css;
    std::set<int> adopted;
    for (const auto &[node, text] : frame_->adopted_css) {
        if (node->type == LXB_DOM_NODE_TYPE_DOCUMENT) {
            css += "\n";
            css += own_css(text);
        } else if (is_connected(node)) {
            const int tree = tree_id(node);
            if (adopted.insert(tree).second) doc_->add_stylesheet(own_css(text).c_str(), frame_->base_url.c_str(), "", nullptr, tree);
        }
    }
    gather_faces();
    static const std::string agent = std::string(litehtml::master_css) + kAgentCss;
    doc_->finalize_from_external_root(top, agent, css);
    selector_attrs_.clear();
    std::vector<litehtml::has_compound> has;
    std::vector<litehtml::sibling_selector> sibs;
    doc_->selector_attributes(selector_attrs_, has, sibs);
    sibling_sel_.clear();
    for (auto &x : sibs) sibling_sel_.push_back({x, {x.subject}});
    has_.clear();
    has_inner_.clear(), has_subject_.clear(), has_attrs_.clear();
    for (auto &h : has) {
        HasCompound c;
        c.subject.insert(h.subject);
        c.inner.insert(h.inner.begin(), h.inner.end());
        for (const auto &k : c.inner) has_inner_[k].push_back(has_.size());
        for (const auto &k : c.subject) has_subject_[k].push_back(has_.size());
        c.h = std::move(h);
        has_.push_back(std::move(c));
    }
    for (const auto *keys : {&has_inner_, &has_subject_})
        for (const auto &[k, unused] : *keys)
            if (k[0] == '[' && std::find(has_attrs_.begin(), has_attrs_.end(), k) == has_attrs_.end()) has_attrs_.push_back(k);
    // Pseudo-classes that read attributes.
    for (const char *a : {"disabled", "checked", "selected", "href", "open", "readonly", "required", "placeholder", "type", "value", "dir", "lwv-layer"}) {
        selector_attrs_.insert(a);
    }
    if (selector_attrs_.count("lwv-part")) selector_attrs_.insert("part");
    nodes_ = el_of_.size();
    style_sig_ = style_signature();
}

// The @font-face rules of the document's style sheets, before any element asks for its font.
void View::gather_faces() {
    faces_.clear();
    keyframes_.clear();
    std::set<std::string> seen;
    std::function<void(const std::string &, const std::string &, const std::string &)> sheet = [&](const std::string &key, const std::string &css, const std::string &base) {
        if (!seen.insert(key).second || seen.size() > 256) return;
        auto &scan = page_.scans[key];
        if (!scan) scan = std::make_shared<const SheetScan>(scan_sheet(css, [&](const std::string &u) { return resolve_url(u, base); }));
        const auto now = scan;  // (the map may grow below)
        for (const std::string &u : now->imports)
            if (auto it = page_.css.find(u); it != page_.css.end()) sheet(u, it->second, u);
        faces_.insert(faces_.end(), now->faces.begin(), now->faces.end());
        for (const auto &[name, k] : now->keyframes) keyframes_[name] = k;  // (the last one of a name)
    };
    auto inlined = [&](const std::string &css) {
        if (css.find("@font-face") != std::string::npos || css.find("keyframes") != std::string::npos || css.find("@import") != std::string::npos) sheet(frame_->base_url + "\n" + css, css, frame_->base_url);
    };
    std::vector<lxb_dom_node_t *> stack{lxb_dom_interface_node(frame_->doc)};
    while (!stack.empty()) {
        lxb_dom_node_t *n = stack.back();
        stack.pop_back();
        if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            if (n->local_name == LXB_TAG_STYLE) {
                inlined(text_content(n));
            } else if (n->local_name == LXB_TAG_LINK && attr(n, "rel").find("stylesheet") != std::string::npos) {
                const std::string full = resolve_url(attr(n, "href"), frame_->base_url);
                if (auto it = page_.css.find(full); it != page_.css.end() && !it->second.empty()) sheet(full, it->second, full);
            }
            if (auto sr = frame_->shadow_roots.find(n); sr != frame_->shadow_roots.end()) stack.push_back(sr->second);
        }
        for (lxb_dom_node_t *c = n->last_child; c != nullptr; c = c->prev) stack.push_back(c);
    }
    for (const auto &[node, text] : frame_->adopted_css) {
        (void)node;
        inlined(text);
    }
    faces_sig_ = faces_.size();
    for (const FaceRule &f : faces_)
        for (const std::string &s : {f.family, f.source_key(), std::to_string(f.weight_low) + (f.italic ? "i" : "") + std::to_string(f.weight_high)})
            faces_sig_ = faces_sig_ * 1099511628211ull ^ std::hash<std::string>()(s);
}

// FNV-1a over the <style> texts, the stylesheet <link>s and the adopted style sheets, in document order, and over
// which kinds of shadow tree there are: a change anywhere else leaves the parsed styles as they are.
uint64_t View::style_signature() const {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](const std::string &v) {
        for (unsigned char c : v) h = (h ^ c) * 1099511628211ull;
        h = (h ^ 0xFF) * 1099511628211ull;
    };
    std::set<int> trees;
    std::vector<std::pair<lxb_dom_node_t *, bool>> stack{{lxb_dom_interface_node(frame_->doc), false}};  // in a shadow tree
    while (!stack.empty()) {
        const auto [n, shadow] = stack.back();
        stack.pop_back();
        if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            if (!shadow && n->local_name == LXB_TAG_STYLE) {
                mix("style");
                mix(attr(n, "media"));
                mix(text_content(n));
            } else if (!shadow && n->local_name == LXB_TAG_LINK) {
                std::string rel = attr(n, "rel");
                for (char &c : rel) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (rel.find("stylesheet") != std::string::npos) {
                    mix("link");
                    mix(attr(n, "href"));
                    mix(attr(n, "media"));
                    mix(rel);
                    mix(has_attr(n, "disabled") ? "off" : "on");
                }
            }
            auto sr = frame_->shadow_roots.find(n);
            if (sr != frame_->shadow_roots.end()) {
                trees.insert(tree_id(sr->second));
                stack.push_back({sr->second, true});
            }
        }
        // Children pushed last first, so they come out in order.
        for (lxb_dom_node_t *c = n->last_child; c != nullptr; c = c->prev) stack.push_back({c, shadow});
    }
    for (int t : trees) mix(std::to_string(t));
    for (const auto &[node, text] : frame_->adopted_css)
        if (node->type == LXB_DOM_NODE_TYPE_DOCUMENT) mix(text);
    return h;
}

void View::forget(const litehtml::element::ptr &el) {
    auto it = node_of_.find(el.get());
    if (it != node_of_.end()) {
        auto e = el_of_.find(it->second);
        if (e != el_of_.end() && e->second == el) el_of_.erase(e);
        node_of_.erase(it);
    }
    for (const auto &c : el->children()) forget(c);
}

namespace {

// Attributes no selector of the page tests that change nothing drawn either.
bool inert_attr(const std::string &a) {
    if (a.rfind("aria-", 0) == 0 || a.rfind("data-", 0) == 0 || a.rfind("on", 0) == 0) return true;
    static const std::set<std::string> kInert = {"tabindex", "title", "role", "nonce", "draggable", "spellcheck", "translate",
                                                 "autocomplete", "jsaction", "jscontroller", "jsname", "jsmodel", "jsdata",
                                                 "jslog", "slot", "part", "is", "itemprop", "itemscope", "itemtype", "rel",
                                                 "target", "download", "referrerpolicy", "crossorigin", "loading", "decoding",
                                                 "fetchpriority", "autoplay", "muted", "playsinline", "preload", "controlslist",
                                                 "x-webkit-airplay", "allow", "allowfullscreen", "sandbox", "name", "for",
                                                 "form", "inputmode", "enterkeyhint", "elementtiming", "importance"};
    return kInert.count(a) != 0;
}

// Attributes read by nothing but selectors: everything but those that mean something in HTML.
bool selector_only_attr(const std::string &a) {
    static const std::set<std::string> kRead = {
        "id", "slot", "part", "is", "value", "href", "height", "width", "size", "name", "disabled", "checked", "align", "selected",
        "inert", "bgcolor", "valign", "type", "src", "srcset", "sizes", "rows", "cols", "placeholder", "media", "label", "target",
        "start", "span", "rowspan", "colspan", "rel", "multiple", "method", "list_index", "face", "enctype", "dir", "lang", "color",
        "cellspacing", "cellpadding", "border", "background", "alt", "action", "open", "list", "wrap", "readonly", "required",
        "min", "max", "step", "pattern", "maxlength", "minlength", "contenteditable", "controls", "poster", "data", "content",
        "charset", "http-equiv", "hspace", "vspace", "nowrap", "noshade", "compact", "reversed", "text", "link", "usemap", "fill",
        "xml:lang", "popover", "shadowrootmode"};
    return a == "hidden" || (kRead.count(a) == 0 && a.rfind("lwv-", 0) != 0);
}

bool is_style_node(lxb_dom_node_t *n) {
    const std::string t = tag_name(n);
    return t == "style" || t == "link" || t == "head" || t == "title" || t == "base" || t == "meta";
}

// The parent in the flat tree the layout follows: a shadow root's parent is its host.
lxb_dom_node_t *flat_parent(lxb_dom_node_t *n) {
    if (n->parent != nullptr) return n->parent;
    return shadow_host(n);
}

}  // namespace

namespace {

bool key_matches(const std::set<std::string> &keys, const litehtml::element &el) {
    if (keys.count("*")) return true;
    if (keys.count(litehtml::_s(el.tag()))) return true;
    const char *id = el.get_attr("id");
    if (id != nullptr && keys.count(std::string("#") + id)) return true;
    for (auto it = keys.lower_bound("["); it != keys.end() && (*it)[0] == '['; ++it) {
        if (el.get_attr(it->c_str() + 1) != nullptr) return true;
    }
    const char *cls = el.get_attr("class");
    if (cls == nullptr) return false;
    const std::string c = cls;
    for (size_t i = 0; i < c.size();) {
        while (i < c.size() && std::isspace(static_cast<unsigned char>(c[i]))) ++i;
        size_t j = i;
        while (j < c.size() && !std::isspace(static_cast<unsigned char>(c[j]))) ++j;
        if (j > i && keys.count("." + c.substr(i, j - i))) return true;
        i = j;
    }
    return false;
}

// The keys an element has: "*", its tag, "#id", ".class"es, and those of attrs ("[name") that it has.
template <class Fn>
void keys_of(const litehtml::element &el, const std::vector<std::string> &attrs, const Fn &fn) {
    fn("*");
    fn(litehtml::_s(el.tag()));
    if (const char *id = el.get_attr("id")) fn(std::string("#") + id);
    for (const auto &a : attrs)
        if (el.get_attr(a.c_str() + 1) != nullptr) fn(a);
    const char *c = el.get_attr("class");
    while (c != nullptr && *c != '\0') {
        while (std::isspace(static_cast<unsigned char>(*c)) != 0) ++c;
        const char *from = c;
        while (*c != '\0' && std::isspace(static_cast<unsigned char>(*c)) == 0) ++c;
        if (c > from) fn("." + std::string(from, c));
    }
}

}  // namespace

bool View::fail(Why why) {
    auto &st = page_.stats;
    switch (why) {
        case Why::Style: ++st.full_for_styles; break;
        case Why::Big: ++st.full_for_size; break;
        case Why::Has: ++st.full_for_has; break;
        case Why::Siblings: ++st.full_for_siblings; break;
        case Why::Root: case Why::Other: ++st.full_for_other; break;
    }
    return false;
}

// What changed, for the timing log.
std::string View::changes_text() const {
    std::string d = "changes:";
    for (const auto &[cn, ch] : frame_->changes) {
        if (d.size() > 400) break;
        d += " " + tag_name(cn);
        const std::string c = attr(cn, "class");
        if (!c.empty()) d += "." + c.substr(0, c.find(' '));
        if (ch.subtree) d += "[subtree]";
        if (ch.children) d += "[children]";
        for (const auto &an : ch.attrs) d += "@" + an;
    }
    return d;
}

bool View::update() {
    if (frame_->changes.empty()) return true;  // only versions moved (nothing drawn changed)
    root_tree_.clear();
    // A parent element whose children came or went keeps the elements of the others ("relisted");
    // anything else changed is built again from the nearest node with an element of its own.
    auto relistable = [&](lxb_dom_node_t *n) -> lxb_dom_node_t * {
        if (n->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT) {
            lxb_dom_node_t *host = shadow_host(n);  // a shadow root: its host shows its children
            return host != nullptr && el_of_.count(host) ? host : nullptr;
        }
        if (n->type != LXB_DOM_NODE_TYPE_ELEMENT || !el_of_.count(n) || frame_->shadow_roots.count(n)) return nullptr;
        static const std::set<std::string> kWhole = {"script", "style", "textarea", "title", "slot", "svg", "video", "audio", "iframe",
                                                     "frame", "embed", "object", "select", "head"};
        return kWhole.count(tag_name(n)) ? nullptr : n;
    };
    // Other classes, inline styles and what only selectors read: the elements they matter to are styled again in place.
    std::vector<litehtml::document::attr_change> attrs;
    std::vector<litehtml::element::ptr> remake;
    bool in_place = false;
    bool rest = false;
    for (const auto &[node, change] : frame_->changes) {
        rest = rest || change.subtree || change.children;
        if (change.subtree || !is_connected(node)) continue;
        const auto it = el_of_.find(node);
        const bool here = it != el_of_.end() && node->local_name != LXB_TAG_SVG && (it->second->parent() != nullptr || it->second == doc_->root());
        for (const std::string &a : change.attrs) {
            if (here && selector_only_attr(a)) attrs.push_back({it->second, a, has_attr(node, a.c_str()) ? std::optional<std::string>(attr(node, a.c_str())) : std::nullopt});
            else rest = true;
        }
    }
    if (!attrs.empty()) {
        bool changed = false;
        in_place = doc_->change_attributes(attrs, !rest, [](const litehtml::position &) {}, changed, remake);
        if (!in_place || !remake.empty()) rest = true;
        if (changed) restyled_ = true;
    }
    if (!rest) {
        in_place_ = true;
        return true;
    }
    std::vector<lxb_dom_node_t *> wanted;
    std::set<lxb_dom_node_t *> relist_set;
    for (const auto &el : remake)
        if (const auto it = node_of_.find(el.get()); it != node_of_.end()) wanted.push_back(it->second);
    for (const auto &[node, change] : frame_->changes) {
        if (!is_connected(node)) continue;
        if (change.subtree) wanted.push_back(node);
        if (change.children && !change.subtree) {
            if (lxb_dom_node_t *r = relistable(node)) relist_set.insert(r);
            else wanted.push_back(node);
        }
        for (const std::string &a : change.attrs) {
            if (in_place && node->local_name != LXB_TAG_SVG && selector_only_attr(a)) {
                const auto it = el_of_.find(node);
                if (it != el_of_.end() && (it->second->parent() != nullptr || it->second == doc_->root())) continue;
            }
            if (selector_attrs_.count(a)) {
                // Selectors may test it on this element (and its descendants) and, through + and ~, on the
                // siblings after it.
                wanted.push_back(node);
                for (lxb_dom_node_t *s = node->next; s != nullptr; s = s->next) {
                    if (s->type == LXB_DOM_NODE_TYPE_ELEMENT) wanted.push_back(s);
                }
            } else if (!inert_attr(a)) {
                wanted.push_back(node);  // style, src, width, ...: this element's own look
            }
        }
    }
    if (!uses_.empty()) uses_changed(wanted);
    std::set<litehtml::element *> seen;
    std::vector<std::pair<lxb_dom_node_t *, litehtml::element::ptr>> anchors;
    bool styles_touched = false;  // a change in <head>, a <style> or a <link>: the styles may differ
    for (lxb_dom_node_t *n : wanted) {
        bool head = false;
        for (lxb_dom_node_t *p = n; p != nullptr && !head; p = p->parent) head = p->type == LXB_DOM_NODE_TYPE_ELEMENT && is_style_node(p);
        if (head) {
            styles_touched = true;
            continue;
        }
        lxb_dom_node_t *a = n;
        bool fresh = false;  // under a child a relisted parent gained: built with it
        while (a != nullptr && el_of_.find(a) == el_of_.end()) {
            if (a->type == LXB_DOM_NODE_TYPE_ELEMENT && is_style_node(a)) return fail(Why::Style);  // style sheets: build everything
            lxb_dom_node_t *up = flat_parent(a);
            if (up != nullptr && (relist_set.count(up) || (up->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT && relist_set.count(shadow_host(up))))) {
                fresh = true;
                break;
            }
            a = up;
        }
        if (fresh || a == nullptr) continue;  // (not drawn: display: none ancestors are still mapped)
        if (is_style_node(a)) return fail(Why::Style);
        litehtml::element::ptr el = el_of_[a];
        if (!el->parent()) {  // the root
            page_.stats.last_size = changes_text();
            return fail(Why::Root);
        }
        // Moved into a relisted parent: built there.
        if (lxb_dom_node_t *up = flat_parent(a)) {
            if (up->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT) up = shadow_host(up);
            if (up != nullptr && relist_set.count(up) && el->parent() != el_of_[up]) continue;
        }
        if (seen.insert(el.get()).second) anchors.emplace_back(a, el);
    }
    // Only the outermost of nested anchors, and relisted parents outside them.
    auto inside_anchor = [&](const litehtml::element::ptr &el) {
        for (auto p = el->parent(); p; p = p->parent()) {
            if (seen.count(p.get())) return true;
        }
        return false;
    };
    std::vector<std::pair<lxb_dom_node_t *, litehtml::element::ptr>> outer;
    for (const auto &[node, el] : anchors) {
        if (!inside_anchor(el)) outer.emplace_back(node, el);
    }
    std::vector<lxb_dom_node_t *> relists;
    for (lxb_dom_node_t *r : relist_set) {
        const auto &el = el_of_[r];
        if (!seen.count(el.get()) && !inside_anchor(el)) relists.push_back(r);
    }
    // Too much (or a style sheet among it): build everything, which is as fast and surely right.
    size_t count = 0;
    const size_t most = nodes_ / 3 + 50;
    auto count_dom = [&](lxb_dom_node_t *top) {  // what is in shadow trees too
        std::vector<lxb_dom_node_t *> stack{top};
        while (!stack.empty()) {
            lxb_dom_node_t *n = stack.back();
            stack.pop_back();
            if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) {
                if (++count > most) return false;
                if (n->local_name == LXB_TAG_STYLE || n->local_name == LXB_TAG_LINK) styles_touched = true;
                if (auto sr = frame_->shadow_roots.find(n); sr != frame_->shadow_roots.end()) {
                    stack.push_back(sr->second);
                    if (frame_->adopted_css.count(sr->second)) styles_touched = true;
                }
            }
            for (lxb_dom_node_t *c = n->first_child; c != nullptr; c = c->next) stack.push_back(c);
        }
        return true;
    };
    auto too_big = [&](lxb_dom_node_t *node) {
        page_.stats.last_size = "<" + tag_name(node) + " class=\"" + attr(node, "class").substr(0, 40) + "\"> of " +
                                std::to_string(nodes_) + " elements; " + changes_text();
        return fail(Why::Big);
    };
    for (const auto &[node, el] : outer) {
        if (!count_dom(node)) return too_big(node);
    }
    std::vector<std::vector<lxb_dom_node_t *>> relist_kids(relists.size());
    for (size_t i = 0; i < relists.size(); ++i) {
        const auto &pel = el_of_[relists[i]];
        relist_kids[i] = flat_children(relists[i]);
        for (lxb_dom_node_t *c : relist_kids[i]) {
            if (c->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
            auto it = el_of_.find(c);
            if (it != el_of_.end() && it->second->parent() == pel) continue;  // kept
            if (!count_dom(c)) return too_big(relists[i]);
        }
    }
    if (styles_touched) {
        if (style_signature() != style_sig_) return fail(Why::Style);
        // The title may have changed (it is not drawn).
        lxb_dom_node_t *t = nullptr;
        std::vector<lxb_dom_node_t *> stack{lxb_dom_interface_node(frame_->doc)};
        while (!stack.empty() && t == nullptr) {
            lxb_dom_node_t *n = stack.back();
            stack.pop_back();
            if (n->type == LXB_DOM_NODE_TYPE_ELEMENT && tag_name(n) == "title") t = n;
            if (n->type == LXB_DOM_NODE_TYPE_ELEMENT && tag_name(n) == "body") continue;
            for (lxb_dom_node_t *c = n->last_child; c != nullptr; c = c->prev) stack.push_back(c);
        }
        if (t != nullptr) title_ = text_content(t);
    }
    auto in_pre_at = [&](lxb_dom_node_t *node) {
        for (lxb_dom_node_t *p = node; p != nullptr; p = flat_parent(p)) {
            if (tag_name(p) == "pre") return true;
        }
        return false;
    };
    // The new children lists (kept elements, new ones, new text), made beside the old tree.
    struct Relist {
        litehtml::element::ptr el;
        litehtml::elements_list kids;
        std::vector<litehtml::element::ptr> added, removed, kept;
    };
    std::vector<Relist> lists;
    for (size_t i = 0; i < relists.size(); ++i) {
        lxb_dom_node_t *r = relists[i];
        Relist l;
        l.el = el_of_[r];
        const bool in_pre = in_pre_at(r);
        auto doc = doc_;
        for (lxb_dom_node_t *c : relist_kids[i]) {
            if (c->type == LXB_DOM_NODE_TYPE_TEXT || c->type == LXB_DOM_NODE_TYPE_CDATA_SECTION) {
                const std::string text = text_content(c);
                if (text.empty()) continue;
                split_text(
                    text.c_str(),
                    [&](const char *word) {
                        auto t = litehtml::make_shared<litehtml::el_text>(word, doc);
                        node_of_[t.get()] = c->parent;
                        l.kids.push_back(t);
                        l.added.push_back(t);
                    },
                    [&](const char *space) {
                        auto t = litehtml::make_shared<litehtml::el_space>(space, doc);
                        node_of_[t.get()] = c->parent;
                        l.kids.push_back(t);
                        l.added.push_back(t);
                    });
                continue;
            }
            if (c->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
            auto it = el_of_.find(c);
            if (it != el_of_.end() && it->second->parent() == l.el) {
                l.kids.push_back(it->second);
                l.kept.push_back(it->second);
            } else if (auto e = make_element(c, in_pre)) {
                l.kids.push_back(e);
                l.added.push_back(e);
            }
            if (auto e = backdrop(c)) {
                l.kids.push_back(e);
                l.added.push_back(e);
            }
        }
        // Its ::before and ::after are no nodes of the document: they stay first and last.
        for (const auto &old : l.el->children()) {
            if (old->tag() == litehtml::__tag_before_) l.kids.push_front(old);
            else if (old->tag() == litehtml::__tag_after_) l.kids.push_back(old);
        }
        std::set<litehtml::element *> now;
        for (const auto &k : l.kids) now.insert(k.get());
        for (const auto &old : l.el->children()) {
            if (!now.count(old.get())) l.removed.push_back(old);
        }
        lists.push_back(std::move(l));
    }
    // The new subtrees, made beside the old ones.
    struct Swap {
        litehtml::element::ptr old, el;
    };
    std::vector<Swap> swaps;
    for (const auto &[node, old] : outer) {
        auto el = make_element(node, in_pre_at(flat_parent(node)));
        if (!el) return fail(Why::Other);
        swaps.push_back({old, el});
    }
    // Elements outside what is built again whose selectors may match differently now: with :has(),
    // ancestors (and with + or ~, earlier siblings) of what changed; with :first-child, + and the like,
    // the kept siblings of children that came or went. The selector parts that could are tested on them
    // before and after; a different result builds everything.
    std::vector<const HasCompound *> touched;
    std::vector<char> touched_has;
    if (!has_.empty()) {
        std::vector<char> is_touched(has_.size(), 0);
        const auto each_key = [this](const litehtml::element &e, const auto &fn) { keys_of(e, has_attrs_, fn); };
        size_t left = has_.size();
        std::function<void(const litehtml::element::ptr &)> scan = [&](const litehtml::element::ptr &e) {
            if (left == 0 || e->is_text()) return;
            each_key(*e, [&](const std::string &k) {
                const auto it = has_inner_.find(k);
                if (it == has_inner_.end()) return;
                for (const size_t i : it->second)
                    if (!is_touched[i]) is_touched[i] = 1, --left;
            });
            for (const auto &c : e->children()) scan(c);
        };
        for (const auto &sw : swaps) {
            scan(sw.old);
            scan(sw.el);
        }
        for (const auto &l : lists) {
            for (const auto &e : l.added) scan(e);
            for (const auto &e : l.removed) scan(e);
        }
        for (size_t i = 0; i < has_.size(); ++i) {
            if (is_touched[i]) touched.push_back(&has_[i]);
        }
        touched_has = std::move(is_touched);
    }
    struct Probe {
        litehtml::element::ptr el;
        const litehtml::css_element_selector *compound;
        const litehtml::css_selector *selector;
        bool before;
        bool test() const {
            if (compound != nullptr) return el->select(*compound, true) != litehtml::select_no_match;
            return el->select(*selector, true) != litehtml::select_no_match;
        }
    };
    std::vector<Probe> probes;
    std::set<litehtml::element *> replaced;  // styled again anyway
    for (const auto &sw : swaps) replaced.insert(sw.old.get());
    if (!touched.empty()) {
        bool siblings = false;
        for (const HasCompound *h : touched) siblings = siblings || h->h.siblings;
        std::set<litehtml::element *> added;
        auto add = [&](const litehtml::element::ptr &e) {
            if (e->is_text() || replaced.count(e.get()) || !added.insert(e.get()).second) return;
            const size_t first = probes.size();
            keys_of(*e, has_attrs_, [&](const std::string &k) {
                const auto it = has_subject_.find(k);
                if (it == has_subject_.end()) return;
                for (const size_t i : it->second) {
                    const auto *compound = has_[i].h.compound;
                    if (touched_has[i] && std::none_of(probes.begin() + static_cast<std::ptrdiff_t>(first), probes.end(), [&](const Probe &p) { return p.compound == compound; }))
                        probes.push_back({e, compound, nullptr, false});
                }
            });
        };
        auto up_from = [&](const litehtml::element::ptr &from, bool self) {
            for (auto q = from; q; q = q->parent()) {
                if (q != from || self) add(q);
                auto parent = q->parent();
                if (!siblings || !parent) continue;
                for (const auto &c : parent->children()) {
                    if (c == q) break;
                    add(c);
                }
            }
        };
        for (const auto &sw : swaps) up_from(sw.old, false);
        for (const auto &l : lists) {
            up_from(l.el, true);
            if (siblings) {
                for (const auto &k : l.kept) add(k);
            }
        }
    }
    if (!sibling_sel_.empty()) {
        for (const auto &l : lists) {
            for (const auto &k : l.kept) {
                if (k->is_text() || replaced.count(k.get())) continue;
                for (const auto &s : sibling_sel_) {
                    if (key_matches(s.subject, *k)) probes.push_back({k, nullptr, s.s.selector, false});
                }
            }
        }
    }
    std::vector<litehtml::element::ptr> places;  // whose children are others now
    {
        const litehtml::document::still here(*doc_, doc_->root());
        for (auto &pr : probes) pr.before = pr.test();
    }
    for (auto &l : lists) {
        places.push_back(l.el);
        for (const auto &r : l.removed) forget(r);
        l.el->setChildren(l.kids);
        for (const auto &a : l.added) doc_->style_subtree(a);
    }
    for (const auto &sw : swaps) {
        auto parent = sw.old->parent();
        forget(sw.old);
        if (!parent || !parent->replaceChild(sw.old, sw.el)) return fail(Why::Other);
        places.push_back(parent);
        doc_->style_subtree(sw.el);
    }
    // Those that match differently now are made again, with what is in them; for :has() also what follows them,
    // which a rule may reach from there.
    std::set<lxb_dom_node_t *> again;
    std::optional<litehtml::document::still> here(std::in_place, *doc_, doc_->root());
    for (const auto &pr : probes) {
        if (pr.test() == pr.before) continue;
        const Why why = pr.compound != nullptr ? Why::Has : Why::Siblings;
        const auto it = node_of_.find(pr.el.get());
        if (it == node_of_.end() || !pr.el->parent()) return fail(why);
        const auto own = el_of_.find(it->second);
        if (own == el_of_.end() || own->second != pr.el || flat_parent(it->second) == nullptr) return fail(why);
        again.insert(it->second);
        if (pr.compound == nullptr) continue;
        for (lxb_dom_node_t *s = it->second->next; s != nullptr; s = s->next)
            if (el_of_.count(s)) again.insert(s);
    }
    here.reset();
    for (auto it = again.begin(); it != again.end();) {
        bool inside = false;
        for (lxb_dom_node_t *p = flat_parent(*it); p != nullptr && !inside; p = flat_parent(p)) inside = again.count(p) != 0;
        it = inside ? again.erase(it) : std::next(it);
    }
    for (lxb_dom_node_t *n : again)
        if (!count_dom(n)) return fail(Why::Big);
    for (lxb_dom_node_t *n : again) {
        const auto old = el_of_[n];
        auto el = make_element(n, in_pre_at(flat_parent(n)));
        auto parent = old->parent();
        if (!el || !parent) return fail(Why::Other);
        forget(old);
        if (!parent->replaceChild(old, el)) return fail(Why::Other);
        doc_->style_subtree(el);
        places.push_back(parent);
    }
    doc_->finish_updates(places);
    return true;
}

namespace {

// The shadow host a node's tree hangs from, or null in the document's own tree.
lxb_dom_node_t *host_of(lxb_dom_node_t *n) {
    while (n->parent != nullptr) n = n->parent;
    return shadow_host(n);
}

// Shadow-tree CSS as document CSS: :host(...) and :host become the host's tag, ::slotted(x) becomes x.
// Not scoped: a shadow tree's rules apply to the whole page, which is close enough for most components.
}  // namespace

// What is drawn inside a node: a shadow host shows its shadow tree, a <slot> the host's children
// assigned to it (or its own when none are).
std::vector<lxb_dom_node_t *> View::flat_children(lxb_dom_node_t *parent) const {
    std::vector<lxb_dom_node_t *> out;
    auto sr = frame_->shadow_roots.find(parent);
    lxb_dom_node_t *from = sr != frame_->shadow_roots.end() ? sr->second : parent;
    if (tag_name(parent) == "slot") {
        if (lxb_dom_node_t *host = host_of(parent)) {
            const std::string name = attr(parent, "name");
            for (lxb_dom_node_t *c = host->first_child; c != nullptr; c = c->next) {
                const bool match = c->type == LXB_DOM_NODE_TYPE_ELEMENT ? attr(c, "slot") == name
                                                                         : c->type == LXB_DOM_NODE_TYPE_TEXT && name.empty();
                if (match) out.push_back(c);
            }
            if (!out.empty()) return out;
        }
    }
    for (lxb_dom_node_t *c = from->first_child; c != nullptr; c = c->next) out.push_back(c);
    return out;
}

void View::add_children(lxb_dom_node_t *parent, const litehtml::element::ptr &into, bool in_pre) {
    const std::string ptag = tag_name(parent);
    const bool raw = ptag == "script" || ptag == "style" || ptag == "textarea" || ptag == "title";
    const bool closed = ptag == "details" && !has_attr(parent, "open");  // shows its first <summary> only
    bool summary = false;
    for (lxb_dom_node_t *c : flat_children(parent)) {
        if (closed) {
            if (summary || tag_name(c) != "summary") continue;
            summary = true;
        }
        if (c->type == LXB_DOM_NODE_TYPE_TEXT || c->type == LXB_DOM_NODE_TYPE_CDATA_SECTION) {
            std::string text = text_content(c);
            if (text.empty()) continue;
            auto doc = doc_;
            if (raw) {
                if (ptag == "style") text = own_css(std::move(text));
                auto t = litehtml::make_shared<litehtml::el_text>(text.c_str(), doc);
                into->appendChild(t);
                continue;
            }
            split_text(
                text.c_str(),
                [&](const char *word) {
                    auto t = litehtml::make_shared<litehtml::el_text>(word, doc);
                    node_of_[t.get()] = c->parent;
                    into->appendChild(t);
                },
                [&](const char *space) {
                    auto t = litehtml::make_shared<litehtml::el_space>(space, doc);
                    node_of_[t.get()] = c->parent;
                    into->appendChild(t);
                });
            continue;
        }
        if (c->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
        if (auto e = make_element(c, in_pre)) into->appendChild(e);
        if (auto e = backdrop(c)) into->appendChild(e);
    }
}

static litehtml::string_map attributes(lxb_dom_node_t *node) {
    litehtml::string_map attrs;
    for (lxb_dom_attr_t *a = lxb_dom_element_first_attribute(lxb_dom_interface_element(node)); a != nullptr; a = lxb_dom_element_next_attribute(a)) {
        size_t nl = 0, vl = 0;
        const lxb_char_t *n = lxb_dom_attr_qualified_name(a, &nl);
        const lxb_char_t *v = lxb_dom_attr_value(a, &vl);
        attrs[std::string(reinterpret_cast<const char *>(n), nl)] = v != nullptr ? std::string(reinterpret_cast<const char *>(v), vl) : "";
    }
    return attrs;
}

// What a <use> stands for: the element with that id in the same tree.
static lxb_dom_node_t *used_by(lxb_dom_node_t *use, const std::string &id) {
    lxb_dom_node_t *root = use;
    while (root->parent != nullptr) root = root->parent;
    for (lxb_dom_node_t *n = root; n != nullptr;) {
        if (n->type == LXB_DOM_NODE_TYPE_ELEMENT && attr(n, "id") == id) return n;
        if (n->first_child != nullptr) {
            n = n->first_child;
            continue;
        }
        while (n != root && n->next == nullptr) n = n->parent;
        n = n != root ? n->next : nullptr;
    }
    return nullptr;
}
static std::string use_href(lxb_dom_node_t *use) { return has_attr(use, "href") ? attr(use, "href") : attr(use, "xlink:href"); }

// The <svg>s to be made again as what they use changed, or came.
void View::uses_changed(std::vector<lxb_dom_node_t *> &wanted) const {
    bool other = false, more = false;
    for (const auto &[node, change] : frame_->changes) {
        more = more || change.children || change.subtree || std::find(change.attrs.begin(), change.attrs.end(), "id") != change.attrs.end();
        for (lxb_dom_node_t *n = node; n != nullptr && !other; n = n->parent) other = used_.count(n) != 0;
    }
    if (other) wanted.insert(wanted.end(), uses_.begin(), uses_.end());
    else if (more)
        for (lxb_dom_node_t *svg : uses_missing_) {
            bool came = false;
            for (lxb_dom_node_t *n = svg; n != nullptr && !came;) {
                if (n->type == LXB_DOM_NODE_TYPE_ELEMENT && tag_name(n) == "use")
                    if (const std::string href = use_href(n); href.size() > 1 && href[0] == '#') came = used_by(n, href.substr(1)) != nullptr;
                if (n->first_child != nullptr) {
                    n = n->first_child;
                    continue;
                }
                while (n != svg && n->next == nullptr) n = n->parent;
                n = n != svg ? n->next : nullptr;
            }
            if (came) wanted.push_back(svg);
        }
    std::erase_if(wanted, [](lxb_dom_node_t *n) { return !is_connected(n); });
}

// An inline <svg>: drawn whole from its markup, whose shapes are also elements of their own below it, for the
// page's style sheets to paint them (litehtml's el_svg puts the two together). A change inside builds the
// <svg> again: its shapes are not in el_of_.
void View::add_shapes(lxb_dom_node_t *svg, const litehtml::element::ptr &e, const litehtml::string_map &attrs) {
    std::string source;
    std::vector<litehtml::element::ptr> shapes;
    auto start_tag = [&](const std::string &tag, const litehtml::string_map &as, const std::string &mark) {
        source += '<' + tag;
        for (const auto &[name, v] : as) {
            source += ' ' + name + "=\"";
            for (char ch : v) {
                if (ch == '"') source += "&quot;";
                else if (ch == '&') source += "&amp;";
                else if (ch != litehtml::element::svg_style_mark) source += ch;
            }
            source += '"';
        }
        source += litehtml::element::svg_style_mark + mark + ";>";
    };
    uses_.erase(svg), uses_missing_.erase(svg);
    std::vector<lxb_dom_node_t *> using_now;  // what is being put in a <use>'s place, which may use more
    std::function<void(lxb_dom_node_t *, const litehtml::element::ptr &, int, bool)> inside, put, use;
    const auto shape_of = [&](const std::string &tag, const std::string &as_tag, const litehtml::string_map &as, const litehtml::element::ptr &into) -> litehtml::element::ptr {
        auto shape = doc_->create_element(as_tag.c_str(), as);
        if (!shape) return nullptr;
        start_tag(tag, as, std::to_string(shapes.size()));
        shapes.push_back(shape);
        into->appendChild(shape);
        for (const char *paint : {"fill", "stroke", "stop-color", "color", "stroke-width", "fill-opacity", "stroke-opacity", "opacity", "stop-opacity", "stroke-dasharray", "stroke-dashoffset"})
            if (const auto it = as.find(paint); it != as.end() && it->second.find("var(") != std::string::npos) shape->attribute_hint(paint, it->second);
        return shape;
    };
    use = [&](lxb_dom_node_t *c, const litehtml::element::ptr &into, int depth, bool) {
        const std::string href = use_href(c);
        const size_t hash = href.find('#');
        uses_.insert(svg);
        if (hash == std::string::npos || source.size() > (size_t{2} << 20)) return;
        const std::string id = href.substr(hash + 1);
        lxb_dom_node_t *target = hash == 0 ? used_by(c, id) : nullptr;
        std::string text;  // of one in another file
        if (hash > 0) {
            const std::string *file = page_.sprite(frame_, frame_->resolve(href.substr(0, hash)));
            if (file != nullptr) text = svg_element(*file, id);
        }
        if (target == nullptr && text.empty()) {
            uses_missing_.insert(svg);
            return;
        }
        litehtml::string_map as = attributes(c), size;
        const auto number = [&](const char *n) { const auto it = as.find(n); return it != as.end() ? std::strtod(it->second.c_str(), nullptr) : 0.0; };
        if (const double x = number("x"), y = number("y"); x != 0 || y != 0) as["transform"] += " translate(" + std::to_string(x) + " " + std::to_string(y) + ")";
        for (const char *n : {"width", "height"})
            if (const auto it = as.find(n); it != as.end()) size[n] = it->second;
        for (const char *n : {"x", "y", "width", "height", "href", "xlink:href"}) as.erase(n);
        const auto group = shape_of("g", "g", as, into);
        if (!group) return;
        if (using_now.empty()) shape_els_[c] = group;
        if (target == nullptr) {
            if (text.compare(0, 4, "<svg") == 0 && !size.empty()) {
                std::string of = "<svg";
                for (const auto &[n, v] : size) of += " " + n + "=\"" + v + "\"";
                text = of + text.substr(4);
            }
            for (char ch : text)
                if (ch != litehtml::element::svg_style_mark) source += ch;
        } else if (std::find(using_now.begin(), using_now.end(), target) == using_now.end()) {
            used_.insert(target);
            using_now.push_back(target);
            const std::string tag = tag_name(target);
            if (tag == "symbol" || tag == "svg") {
                litehtml::string_map own = attributes(target);
                own.erase("id");
                for (const auto &[n, v] : size) own[n] = v;
                if (const auto box = shape_of("svg", "g", own, group)) inside(target, box, depth + 1, false);
                source += "</svg>";
            } else {
                put(target, group, depth + 1, false);
            }
            using_now.pop_back();
        }
        source += "</g>";
    };
    put = [&](lxb_dom_node_t *c, const litehtml::element::ptr &into, int depth, bool text) {
        size_t len = 0;
        const lxb_char_t *q = lxb_dom_element_qualified_name(lxb_dom_interface_element(c), &len);
        if (q == nullptr) return;
        const std::string tag(reinterpret_cast<const char *>(q), len);
        if (tag == "script" || tag == "foreignObject") return;
        if (tag == "style") {
            source += serialize(c, true);
            return;
        }
        if (tag == "use") return use(c, into, depth, text);
        const litehtml::string_map as = attributes(c);
        const auto shape = shape_of(tag, tag == "a" || tag == "title" || tag == "image" || tag == "svg" ? "g" : tag, as, into);
        if (!shape) return;
        if (using_now.empty()) shape_els_[c] = shape;
        inside(c, shape, depth + 1, text || tag == "text");
        source += "</" + tag + '>';
    };
    inside = [&](lxb_dom_node_t *n, const litehtml::element::ptr &into, int depth, bool text) {
        for (lxb_dom_node_t *c = n->first_child; c != nullptr; c = c->next) {
            if (text && c->type == LXB_DOM_NODE_TYPE_TEXT) source += serialize(c, true);
            if (c->type == LXB_DOM_NODE_TYPE_ELEMENT && depth <= 200) put(c, into, depth, text);
        }
    };
    start_tag("svg", attrs, "r");
    inside(svg, e, 0, false);
    source += "</svg>";
    e->set_svg_source(std::move(source), std::move(shapes));
}

// The backdrop of a modal dialog, over what is behind it; a click on it is on the dialog, as in browsers.
litehtml::element::ptr View::backdrop(lxb_dom_node_t *c) {
    for (const auto &l : frame_->layers) {
        if (l.node != c || !l.modal || !has_attr(c, "open")) continue;
        auto e = doc_->create_element("lwv-backdrop", {});
        if (e) {
            node_of_[e.get()] = c;
            e->set_trees(tree_of(c), -1, -1);
        }
        return e;
    }
    return nullptr;
}

// The number litehtml knows a shadow tree by: the same for all with the same style sheets (a component's), which
// then are there once however many there are. The document's is 0.
int View::tree_id(lxb_dom_node_t *root) const {
    if (auto it = root_tree_.find(root); it != root_tree_.end()) return it->second;
    std::string key;
    for (lxb_dom_node_t *n = root; n != nullptr;) {
        if (n->type == LXB_DOM_NODE_TYPE_ELEMENT && (n->local_name == LXB_TAG_STYLE || n->local_name == LXB_TAG_LINK))
            key += attr(n, "rel") + "\n" + attr(n, "href") + "\n" + attr(n, "media") + "\n" + (n->local_name == LXB_TAG_STYLE ? text_content(n) : "") + "\n";
        if (n->first_child != nullptr) {
            n = n->first_child;
            continue;
        }
        while (n != root && n->next == nullptr) n = n->parent;
        n = n != root ? n->next : nullptr;
    }
    if (auto it = frame_->adopted_css.find(root); it != frame_->adopted_css.end()) key += it->second;
    const int id = tree_ids_.try_emplace(std::move(key), static_cast<int>(tree_ids_.size()) + 1).first->second;
    root_tree_[root] = id;
    return id;
}
int View::tree_of(lxb_dom_node_t *n) const {
    if (frame_->shadow_roots.empty()) return 0;
    while (n->parent != nullptr) n = n->parent;
    return n->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT && shadow_host(n) != nullptr ? tree_id(n) : 0;
}
// Which of its tree's style sheets an element is, from the start.
int View::style_place(lxb_dom_node_t *c) const {
    lxb_dom_node_t *root = c;
    while (root->parent != nullptr) root = root->parent;
    int at = 0;
    for (lxb_dom_node_t *n = root; n != nullptr && n != c;) {
        if (n->type == LXB_DOM_NODE_TYPE_ELEMENT && (n->local_name == LXB_TAG_STYLE || n->local_name == LXB_TAG_LINK)) ++at;
        if (n->first_child != nullptr) {
            n = n->first_child;
            continue;
        }
        while (n != root && n->next == nullptr) n = n->parent;
        n = n != root ? n->next : nullptr;
    }
    return at;
}

litehtml::element::ptr View::make_element(lxb_dom_node_t *c, bool in_pre) {
    {
        const std::string tag = tag_name(c);
        if (tag.empty() || tag == "noscript" || tag == "template") return nullptr;
        litehtml::string_map attrs = attributes(c);
        for (const auto &l : frame_->layers)
            if (l.node == c) attrs["lwv-layer"] = l.modal ? "modal" : "popover";
        if (tag == "video" || tag == "audio") {
            auto it = frame_->media_ids.find(c);
            attrs["src"] = "lwv-media:" + std::to_string(it != frame_->media_ids.end() ? it->second : 0);
        } else if (tag == "iframe" || tag == "frame") {
            auto it = frame_->children.find(c);
            char key[48];
            std::snprintf(key, sizeof key, "lwv-frame:%p", it != frame_->children.end() ? static_cast<void *>(it->second) : nullptr);
            attrs["src"] = key;
        } else if (tag == "canvas") {
            // Its attributes are the size of its picture, not of its box (which has it when CSS says nothing)
            auto size = [&](const char *name, int other) {
                const auto a = attrs.find(name);
                if (a == attrs.end()) return other;
                char *end = nullptr;
                const long v = std::strtol(a->second.c_str(), &end, 10);
                attrs.erase(a);
                return end != a->second.c_str() && v >= 0 ? static_cast<int>(std::min(v, 65535L)) : other;
            };
            const int w = size("width", 300), h = size("height", 150);
            char key[80];
            std::snprintf(key, sizeof key, "lwv-canvas:%p:%dx%d", static_cast<void *>(c), w, h);
            attrs["src"] = key;
        } else if (tag == "embed" || tag == "object") {
            attrs.erase("src");
        } else if (const auto chosen = tag == "img" ? frame_->chosen_images.find(c) : frame_->chosen_images.end(); chosen != frame_->chosen_images.end()) {
            char density[48];
            std::snprintf(density, sizeof density, "lwv-density:%.6f:", chosen->second.second);
            attrs["src"] = density + chosen->second.first;
        } else if (tag == "img" && attrs.count("src") == 0 && attrs.count("srcset") != 0) {
            // The first candidate of srcset when there is no src.
            std::string first = attrs["srcset"];
            first = first.substr(first.find_first_not_of(" \t\n"));
            attrs["src"] = first.substr(0, first.find_first_of(" \t\n,"));
        }
        if (tag == "ol" && attrs.count("type")) {  // type="a" and "A" differ, which selectors do not tell
            const std::string t = attrs["type"];
            attrs["lwv-type"] = t == "A" || t == "I" ? t + "_" : t;
        }
        if (tag == "option") {  // chosen by a script or in the list, whatever its attribute says
            if (auto v = frame_->values.find(c); v != frame_->values.end()) {
                if (v->second == "1") attrs["selected"] = "";
                else attrs.erase("selected");
            }
        }
        // The node tree it is in, the one it hosts, and the one whose slot shows it.
        const int own = tree_of(c);
        int hosted = -1, slot = -1;
        if (auto sr = frame_->shadow_roots.find(c); sr != frame_->shadow_roots.end()) {
            hosted = tree_id(sr->second);
            attrs["lwv-host"] = "";
        }
        if (auto sr = c->parent != nullptr ? frame_->shadow_roots.find(c->parent) : frame_->shadow_roots.end(); sr != frame_->shadow_roots.end()) {
            slot = tree_id(sr->second);
            attrs["lwv-slotted"] = "";
        }
        if (own != 0)
            if (auto part = attrs.find("part"); part != attrs.end()) attrs["lwv-part"] = part->second;
        // Trees of the same styles are one to litehtml, and give them once.
        const bool again = own != 0 && (tag == "style" || tag == "link") && !styled_.insert({own, style_place(c)}).second;
        if (again || (tag == "link" && attrs.count("disabled") != 0)) attrs.erase("rel");
        auto e = doc_->create_element(tag.c_str(), attrs);
        if (!e) return nullptr;
        e->set_trees(own, hosted, slot);
        node_of_[e.get()] = c;
        el_of_[c] = e;
        if (again) return e;
        if (tag == "svg") {  // drawn whole from its markup (svg_load), not as boxes
            add_shapes(c, e, attrs);
            return e;
        }
        if (tag == "video" || tag == "audio" || tag == "iframe" || tag == "frame" || tag == "embed") return e;  // replaced: no children shown
        add_children(c, e, in_pre || tag == "pre");
        return e;
    }
}

// --- Page::Impl --------------------------------------------------------------------------------------

View *Page::Impl::view(Frame *f) {
    auto it = views.find(f);
    if (it != views.end()) return it->second.get();
    auto v = std::make_unique<View>(*this, f);
    View *raw = v.get();
    views[f] = std::move(v);
    return raw;
}

size_t Page::Impl::image_id(Frame *f, const std::string &src, const std::string &base) {
    std::string key;
    ImageEntry e;
    if (src.rfind("lwv-media:", 0) == 0) {
        e.kind = ImageEntry::Kind::Media;
        e.media = std::atoi(src.c_str() + 10);
        key = src;
    } else if (src.rfind("lwv-canvas:", 0) == 0) {
        e.kind = ImageEntry::Kind::Canvas;
        void *p = nullptr;
        std::sscanf(src.c_str() + 11, "%p:%fx%f", &p, &e.width, &e.height);
        e.canvas = static_cast<lxb_dom_node_t *>(p);
        key = src;
    } else if (src.rfind("lwv-frame:", 0) == 0) {
        e.kind = ImageEntry::Kind::Frame;
        void *p = nullptr;
        std::sscanf(src.c_str() + 10, "%p", &p);
        for (auto &fr : b.frames) {
            if (fr.get() == p) e.frame = fr.get();
        }
        key = src;
    } else if (src.rfind("lwv-density:", 0) == 0) {
        const size_t colon = src.find(':', 12);
        e.density = std::max(0.01f, static_cast<float>(std::atof(src.c_str() + 12)));
        key = src;
        e.url = src.substr(colon + 1);
        if (e.url.empty()) return 0;
    } else {
        Frame tmp;
        tmp.base_url = base.empty() ? f->base_url : base;
        key = src.rfind("data:", 0) == 0 ? src : tmp.resolve(src);
        if (key.empty()) return 0;
        e.url = key;
    }
    auto it = image_index.find(key);
    if (it != image_index.end()) {
        ImageEntry &old = images[it->second];
        if (old.kind == ImageEntry::Kind::Frame) old.frame = e.frame;
        return it->second + 1;
    }
    const size_t index = images.size();
    images.push_back(e);
    image_index[key] = index;
    if (e.kind != ImageEntry::Kind::Url) return index + 1;

    // Fetched; the page is laid out again when its size is known.
    std::weak_ptr<bool> live = alive;
    images[index].loading = true;
    key = images[index].url;
    if (key.rfind("data:", 0) == 0) {
        // (The page may go while a worker is at it: that uses the browser alone, which waits for its workers.)
        b.work([this, browser = &b, key, live, index] {
            auto body = std::make_shared<const std::string>(data_url_bytes(key));
            browser->enqueue([this, live, index, body] {
                if (!live.expired()) picture_came(index, body);
            });
        });
        return index + 1;
    }
    b.image_bytes(f, key, [this, live, index](std::shared_ptr<const std::string> body) {
        if (body && !live.expired()) picture_came(index, body);
    });
    return index + 1;
}

void Page::Impl::picture_came(size_t index, std::shared_ptr<const std::string> bytes) {
    if (index >= images.size()) return;
    ImageEntry &e = images[index];
    e.loading = false;
    int w = 0, h = 0;
    if (!Svg::sniff(*bytes) && image_dimensions(*bytes, &w, &h)) {
        e.bytes = std::move(bytes);
        e.natural_width = static_cast<float>(w) / e.density;
        e.natural_height = static_cast<float>(h) / e.density;
        relayout = true;
        return;
    }
    // One whose size only decoding tells (an SVG document, drawn at its own size): kept.
    std::weak_ptr<bool> live = alive;
    b.work([this, browser = &b, from = &decoder, live, index, bytes] {
        auto img = decode(*from, *bytes);
        browser->enqueue([this, live, index, img, bytes] {
            if (live.expired() || index >= images.size() || !img) return;
            ImageEntry &e = images[index];
            e.image = !Svg::has_text(*bytes) ? img : Svg::lettered(img, *bytes, static_cast<float>(img->width) / img->density, static_cast<float>(img->height) / img->density,
                                                                   Color{0, 0, 0, 255}, Svg::Fill::Keep, {}, text_source(b.main));
            e.decoded = 1;
            e.shape_only = img->shape_only;
            if (Svg::sniff(*bytes)) e.drawing = bytes, e.drawn = kSvgDensity;
            e.natural_width = static_cast<float>(img->width) / img->density / e.density;
            e.natural_height = static_cast<float>(img->height) / img->density / e.density;
            relayout = true;
        });
    });
}

// The picture, to be drawn w by h (all of it): what is decoded, and on its way if that is none or too little.
std::shared_ptr<const Image> Page::Impl::pixels(size_t index, float w, float h) {
    ImageEntry &e = images[index];
    e.used = recording;
    if (e.bytes && e.natural_width > 0 && e.natural_height > 0) {
        // The screen has more pixels than the page has CSS pixels.
        const float scale = std::max(1.0f, 1920.0f / static_cast<float>(std::max(1, b.opt.viewport_width)));
        const float need = std::max(w * scale / (e.natural_width * e.density), h * scale / (e.natural_height * e.density));
        float part = 1;
        while (part > 1.0f / 64 && need <= part / 2 && std::min(e.natural_width, e.natural_height) * e.density * part > 32) part /= 2;
        if (part > e.decoded && !e.decoding) decode_picture(index, part);
    }
    if (e.drawing && !e.decoding && e.image && e.natural_width > 0 && e.natural_height > 0) {
        const float scale = std::max(1.0f, 1920.0f / static_cast<float>(std::max(1, b.opt.viewport_width)));
        const float need = std::min(w / e.natural_width, h / e.natural_height) * scale;
        if (need > e.drawn * 1.05f) draw_larger(index, std::exp2(std::ceil(std::log2(need))));
    }
    return e.image;
}

void Page::Impl::draw_larger(size_t index, float pixels) {
    ImageEntry &e = images[index];
    e.decoding = true;
    e.drawn = pixels;
    const float k = std::min(pixels, 2048 / std::max(e.natural_width, e.natural_height));  // (as large as they get)
    std::weak_ptr<bool> live = alive;
    b.work([this, browser = &b, live, index, k, bytes = e.drawing, w = e.natural_width, h = e.natural_height] {
        const auto svg = live.expired() ? nullptr : Svg::parse(*bytes);
        const auto img = svg ? svg->raster(static_cast<int>(std::ceil(w * k)), static_cast<int>(std::ceil(h * k)), Color{0, 0, 0, 255}, Svg::Fill::Keep, {}, k) : nullptr;
        browser->enqueue([this, live, index, img, bytes] {
            if (live.expired() || index >= images.size()) return;
            ImageEntry &e = images[index];
            e.decoding = false;
            if (!img || !e.image || img->width <= e.image->width) return;
            e.image = !Svg::has_text(*bytes) ? img : Svg::lettered(img, *bytes, e.natural_width * e.density, e.natural_height * e.density, Color{0, 0, 0, 255}, Svg::Fill::Keep, {}, text_source(b.main));
            rerecord = true;
        });
    });
}

void Page::Impl::decode_picture(size_t index, float part) {
    ImageEntry &e = images[index];
    e.decoding = true;
    std::weak_ptr<bool> live = alive;
    const int most_w = part < 1 ? static_cast<int>(std::ceil(e.natural_width * e.density * part)) : 0;
    const int most_h = part < 1 ? static_cast<int>(std::ceil(e.natural_height * e.density * part)) : 0;
    b.work([this, browser = &b, from = &decoder, live, index, part, most_w, most_h, bytes = e.bytes] {
        std::shared_ptr<const Image> img = live.expired() ? nullptr : from->decode(*bytes, most_w, most_h);
        browser->enqueue([this, live, index, part, img] {
            if (live.expired() || index >= images.size()) return;
            ImageEntry &e = images[index];
            e.decoding = false;
            if (!img || img->width <= 0 || img->height <= 0) {
                e.bytes = nullptr;  // not a picture after all: as one that did not load
                e.natural_width = e.natural_height = 0;
                relayout = true;
                return;
            }
            // Turned as its file says (a photo's orientation): its sides are the other way round.
            if ((img->width > img->height) != (e.natural_width > e.natural_height) && img->width != img->height && std::fabs(e.natural_width - e.natural_height) > 1) {
                std::swap(e.natural_width, e.natural_height);
                relayout = true;
            }
            auto sized = std::const_pointer_cast<Image>(img);  // the decoder made it for us alone
            sized->density = static_cast<float>(img->width) / e.natural_width;
            e.image = std::move(sized);
            e.decoded = part;
            rerecord = true;
        });
    });
}

// After a recording: pictures it did not draw go, the longest unused first, until little is kept of them.
void Page::Impl::let_go() {
    constexpr size_t kKept = size_t{24} << 20;
    std::vector<ImageEntry *> idle;
    size_t bytes = 0;
    for (ImageEntry &e : images) {
        if (!e.image || !e.bytes || e.used == recording) continue;
        idle.push_back(&e);
        bytes += e.image->rgba.size();
    }
    if (bytes <= kKept) return;
    std::sort(idle.begin(), idle.end(), [](const ImageEntry *a, const ImageEntry *b) { return a->used < b->used; });
    std::set<const Image *> gone;
    for (ImageEntry *e : idle) {
        if (bytes <= kKept) break;
        bytes -= e->image->rgba.size();
        gone.insert(e->image.get());
        e->image = nullptr;
        e->decoded = 0;
    }
    std::erase_if(tinted, [&](const auto &x) { return gone.count(x.first.first) != 0; });
    std::erase_if(changed, [&](const auto &x) {
        if (gone.count(x.first.first) == 0) return false;
        if (x.second.image) changed_bytes -= std::min(changed_bytes, x.second.image->rgba.size());
        return true;
    });
}

// SVG documents with nanosvg, at twice their size; everything else with the app's decoder.
std::shared_ptr<const Image> Page::Impl::decode(ImageDecoder &decoder, const std::string &bytes) {
    if (Svg::sniff(bytes)) {
        auto svg = Svg::parse(bytes);
        if (!svg) return nullptr;
        auto pic = svg->raster(static_cast<int>(std::ceil(svg->width() * kSvgDensity)), static_cast<int>(std::ceil(svg->height() * kSvgDensity)),
                               Color{0, 0, 0, 255}, Svg::Fill::Keep, {}, kSvgDensity);
        if (!pic || svg->sized()) return pic;
        auto shape = std::make_shared<Image>(*pic);
        shape->shape_only = true;
        return shape;
    }
    return decoder.decode(bytes, 0, 0);
}

// --- style sheets --------------------------------------------------------------------------------------

void Page::Impl::fetch_sheet(Frame *f, const std::string &full) {
    if (css.count(full) != 0 || !css_loading.insert(full).second) return;
    HttpRequest req;
    req.url = full;
    req.headers.emplace_back("Accept", "text/css,*/*;q=0.1");
    if (!f->referrer().empty()) req.headers.emplace_back("Referer", f->referrer());
    std::weak_ptr<bool> still = alive;
    b.start_request(f, RequestKind::Other, std::move(req),
                    [into = sheets, full](const std::shared_ptr<HttpResponse> &r) {
                        const bool ok = r->status >= 200 && r->status < 300;
                        std::string text = ok ? own_css(r->body) : std::string();
                        std::lock_guard<std::mutex> lock(into->mutex);
                        into->ready[full] = {std::move(text), ok};
                        into->came.notify_all();
                    },
                    [this, still](HttpResponse &) {
                        if (!still.expired()) take_sheets();
                    });
}

const std::string *Page::Impl::sprite(Frame *f, const std::string &url) {
    if (url.rfind("http", 0) != 0) return nullptr;
    const auto [it, fresh] = sprites.try_emplace(url);
    if (!fresh) return it->second.empty() ? nullptr : &it->second;
    HttpRequest req;
    req.url = url;
    req.headers.emplace_back("Accept", "image/svg+xml,*/*;q=0.5");
    if (!f->referrer().empty()) req.headers.emplace_back("Referer", f->referrer());
    b.fetch_async(f, RequestKind::Other, req, [this, still = std::weak_ptr<bool>(alive), url](HttpResponse &r) {
        if (still.expired() || r.status < 200 || r.status >= 300) return;
        sprites[url] = r.body;
        for (const auto &[of, v] : views) v->sprite_came();
    });
    return nullptr;
}

void Page::Impl::take_sheets() {
    decltype(sheets->ready) ready;
    {
        std::lock_guard<std::mutex> lock(sheets->mutex);
        ready.swap(sheets->ready);
    }
    if (ready.empty()) return;
    for (auto &[url, sheet] : ready) {
        css[url] = std::move(sheet.first);
        css_loading.erase(url);
        if (!sheet.second) css_failed.insert(url);
        b.sheet_came(url, sheet.second);
    }
    // The same stylesheet texts now import more: the parsed sheets are stale, and the trees are built again.
    for (const auto &[f, v] : views) litehtml::css_cache_forget(v.get(), true);
    for (auto &f : b.frames)
        if (f->doc != nullptr) b.dom_changed(f.get());
}

// Scripts may measure the page: as in browsers they run when the sheets named before them are there.
void Page::Impl::wait_for_styles(Frame *f) {
    if (f != b.main || css_loading.empty()) return;
    std::unique_lock<std::mutex> lock(sheets->mutex);
    sheets->came.wait_until(lock, first_by, [this] { return sheets->ready.size() >= css_loading.size(); });
    lock.unlock();
    take_sheets();
}

// The sheets a new document names, all at once: it is first drawn when they are there.
void Page::Impl::fetch_sheets(Frame *f) {
    if (f == nullptr || f->doc == nullptr) return;
    lxb_dom_node_t *const root = lxb_dom_interface_node(f->doc);
    for (lxb_dom_node_t *n = root; n != nullptr;) {
        if (n->type == LXB_DOM_NODE_TYPE_ELEMENT && n->local_name == LXB_TAG_LINK && has_attr(n, "href") && !has_attr(n, "disabled")) {
            std::string rel = " " + attr(n, "rel") + " ", media = attr(n, "media");
            for (char &c : rel) c = c == '\t' || c == '\n' ? ' ' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            const std::string href = f->resolve(attr(n, "href"));
            if (rel.find(" stylesheet ") != std::string::npos && rel.find(" alternate ") == std::string::npos && media != "print" && href.rfind("http", 0) == 0) fetch_sheet(f, href);
        }
        if (n->first_child != nullptr) {
            n = n->first_child;
            continue;
        }
        while (n != root && n->next == nullptr) n = n->parent;
        n = n != root ? n->next : nullptr;
    }
}

// --- <canvas> ------------------------------------------------------------------------------------------

std::shared_ptr<const LiveImage> Page::Impl::show_canvas(Frame *f, lxb_dom_node_t *node) {
    Shown &s = canvases[{f, node}];
    if (!s.live) s.live = std::make_shared<LiveImage>();
    const auto it = f->canvases.find(node);
    refresh(s, it != f->canvases.end() ? it->second : nullptr);
    return s.live;
}

// Where nothing is drawn the colour is black, which would show around light shapes when the picture is drawn at
// another size: next to a shape it is the shape's.
static void spread_colors(Image &img) {
    const auto w = static_cast<size_t>(img.width), h = static_cast<size_t>(img.height);
    uint8_t *px = img.rgba.data();
    for (size_t y = 0; y < h; ++y) {
        uint8_t *row = px + y * w * 4;
        for (size_t x = 0; x < w; ++x) {
            uint8_t *p = row + x * 4;
            if (p[3] != 0) continue;
            const uint8_t *from = x > 0 && p[-1] != 0 ? p - 4 : x + 1 < w && p[7] != 0 ? p + 4 : y > 0 && (p - w * 4)[3] != 0 ? p - w * 4 : y + 1 < h && p[3 + w * 4] != 0 ? p + w * 4 : nullptr;
            if (from != nullptr) std::copy_n(from, 3, p);
        }
    }
}

bool Page::Impl::refresh(Shown &s, const std::shared_ptr<const canvas::Canvas> &c) {
    if (s.of.lock() == c && s.version == (c ? c->version() : 0)) return false;
    s.of = c;
    s.version = c ? c->version() : 0;
    std::shared_ptr<Image> img;
    if (c && c->width() > 0 && c->height() > 0) {
        img = std::make_shared<Image>();
        img->width = c->width();
        img->height = c->height();
        img->rgba = c->get(0, 0, c->width(), c->height());
        spread_colors(*img);
    }
    uint64_t before = 0;
    s.live->get(&before);
    s.live->set(std::move(img), before + 1);
    return true;
}

bool Page::update_canvases() {
    Impl &p = *impl_;
    bool changed = false;
    for (auto it = p.canvases.begin(); it != p.canvases.end();) {
        auto &[key, s] = *it;
        if (s.live.use_count() == 1) {  // on no display list any more
            it = p.canvases.erase(it);
            continue;
        }
        if (p.live(key.first)) {
            const auto c = key.first->canvases.find(key.second);
            changed = p.refresh(s, c != key.first->canvases.end() ? c->second : nullptr) || changed;
        }
        ++it;
    }
    return changed;
}

std::shared_ptr<const canvas::Bitmap> Page::Impl::canvas_image(const std::string &url) {
    for (size_t i = canvas_images.size(); i-- > 0;) {
        if (canvas_images[i].first != url) continue;
        std::rotate(canvas_images.begin() + static_cast<std::ptrdiff_t>(i), canvas_images.begin() + static_cast<std::ptrdiff_t>(i) + 1, canvas_images.end());
        return canvas_images.back().second;
    }
    std::shared_ptr<const Image> img;
    if (const auto known = image_index.find(url); known != image_index.end()) if (images[known->second].decoded >= 1) img = images[known->second].image;
    if (!img) {
        if (url.rfind("data:", 0) == 0) {
            img = decode(decoder, data_url_bytes(url));
        } else if (const auto it = b.image_loads.find(url); it != b.image_loads.end() && it->second.done && it->second.bytes) {
            img = decode(decoder, *it->second.bytes);
        }
    }
    if (!img || img->width <= 0 || img->height <= 0) return nullptr;
    canvas_images.emplace_back(url, canvas::premultiplied(img->rgba.data(), img->width, img->height));
    size_t bytes = 0;
    for (const auto &[u, i] : canvas_images) bytes += i->rgba.size();
    while (canvas_images.size() > 1 && (bytes > (48u << 20) || canvas_images.size() > 256)) {
        bytes -= canvas_images.front().second->rgba.size();
        canvas_images.erase(canvas_images.begin());
    }
    return canvas_images.back().second;
}

canvas::TextSize Page::Impl::canvas_text(Frame *f, const canvas::Font &font, const std::string &text, float scale, std::vector<canvas::Glyph> *glyphs) {
    canvas::TextSize out;
    View *v = view(f);
    if (v == nullptr) return out;
    const size_t index = v->font_for(font.families, font.size, font.weight, font.italic);
    if (index == 0) return out;
    FontEntry &e = font_entries[index - 1];
    out.ascent = e.up;
    out.descent = e.down;
    out.em_ascent = e.info.em_ascent > 0 ? e.info.em_ascent : font.size * 0.77f;
    each_run(e, text, [&](int part, std::string_view piece) {
        const int handle = part >= 0 ? e.parts[static_cast<size_t>(part)].handle : e.handle;
        if (glyphs != nullptr)
            fonts.letters(handle, piece, scale, [&](float pen, int w, int h, int left, int top, std::shared_ptr<const std::vector<uint8_t>> alpha) {
                glyphs->push_back({out.width + pen, w, h, static_cast<float>(left), static_cast<float>(top), std::move(alpha)});
            });
        out.width += fonts.width(handle, piece);
    });
    return out;
}

// --- the pages' fonts ----------------------------------------------------------------------------------

// Asks for a face's file, or for the next of its sources when one failed.
void Page::Impl::load_font(Frame *f, const FontPart &p) {
    const std::string key = p.rule.source_key();
    WebFont &w = web_fonts[key];
    if (w.state == WebFont::State::Loading) {
        if (w.asked_by == nullptr || (live(w.asked_by) && w.asked_by->generation == w.asked_gen)) return;
        --fonts_pending;  // whoever asked is gone, and the answer with it
    } else if (w.state != WebFont::State::None) {
        return;
    }
    while (w.source < p.rule.sources.size() && p.rule.sources[w.source].url.empty() && !fonts.has(p.rule.sources[w.source].local)) ++w.source;
    if (w.source >= p.rule.sources.size()) {
        w.state = WebFont::State::Failed;
        return;
    }
    if (p.rule.sources[w.source].url.empty()) {  // one the app has
        w.state = WebFont::State::Ready;
        font_arrived();
        return;
    }
    const std::string url = p.rule.sources[w.source].url;
    w.state = WebFont::State::Loading;
    w.asked_by = f;
    w.asked_gen = f->generation;
    ++fonts_pending;
    std::weak_ptr<bool> still = alive;
    const FontPart part = p;
    // On a worker: the file unpacked and the first face made.
    auto take = [this, still, key, part, f](std::string body) {
        b.work([this, browser = &b, still, key, part, f, body = std::move(body)] {
            std::string why;
            FontTraits traits;
            const FontBytes file = unpack_font(body, &why);
            const FontBytes face = file ? build_font(*file, static_cast<float>(part.weight), 16, part.slant, &traits, &why) : nullptr;
            browser->enqueue([this, still, key, part, f, file, face, traits, why] {
                if (still.expired()) return;
                WebFont &w = web_fonts[key];
                --fonts_pending;
                const int id = face ? fonts.add(face) : 0;
                if (id > 0) {
                    w.state = WebFont::State::Ready;
                    w.traits = traits;
                    w.file = file;
                    w.faces[w.face(part.weight, 16, part.slant)] = id;
                    font_arrived();
                    return;
                }
                if (b.opt.on_console && !why.empty()) b.opt.on_console("warn", "font " + part.rule.sources[w.source].url.substr(0, 200) + ": " + why);
                w.state = WebFont::State::None;
                ++w.source;
                if (live(f)) load_font(f, part);
            });
        });
    };
    if (url.rfind("data:", 0) == 0) {
        take(data_url_bytes(url));
        return;
    }
    HttpRequest req;
    req.url = url;
    req.headers.emplace_back("Accept", "*/*");
    if (!f->referrer().empty()) req.headers.emplace_back("Referer", f->referrer());
    b.fetch_async(f, RequestKind::Other, req, [still, take](HttpResponse &r) {
        if (still.expired()) return;
        take(r.status >= 200 && r.status < 300 ? r.body : std::string());
    });
}

// Another weight, size or slant of a font that is here.
void Page::Impl::make_face(const std::string &key, WebFont::Face which) {
    WebFont &w = web_fonts[key];
    w.faces[which] = 0;
    ++fonts_pending;
    std::weak_ptr<bool> still = alive;
    b.work([this, browser = &b, still, key, which, file = w.file] {
        const FontBytes face = file ? build_font(*file, static_cast<float>(which.weight), static_cast<float>(which.size), which.slant, nullptr, nullptr) : nullptr;
        browser->enqueue([this, still, key, which, face] {
            if (still.expired()) return;
            --fonts_pending;
            const int id = face ? fonts.add(face) : 0;
            web_fonts[key].faces[which] = id > 0 ? id : -1;
            font_arrived();
        });
    });
}

void Page::Impl::font_arrived() {
    if (!std::exchange(fonts_arrived, true)) fonts_arrived_at = std::chrono::steady_clock::now();
}

// The app's handle for a face at a size, or 0 while it is not there.
int Page::Impl::open_part(FontPart &p, float size, FontInfo *info) {
    const std::string key = p.rule.source_key();
    auto it = web_fonts.find(key);
    if (it == web_fonts.end() || it->second.state != WebFont::State::Ready) return 0;
    WebFont &w = it->second;
    size *= p.rule.size_adjust;
    int handle = 0;
    if (!w.file) {
        handle = fonts.open(p.rule.sources[w.source].local, size, p.thicken ? 700 : p.weight, p.slant || p.rule.italic, info);
    } else {
        const WebFont::Face which = w.face(p.weight, size, p.slant);
        auto face = w.faces.find(which);
        if (face == w.faces.end()) {
            make_face(key, which);
            face = w.faces.find(which);
        }
        // Until it is made, one like it: letters of the right kind, and nearly as wide.
        if (face->second == 0) {
            const auto near = [&](const WebFont::Face &f) { return (f.slant != which.slant ? 100000 : 0) + std::abs(f.weight - which.weight) * 10 + std::abs(f.size - which.size); };
            for (auto it = w.faces.begin(); it != w.faces.end(); ++it)
                if (it->second > 0 && (face->second <= 0 || near(it->first) < near(face->first))) face = it;
        }
        if (face->second <= 0) return 0;
        handle = fonts.open_added(face->second, size, info);
        p.ligatures = w.traits.ligatures;
    }
    if (handle > 0 && (p.rule.ascent || p.rule.descent || p.rule.line_gap)) {
        const float gap = p.rule.line_gap ? *p.rule.line_gap * size : info->height - info->ascent - info->descent;
        if (p.rule.ascent) info->ascent = std::round(*p.rule.ascent * size);
        if (p.rule.descent) info->descent = std::round(*p.rule.descent * size);
        info->height = info->ascent + info->descent + std::round(gap);
    }
    return handle;
}

int Page::Impl::part_for(FontEntry &e, char32_t c) {
    auto [it, fresh] = e.choice.try_emplace(c, -1);
    if (!fresh) return it->second;
    for (size_t i = 0; i < e.parts.size(); ++i) {
        FontPart &p = e.parts[i];
        if (!p.rule.has(c)) continue;
        if (p.handle > 0) {
            if (fonts.covers(p.handle, c)) return it->second = static_cast<int>(i);
        } else if (live(e.frame)) {
            load_font(e.frame, p);  // until it is here, what comes after it
        }
    }
    return -1;
}

static void put_utf8(std::string &out, char32_t c) {
    const auto more = [&](int shift) { out += static_cast<char>(0x80 | ((c >> shift) & 0x3F)); };
    if (c < 0x80) out += static_cast<char>(c);
    else if (c < 0x800) out += static_cast<char>(0xC0 | (c >> 6)), more(0);
    else if (c < 0x10000) out += static_cast<char>(0xE0 | (c >> 12)), more(6), more(0);
    else out += static_cast<char>(0xF0 | (c >> 18)), more(12), more(6), more(0);
}

// Characters that only say how others go together: joiners, marks of direction, soft hyphens.
static bool unseen(char32_t c) {
    return c == 0xAD || c == 0x34F || c == 0x61C || (c >= 0x180B && c <= 0x180F) || (c >= 0x200B && c <= 0x200F) || (c >= 0x202A && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) ||
           (c >= 0xFE00 && c <= 0xFE0F) || c == 0xFEFF || (c >= 0xE0000 && c < 0xE1000);
}

template <class Fn>
void Page::Impl::each_run(FontEntry &e, std::string_view text, Fn fn) {
    if (text.empty()) return;
    if (std::any_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) >= 0xC2; })) {
        bool any = false;
        std::string rest;
        for (size_t at = 0, from = 0; at < text.size(); from = at)
            if (unseen(next_char(text, at))) any = true;
            else rest.append(text.substr(from, at - from));
        if (any) return each_run(e, std::string_view(rest), fn);
    }
    if (e.parts.empty()) {
        fn(-1, text);
        return;
    }
    // The characters its font draws as one are one: "fi", or an icon's name.
    const auto joined = [&](int part, std::string_view piece) {
        const Ligatures *all = part >= 0 && e.spacing == 0 ? e.parts[static_cast<size_t>(part)].ligatures.get() : nullptr;
        if (all == nullptr) return fn(part, piece);
        std::string made;
        size_t done = 0;
        for (size_t at = 0; at < piece.size();) {
            const size_t start = at;
            const auto found = all->find(next_char(piece, at));
            if (found == all->end()) continue;
            for (const Ligature &one : found->second) {
                size_t to = at;
                size_t k = 0;
                while (k < one.rest.size() && to < piece.size() && next_char(piece, to) == one.rest[k]) ++k;
                if (k < one.rest.size()) continue;
                made.append(piece.substr(done, start - done));
                put_utf8(made, one.is);
                done = at = to;
                break;
            }
        }
        if (done == 0) return fn(part, piece);
        made.append(piece.substr(done));
        fn(part, std::string_view(made));
    };
    size_t from = 0;
    int in = -2;
    for (size_t at = 0; at < text.size();) {
        const size_t start = at;
        const char32_t c = next_char(text, at);
        const bool joins = in != -2 && c >= 0x300 && c < 0x370;
        const int part = joins ? in : part_for(e, c);
        if (part == in) continue;
        if (in != -2) joined(in, text.substr(from, start - from));
        in = part;
        from = start;
    }
    joined(in, text.substr(from));
}

float Page::Impl::text_width(FontEntry &e, std::string_view text) {
    float w = 0;
    each_run(e, text, [&](int part, std::string_view piece) { w += fonts.width(part >= 0 ? e.parts[part].handle : e.handle, piece); });
    return w + e.spacing * static_cast<float>(letters_in(text));
}

void Page::Impl::publish(DisplayList dl) {
    dl.version = ++version;
    auto p = std::make_shared<const DisplayList>(std::move(dl));
    std::lock_guard<std::mutex> lock(list_mutex);
    list = std::move(p);
}

// --- remote focus ------------------------------------------------------------------------------------

static bool focusable(lxb_dom_node_t *n) {
    if (n->type != LXB_DOM_NODE_TYPE_ELEMENT) return false;
    lxb_dom_element_t *e = lxb_dom_interface_element(n);
    if (e->first_attr == nullptr) {  // most elements: no attributes to look at
        return n->local_name == LXB_TAG_BUTTON || n->local_name == LXB_TAG_SELECT || n->local_name == LXB_TAG_TEXTAREA ||
               n->local_name == LXB_TAG_INPUT || n->local_name == LXB_TAG_SUMMARY || n->local_name == LXB_TAG_IFRAME;
    }
    const auto t = n->local_name;
    const bool control = t == LXB_TAG_BUTTON || t == LXB_TAG_INPUT || t == LXB_TAG_SELECT || t == LXB_TAG_TEXTAREA;
    if (control && has_attr(n, "disabled")) return false;
    if (has_attr(n, "tabindex")) return attr(n, "tabindex").find('-') == std::string::npos;  // -1: by script only
    if (t == LXB_TAG_A || t == LXB_TAG_AREA) return has_attr(n, "href");
    if (t == LXB_TAG_INPUT) return attr(n, "type") != "hidden";
    if (t == LXB_TAG_VIDEO || t == LXB_TAG_AUDIO) return has_attr(n, "controls");  // OK plays and pauses
    if (has_attr(n, "contenteditable")) {
        const std::string ce = attr(n, "contenteditable");
        if (ce.empty() || ce == "true") return true;
    }
    return control || t == LXB_TAG_SUMMARY || t == LXB_TAG_IFRAME;
}

static bool typed_into(lxb_dom_node_t *n) {
    const std::string t = tag_name(n);
    if (t == "textarea") return true;
    if (t != "input") return false;
    std::string type = attr(n, "type");
    for (char &c : type) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return type.empty() || type == "text" || type == "search" || type == "email" || type == "url" || type == "tel" ||
           type == "password" || type == "number";
}

void Page::Impl::collect_focusables(View *v, FocusList &dl) {
    focus_nodes.clear(), focus_at.clear();
    if (Frame *on = active_frame(); on != nullptr && on->focused != nullptr && typed_into(on->focused)) {
        dl.suggests = !attr(on->focused, "aria-activedescendant").empty();
        for (lxb_dom_node_t *n = on->focused; n != nullptr; n = n->parent)
            if (n->type == LXB_DOM_NODE_TYPE_ELEMENT && has_attr(n, "aria-expanded") && (n == on->focused || attr(n, "role") == "combobox")) {
                dl.suggests = attr(n, "aria-expanded") == "true";
                break;
            }
    }
    const double all[4] = {-1e9, -1e9, 2e9, 2e9};
    collect_in(b.main, v, 0, 0, all, dl, 0, {}, -1);
    dl.sticks = sticks;
    // One with nothing in it to focus takes the focus itself, as in browsers: the arrows then scroll it.
    std::vector<bool> used(dl.scrollers.size());
    for (const auto &i : dl.items)
        for (int s = i.scroller; s >= 0 && !used[s]; s = dl.scrollers[s].parent) used[s] = true;
    Frame *active = active_frame();
    for (size_t s = dl.scrollers.size(); s-- > 0;) {  // the inner ones first
        if (used[s]) continue;
        const auto &sc = dl.scrollers[s];
        dl.items.push_back({sc.box, sc.id, false, sc.fixed, sc.stick, static_cast<int>(s), true});
        if (active != nullptr && active->focused != nullptr && sc.id == reinterpret_cast<uintptr_t>(active->focused)) dl.focused = sc.id;
        for (int up = static_cast<int>(s); up >= 0 && !used[up]; up = dl.scrollers[up].parent) used[up] = true;
    }
    has_scrollers = !dl.scrollers.empty();
    for (size_t i = 0; i < focus_nodes.size(); ++i) focus_at.emplace(focus_nodes[i].node, i);
}

// Elements in frames come into the list as the main document's are: in document order, the frame's
// in place of its <iframe>, placed where the frame shows them and only where it shows them.
void Page::Impl::collect_in(Frame *f, View *v, double ox, double oy, const double clip[4], FocusList &dl, int depth, Anchor in, int outer) {
    Frame *active = active_frame();
    View::Placements memo;
    std::unordered_map<lxb_dom_node_t *, int> scroller_at;  // in dl.scrollers
    auto scroller_of = [&](lxb_dom_node_t *n) {
        int at = outer;
        if (!scroller_at.empty()) {
            v->each_scroller(n, false, [&](lxb_dom_node_t *s, const auto &) {
                auto it = scroller_at.find(s);
                if (it == scroller_at.end()) return true;
                at = it->second;
                return false;
            });
        }
        return at;
    };
    // Under a modal dialog the page waits: only the dialog is for the remote.
    lxb_dom_node_t *root = lxb_dom_interface_node(f->doc);
    for (const auto &l : f->layers)
        if (l.modal && is_connected(l.node) && has_attr(l.node, "open")) root = l.node;
    for (lxb_dom_node_t *n = root; n != nullptr;) {
        bool descend = true;
        if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            const auto t = n->local_name;
            double s[4];
            if (v->scrollable(n) && v->shown(n) && v->inner_box(n, s, &memo)) {
                const double x0 = std::max(clip[0], s[0] + ox), y0 = std::max(clip[1], s[1] + oy);
                const double x1 = std::min(clip[0] + clip[2], s[0] + ox + s[2]), y1 = std::min(clip[1] + clip[3], s[1] + oy + s[3]);
                if (x1 > x0 && y1 > y0) {
                    FocusList::Scroller sc;
                    sc.box = Box{static_cast<float>(x0), static_cast<float>(y0), static_cast<float>(x1 - x0), static_cast<float>(y1 - y0)};
                    sc.id = reinterpret_cast<uintptr_t>(n);
                    v->scroll_range(n, sc);
                    sc.parent = scroller_of(n);
                    const Anchor at = f == b.main ? v->anchor(n) : in;
                    sc.fixed = at.fixed;
                    sc.stick = at.stick;
                    scroller_at[n] = static_cast<int>(dl.scrollers.size());
                    dl.scrollers.push_back(sc);
                    focus_nodes.push_back({f, n, f->doc, f->generation});
                }
            }
            if (t == LXB_TAG_HEAD || t == LXB_TAG_TEMPLATE || t == LXB_TAG_SCRIPT || t == LXB_TAG_STYLE || t == LXB_TAG_SVG) {
                descend = false;  // nothing the remote focuses
            } else if (t == LXB_TAG_IFRAME || t == LXB_TAG_FRAME) {
                descend = false;
                auto ch = f->children.find(n);
                auto cv = ch != f->children.end() && ch->second->doc != nullptr ? views.find(ch->second) : views.end();
                double box[4];
                if (depth < 8 && cv != views.end() && v->shown(n) && v->frame_box(n, box, &memo) && box[2] > 0 && box[3] > 0) {
                    const double x0 = std::max(clip[0], box[0] + ox), y0 = std::max(clip[1], box[1] + oy);
                    const double x1 = std::min(clip[0] + clip[2], box[0] + ox + box[2]);
                    const double y1 = std::min(clip[1] + clip[3], box[1] + oy + box[3]);
                    if (x1 > x0 && y1 > y0) {
                        const double inner[4] = {x0, y0, x1 - x0, y1 - y0};
                        collect_in(ch->second, cv->second.get(), box[0] + ox, box[1] + oy, inner, dl, depth + 1,
                                   f == b.main ? v->anchor(n) : in, scroller_of(n));
                    }
                }
            } else if (focusable(n)) {
                double r[4];
                if (v->rect_of(n, r, &memo) && (v->shape_rect(n, r), r[2] > 0 && r[3] > 0) && v->shown(n)) {
                    // kept to the frame's box: half a button outside it is the half the remote can reach
                    const double x0 = std::max(clip[0], r[0] + ox), y0 = std::max(clip[1], r[1] + oy);
                    const double x1 = std::min(clip[0] + clip[2], r[0] + ox + r[2]);
                    const double y1 = std::min(clip[1] + clip[3], r[1] + oy + r[3]);
                    if (x1 > x0 && y1 > y0) {
                        const Anchor at = f == b.main ? v->anchor(n) : in;
                        dl.items.push_back({Box{static_cast<float>(x0), static_cast<float>(y0), static_cast<float>(x1 - x0),
                                                static_cast<float>(y1 - y0)},
                                            reinterpret_cast<uintptr_t>(n), typed_into(n), at.fixed, at.stick, scroller_of(n), false});
                        focus_nodes.push_back({f, n, f->doc, f->generation});
                        if (f == active && n == f->focused) dl.focused = reinterpret_cast<uintptr_t>(n);
                    }
                }
            }
        }
        if (descend && n->first_child != nullptr) {
            n = n->first_child;
        } else {
            while (n != root && n->next == nullptr) n = n->parent;
            n = n != root ? n->next : nullptr;
        }
    }
}

bool Page::Impl::live(const Frame *f) const {
    if (f == nullptr) return false;
    for (auto &fr : b.frames)
        if (fr.get() == f) return f->doc != nullptr && f->ctx != nullptr;
    return false;
}

Frame *Page::Impl::active_frame() const { return focus_frame != nullptr && live(focus_frame) ? focus_frame : b.main; }

bool Page::update_focus_list(int interval_ms) {
    Impl &p = *impl_;
    if (!p.focus_dirty) return false;
    const auto now = std::chrono::steady_clock::now();
    if (now - p.focus_made < std::chrono::milliseconds(interval_ms)) return false;
    p.focus_dirty = false;
    p.focus_made = now;
    auto list = std::make_shared<FocusList>();
    Frame *f = p.b.main;
    auto it = f != nullptr ? p.views.find(f) : p.views.end();
    if (it != p.views.end() && f->doc != nullptr) p.collect_focusables(it->second.get(), *list);
    else p.focus_nodes.clear(), p.focus_at.clear();
    Frame *af = p.active_frame();
    lxb_dom_node_t *now_focused = af != nullptr ? af->focused : nullptr;
    if (now_focused != p.focus_seen) {
        p.focus_seen = now_focused;
        if (now_focused != p.focus_asked) ++p.page_moves;
    }
    list->page_moves = p.page_moves;
    std::lock_guard<std::mutex> lock(p.list_mutex);
    p.focus_list = std::move(list);
    return true;
}

std::shared_ptr<const FocusList> Page::focus_list() const {
    std::lock_guard<std::mutex> lock(impl_->list_mutex);
    return impl_->focus_list;
}

const Page::Impl::FocusNode *Page::Impl::focus_entry(uintptr_t id) const {
    // Only of documents still shown: an id from a list made before a navigation names freed nodes.
    for (const FocusNode &e : focus_nodes) {
        if (reinterpret_cast<uintptr_t>(e.node) != id) continue;
        if (!live(e.frame) || e.frame->doc != e.doc || e.frame->generation != e.gen) return nullptr;
        return &e;
    }
    return nullptr;
}

void Page::Impl::call(const char *hook, JSValue arg, Frame *f) {
    if (f == nullptr) f = b.main;
    b.active = f;
    b.call_hook(f, hook, arg);
    JS_FreeValue(f->ctx, arg);
    b.run_jobs();
}

void Page::focus(uintptr_t id) {
    Impl &p = *impl_;
    if (p.b.main == nullptr || p.b.main->ctx == nullptr) return;
    const Impl::FocusNode *e = id != 0 ? p.focus_entry(id) : nullptr;
    if (id != 0 && e == nullptr) return;  // gone since the list was made
    Frame *f = e != nullptr ? e->frame : p.active_frame();
    lxb_dom_node_t *n = e != nullptr ? e->node : nullptr;
    // Focus going to another frame leaves the one it was in: that frame's element blurs.
    Frame *was = p.active_frame();
    p.focus_frame = f == p.b.main ? nullptr : f;
    p.focus_asked = n;
    if (was != f && was != nullptr && was->ctx != nullptr && was->focused != nullptr) p.call("focus", JS_NULL, was);
    p.call("focus", n != nullptr ? p.b.wrap(f, n) : JS_NULL, f);
}

bool Page::focused_is_text() {
    Frame *f = impl_->active_frame();
    return f != nullptr && f->focused != nullptr && typed_into(f->focused);
}

bool Page::activate() {
    Impl &p = *impl_;
    Frame *f = p.active_frame();
    if (f == nullptr || f->focused == nullptr) return false;
    const bool typed = typed_into(f->focused);  // the host opens its keyboard
    double r[4];
    auto it = p.views.find(f);
    if (it == p.views.end() || !it->second->rect_of(f->focused, r)) return typed;
    p.end_message();
    // A click at its centre: on the element itself, even when something is drawn over it. Points are
    // the frame's own (only the main document scrolls).
    const bool scrolls = f == p.b.main && !it->second->fixed(f->focused);
    const float x = static_cast<float>(r[0] + r[2] / 2) - (scrolls ? p.sx.load() : 0.f);
    const float y = static_cast<float>(r[1] + r[3] / 2) - (scrolls ? p.sy.load() : 0.f);
    JSValue el = p.b.wrap(f, f->focused);
    JSValue fn = JS_GetPropertyStr(f->ctx, f->hooks, "click");
    JSValue args[3] = {el, JS_NewFloat64(f->ctx, x), JS_NewFloat64(f->ctx, y)};
    p.b.active = f;
    JSValue res = JS_Call(f->ctx, fn, JS_UNDEFINED, 3, args);
    if (JS_IsException(res)) p.b.report_exception(f);
    JS_FreeValue(f->ctx, res);
    JS_FreeValue(f->ctx, fn);
    JS_FreeValue(f->ctx, el);
    p.b.run_jobs();
    return typed;
}

void Page::type_text(const std::string &utf8) {
    impl_->end_message();
    Frame *f = impl_->active_frame();
    if (f == nullptr || f->ctx == nullptr) return;
    impl_->call("type", JS_NewStringLen(f->ctx, utf8.data(), utf8.size()), f);
}

bool Page::suggestion_key(const std::string &key) {
    Impl &p = *impl_;
    Frame *f = p.active_frame();
    if (f == nullptr || f->ctx == nullptr || f->focused == nullptr) return false;
    JSValue fn = JS_GetPropertyStr(f->ctx, f->hooks, "suggest");
    JSValue name = JS_NewStringLen(f->ctx, key.data(), key.size());
    p.b.active = f;
    JSValue res = JS_Call(f->ctx, fn, JS_UNDEFINED, 1, &name);
    if (JS_IsException(res)) p.b.report_exception(f);
    const bool took = JS_ToBool(f->ctx, res) > 0;
    JS_FreeValue(f->ctx, res);
    JS_FreeValue(f->ctx, name);
    JS_FreeValue(f->ctx, fn);
    p.b.run_jobs();
    return took;
}

bool Page::focused_takes_lines() {
    Frame *f = impl_->active_frame();
    return f != nullptr && f->focused != nullptr && tag_name(f->focused) == "textarea";
}

void Page::make_room_for_keyboard() {
    Impl &p = *impl_;
    Frame *f = p.active_frame();
    Box at;
    if (f == nullptr || f->focused == nullptr || !p.viewport_box(f, f->focused, &at)) return;
    const float vh = static_cast<float>(p.b.opt.viewport_height);
    if (at.y + std::min(at.h, vh * 0.2f) > vh * 0.45f) scroll_by(0, at.y - vh * 0.2f);
}

void Page::edit_key(const std::string &key) {
    impl_->end_message();
    Frame *f = impl_->active_frame();
    if (f == nullptr || f->ctx == nullptr) return;
    impl_->call("key", JS_NewStringLen(f->ctx, key.data(), key.size()), f);
}

void Page::press_key(const std::string &key, Press press) {
    impl_->end_message();
    Frame *f = impl_->active_frame();
    if (f == nullptr || f->ctx == nullptr) return;
    const std::string k = (press == Press::Down ? '+' : press == Press::Held ? '=' : '-') + key;
    impl_->call("press", JS_NewStringLen(f->ctx, k.data(), k.size()), f);
}

// --- a <select>'s open list --------------------------------------------------------------------------
// Drawn here rather than as elements, which the page's scripts would see. Its rows are sized for a TV.

static constexpr float kListRow = 42, kListPad = 6, kListText = 20;

// A node's box in the main document's viewport, through the frames it is in.
bool Page::Impl::viewport_box(Frame *f, lxb_dom_node_t *node, Box *out) {
    double r[4];
    auto it = views.find(f);
    if (it == views.end() || !it->second->rect_of(node, r)) return false;
    bool scrolls = f == b.main && !it->second->fixed(node);
    for (int depth = 0; f != b.main && depth < 8; ++depth) {
        Frame *up = f->parent;
        auto uv = up != nullptr ? views.find(up) : views.end();
        double box[4];
        if (uv == views.end() || !uv->second->frame_box(f->element, box)) return false;
        r[0] += box[0];
        r[1] += box[1];
        if (up == b.main) scrolls = !uv->second->fixed(f->element);
        f = up;
    }
    *out = Box{static_cast<float>(r[0]), static_cast<float>(r[1]), static_cast<float>(r[2]), static_cast<float>(r[3])};
    if (scrolls) {
        out->x -= sx.load();
        out->y -= sy.load();
    }
    return true;
}

void Page::Impl::draw_message(DisplayList &dl) {
    Box at;
    if (!message) return;
    if (!live(message->frame) || message->frame->generation != message->gen || !viewport_box(message->frame, message->node, &at)) {
        message.reset();
        return;
    }
    if (list_fonts[0] == 0) list_fonts[0] = fonts.open("sans-serif", kListText, 400, false, &list_font_info[0]);
    const float vw = static_cast<float>(b.opt.viewport_width), vh = static_cast<float>(b.opt.viewport_height), pad = 12;
    const FontInfo &fi = list_font_info[0];
    // In lines of a comfortable width
    std::vector<std::string> lines(1);
    float widest = 0;
    size_t from = 0;
    while (from < message->text.size() && lines.size() <= 4) {
        size_t to = message->text.find(' ', from);
        if (to == std::string::npos) to = message->text.size();
        const std::string word = message->text.substr(from, to - from), more = lines.back().empty() ? word : lines.back() + " " + word;
        if (!lines.back().empty() && fonts.width(list_fonts[0], more) > 520) lines.push_back(word);
        else lines.back() = more;
        widest = std::max(widest, fonts.width(list_fonts[0], lines.back()));
        from = to + 1;
    }
    const float w = std::min(widest + 2 * pad, vw - 20), h = static_cast<float>(lines.size()) * fi.height + 2 * pad;
    const bool up = at.y + at.h + h + 12 > vh;
    const Box box{std::clamp(at.x, 10.0f, vw - w - 10), std::clamp(up ? at.y - h - 8 : at.y + at.h + 8, 4.0f, std::max(4.0f, vh - h - 4)), w, h};
    auto push = [&](Op op) {
        op.fixed = true;
        if (op.kind == Op::Kind::Text) op.clipped = true, op.clip = box;
        dl.ops.push_back(std::move(op));
    };
    Op back;
    back.box = box;
    back.color = Color{32, 33, 36, 245};
    back.radius = 8;
    push(back);
    for (size_t i = 0; i < lines.size(); ++i) {
        Op text;
        text.kind = Op::Kind::Text;
        text.font = list_fonts[0];
        text.color = Color{255, 255, 255, 255};
        text.text = lines[i];
        text.box = Box{box.x + pad, box.y + pad + static_cast<float>(i) * fi.height + fi.ascent, w - 2 * pad, fi.height};
        push(std::move(text));
    }
}

void Page::Impl::draw_list(DisplayList &dl) {
    list_dirty = false;
    draw_message(dl);
    if (!open_list) return;
    if (in_script) {  // closing it would call the page's script: at the next update
        list_dirty = true;
        return;
    }
    List &l = *open_list;
    Box sel;
    if (!live(l.frame) || l.frame->generation != l.gen || !viewport_box(l.frame, l.node, &sel)) {  // gone from the page
        close_list();
        list_dirty = false;
        return;
    }
    for (int i = 0; i < 2; ++i) {
        if (list_fonts[i] == 0) list_fonts[i] = fonts.open("sans-serif", kListText, i == 0 ? 400 : 700, false, &list_font_info[i]);
    }
    const float vw = static_cast<float>(b.opt.viewport_width), vh = static_cast<float>(b.opt.viewport_height);
    const int count = static_cast<int>(l.rows.size());
    // Below the control, or above it where there is more room; as wide as its longest row.
    const float below = vh - (sel.y + sel.h) - 10, above = sel.y - 10;
    const auto fits = [&](float room) { return std::max(0, static_cast<int>((room - 2 * kListPad) / kListRow)); };
    const int most = std::min(count, 9);
    const bool up = fits(below) < most && above > below;
    l.shown = std::clamp(fits(up ? above : below), std::min(count, 3), std::max(1, most));
    if (l.at >= 0) {
        // the highlight in view, and a group's label with its first option
        const int from = l.at > 0 && l.rows[l.at - 1].index < 0 ? l.at - 1 : l.at;
        l.top = std::clamp(l.top, l.at - l.shown + 1, from);
    }
    l.top = std::clamp(l.top, 0, std::max(0, count - l.shown));
    float w = sel.w;
    for (const auto &r : l.rows) w = std::max(w, fonts.width(list_fonts[r.index < 0 ? 1 : 0], r.label) + 72 + (r.grouped ? 16 : 0));
    w = std::min(w, vw - 20);
    const float h = l.shown * kListRow + 2 * kListPad;
    l.box = Box{std::clamp(sel.x, 10.0f, vw - w - 10), std::clamp(up ? sel.y - h - 4 : sel.y + sel.h + 4, 4.0f, std::max(4.0f, vh - h - 4)), w, h};

    auto push = [&](Op op) {
        op.fixed = true;
        op.clipped = op.kind == Op::Kind::Text;
        op.clip = Box{l.box.x + 2, l.box.y + 2, l.box.w - 20, l.box.h - 4};
        dl.ops.push_back(std::move(op));
    };
    auto fill = [&](const Box &at, Color c, float radius) {
        Op op;
        op.box = at;
        op.color = c;
        op.radius = radius;
        push(std::move(op));
    };
    fill(Box{l.box.x - 4, l.box.y - 1, l.box.w + 8, l.box.h + 8}, Color{0, 0, 0, 50}, 14);  // a shadow
    fill(l.box, Color{255, 255, 255, 255}, 10);
    Op edge;
    edge.kind = Op::Kind::Border;
    edge.box = l.box;
    edge.color = Color{150, 155, 165, 255};
    edge.radius = 10;
    edge.width = 1;
    push(std::move(edge));
    for (int i = l.top; i < std::min(count, l.top + l.shown); ++i) {
        const auto &r = l.rows[i];
        const Box row{l.box.x + kListPad, l.box.y + kListPad + (i - l.top) * kListRow, l.box.w - 2 * kListPad, kListRow};
        const bool at = i == l.at, label = r.index < 0;
        if (at) fill(row, Color{26, 95, 208, 255}, 6);
        if (r.selected) {
            Op tick;
            tick.kind = Op::Kind::Image;
            tick.image = this->tick(at ? Color{255, 255, 255, 255} : Color{26, 95, 208, 255});
            tick.box = Box{row.x + 8, row.y + (kListRow - 20) / 2, 20, 20};
            tick.color = Color{255, 255, 255, 255};
            push(std::move(tick));
        }
        const FontInfo &fi = list_font_info[label];
        Op text;
        text.kind = Op::Kind::Text;
        text.font = list_fonts[label];
        text.text = r.label;
        text.color = at ? Color{255, 255, 255, 255} : label ? Color{90, 95, 105, 255} : r.disabled ? Color{160, 163, 170, 255} : Color{25, 27, 32, 255};
        const float x = row.x + (label ? 12 : r.grouped ? 52 : 36);
        text.box = Box{x, row.y + (kListRow - fi.height) / 2 + fi.ascent, fonts.width(text.font, r.label), fi.height};
        push(std::move(text));
    }
    if (count > l.shown) {  // how far down the list this is
        const float track = l.box.h - 20, thumb = std::max(24.0f, track * l.shown / count);
        fill(Box{l.box.x + l.box.w - 9, l.box.y + 10 + (track - thumb) * l.top / (count - l.shown), 4, thumb}, Color{150, 155, 165, 255}, 2);
    }
}

void Page::Impl::close_list() {
    if (!open_list) return;
    Frame *f = open_list->frame;
    const bool there = live(f) && f->generation == open_list->gen;
    open_list.reset();
    list_is_open = false;
    list_dirty = true;
    if (there) call("choose", JS_NewInt32(f->ctx, -1), f);
}

void Page::Impl::choose_row(int row) {
    if (!open_list || row < 0 || row >= static_cast<int>(open_list->rows.size())) return;
    List &l = *open_list;
    auto &r = l.rows[row];
    if (r.index < 0 || r.disabled) return;
    Frame *f = l.frame;
    const uint64_t gen = l.gen;
    const int index = r.index;
    list_dirty = true;
    if (l.multiple) {
        l.at = row;
        r.selected = !r.selected;
    } else {
        open_list.reset();
        list_is_open = false;
    }
    if (live(f) && f->generation == gen) call("choose", JS_NewInt32(f->ctx, index), f);
}

bool Page::list_open() const { return impl_->list_is_open; }
void Page::list_close() { impl_->close_list(); }
void Page::list_choose() {
    if (impl_->open_list) impl_->choose_row(impl_->open_list->at);
}

void Page::list_move(int rows) {
    if (!impl_->open_list) return;
    Impl::List &l = *impl_->open_list;
    const int dir = rows < 0 ? -1 : 1;
    for (int i = l.at + dir, left = std::abs(rows); left > 0 && i >= 0 && i < static_cast<int>(l.rows.size()); i += dir) {
        if (l.rows[i].index < 0 || l.rows[i].disabled) continue;
        l.at = i;
        --left;
    }
    impl_->list_dirty = true;
}

// --- Page --------------------------------------------------------------------------------------------

Page::Page(Browser &browser, Fonts &fonts, ImageDecoder &images) : impl_(std::make_unique<Impl>(browser, fonts, images)) {
    Impl *p = impl_.get();
    p->page = this;
    p->b.layout_box = [p](Frame *f, lxb_dom_node_t *n) {
        p->lay_out_for_script(f, n);
        Browser::Impl::LayoutBox out;
        double r[4];
        auto it = p->views.find(f);
        if (it == p->views.end() || !it->second->rect_of(n, r)) return out;
        out.x = r[0];
        out.y = r[1];
        out.w = r[2];
        out.h = r[3];
        it->second->measure(n, out);
        it->second->shape_rect(n, r);
        std::copy(r, r + 4, out.shaped);
        if (f == p->b.main && !it->second->fixed(n)) {
            out.x -= p->sx.load();
            out.y -= p->sy.load();
            out.shaped[0] -= p->sx.load();
            out.shaped[1] -= p->sy.load();
        }
        return out;
    };
    p->b.font_faces = [p](Frame *f) {
        p->lay_out_for_script(f);
        const auto it = p->views.find(f);
        std::vector<std::string> out{std::to_string(p->fonts_pending)};
        if (it != p->views.end()) it->second->list_faces(out);
        return out;
    };
    p->b.line_boxes = [p](Frame *f, lxb_dom_node_t *n) {
        p->lay_out_for_script(f, n);
        const auto it = p->views.find(f);
        return it != p->views.end() ? it->second->line_boxes(n) : std::vector<double>();
    };
    p->b.want_sheet = [p](Frame *f, const std::string &url, bool *ok) {
        if (p->css.count(url) == 0) {
            if (url.rfind("http", 0) != 0) return *ok = false, true;
            p->fetch_sheet(f, url);
            return false;
        }
        *ok = p->css_failed.count(url) == 0;
        return true;
    };
    p->b.sheet_text = [p](const std::string &url, const std::string *write) {
        if (write != nullptr) {
            p->css[url] = own_css(*write);
            for (const auto &[f, v] : p->views) litehtml::css_cache_forget(v.get(), true);
            for (auto &f : p->b.frames)
                if (f->doc != nullptr) p->b.dom_changed(f.get());
        }
        return p->css[url];
    };
    p->b.computed_style = [p](Frame *f, lxb_dom_node_t *n, int pseudo) -> const std::vector<std::pair<std::string, std::string>> & {
        p->lay_out_for_script(f);
        auto it = p->views.find(f);
        static const std::vector<std::pair<std::string, std::string>> none;
        return it != p->views.end() ? it->second->computed_style(n, pseudo) : none;
    };
    p->b.takes_style = [p](const std::string &name, const std::string &value) {
        litehtml::style st;
        if (!p->views.empty()) {
            st.add(name + ":" + value, "", p->views.begin()->second.get());
            return !st.empty();
        }
        // Before anything is laid out: with the names of colours that a view would know looked up here.
        std::string text = name + ":", word;
        for (const char c : value + " ") {
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '-') {
                word += c;
                continue;
            }
            const std::string known = View::system_color(word);
            text += (known.empty() ? word : known) + c;
            word.clear();
        }
        st.add(text);
        return !st.empty();
    };
    p->b.custom_property = [p](Frame *f, lxb_dom_node_t *n, const std::string &name) {
        p->lay_out_for_script(f);
        auto it = p->views.find(f);
        return it != p->views.end() ? it->second->custom_property(n, name) : std::string();
    };
    p->b.frame_view = [p](Frame *f) {
        Browser::Impl::FrameView v;
        const double vw = p->b.opt.viewport_width, vh = p->b.opt.viewport_height;
        if (f == p->b.main || f->parent == nullptr) return Browser::Impl::FrameView{vw, vh, 0, 0, vw, vh};
        p->lay_out_for_script(f->parent);
        Box at;
        double box[4];
        auto it = p->views.find(f->parent);
        if (it == p->views.end() || f->element == nullptr || !it->second->frame_box(f->element, box) || !p->viewport_box(f->parent, f->element, &at)) return v;
        double edge[4];
        it->second->rect_of(f->element, edge);
        const double x = at.x + box[0] - edge[0], y = at.y + box[1] - edge[1];  // inside its border
        v.w = box[2];
        v.h = box[3];
        v.x = std::clamp(-x, 0.0, v.w);
        v.y = std::clamp(-y, 0.0, v.h);
        v.seen_w = std::max(0.0, std::min(vw - x, v.w) - v.x);
        v.seen_h = std::max(0.0, std::min(vh - y, v.h) - v.y);
        return v;
    };
    p->b.canvas_text = [p](Frame *f, const canvas::Font &font, const std::string &text, float scale, std::vector<canvas::Glyph> *glyphs) {
        return p->canvas_text(f, font, text, scale, glyphs);
    };
    p->b.canvas_image = [p](const std::string &url) { return p->canvas_image(url); };
    p->b.css_color = [p](const std::string &css, canvas::Rgba *out) {
        View *names = p->b.main != nullptr ? p->view(p->b.main) : nullptr;
        litehtml::web_color c;
        const auto tokens = litehtml::normalize(css, litehtml::f_componentize | litehtml::f_remove_whitespace);
        if (tokens.size() != 1 || !litehtml::parse_color(tokens[0], c, names)) return false;
        *out = c.is_current_color ? canvas::Rgba{0, 0, 0, 255} : canvas::Rgba{c.red, c.green, c.blue, c.alpha};
        return true;
    };
    p->b.caret_at = [p](Frame *f, lxb_dom_node_t *n, double x, double y) {
        p->lay_out_for_script(f);
        const auto v = p->views.find(f);
        if (v == p->views.end()) return -1;
        if (f == p->b.main && !v->second->fixed(n)) x += p->sx.load(), y += p->sy.load();
        return v->second->caret_at(n, x, y);
    };
    p->b.element_at = [p](Frame *f, double x, double y) -> lxb_dom_node_t * {
        p->lay_out_for_script(f);
        const auto v = p->views.find(f);
        if (v == p->views.end()) return nullptr;
        const float cx = static_cast<float>(x), cy = static_cast<float>(y);
        const bool scrolls = f == p->b.main;
        Frame *child = nullptr;
        float lx = 0, ly = 0;
        return v->second->hit(cx + (scrolls ? p->sx.load() : 0.f), cy + (scrolls ? p->sy.load() : 0.f), cx, cy, &child, &lx, &ly);
    };
    p->b.show_message = [p](Frame *f, lxb_dom_node_t *n, const std::string &text) {
        p->message = Impl::Message{f, f->generation, n, text, std::chrono::steady_clock::now() + std::chrono::seconds(6)};
        p->list_dirty = true;
        p->reveal(f, n, Browser::Impl::Align::Nearest, Browser::Impl::Align::Nearest, 40);
    };
    p->b.new_document = [p](Frame *f) {
        if (f == p->b.main && p->seen_epoch != p->b.epoch) p->begin_document();
    };
    p->b.wait_for_styles = [p](Frame *f) { p->wait_for_styles(f); };
    p->b.laid_out = [p] {
        const float x = p->sx.load(), y = p->sy.load();
        const bool scrolled = x != p->told_x || y != p->told_y;
        p->told_x = x;
        p->told_y = y;
        const auto epoch = p->b.epoch;
        for (const auto &[f, node] : std::exchange(p->scrolled, {})) {
            if (p->b.epoch != epoch) return;  // a script left the page
            if (p->live(f)) p->call("scrolled", p->b.wrap(f, node), f);
        }
        for (size_t i = 0; i < p->b.frames.size(); ++i) {
            Frame *f = p->b.frames[i].get();
            if (f->ctx == nullptr || f->worker || (f != p->b.main && f->parent == nullptr)) continue;
            const auto v = p->b.frame_view(f);
            JSValue a = JS_NewArray(f->ctx);
            uint32_t n = 0;
            for (double d : {v.w, v.h, v.x, v.y, v.seen_w, v.seen_h, scrolled && f == p->b.main ? 1.0 : 0.0, static_cast<double>(p->fonts_pending)}) JS_SetPropertyUint32(f->ctx, a, n++, JS_NewFloat64(f->ctx, d));
            p->b.active = f;
            p->b.call_hook(f, "laidOut", a);
            if (f->ctx != nullptr) JS_FreeValue(f->ctx, a);
            p->b.run_jobs();
        }
    };
    p->b.node_gone = [p](Frame *f, lxb_dom_node_t *n) {
        for (auto [it, end] = p->focus_at.equal_range(n); it != end; ++it) p->focus_nodes[it->second].node = nullptr;
        p->focus_at.erase(n);
        std::erase_if(p->scrolled, [n](const auto &s) { return s.second == n; });
        if (auto v = p->views.find(f); v != p->views.end()) v->second->node_gone(n);
    };
    p->b.scroll_to = [this](Frame *f, double x, double y) {
        if (f == impl_->b.main) scroll_to(static_cast<float>(x), static_cast<float>(y));
    };
    p->b.element_scroll = [p](Frame *f, lxb_dom_node_t *n, double &left, double &top) {
        p->lay_out_for_script(f);
        auto it = p->views.find(f);
        auto ri = it != p->views.end() ? it->second->scroll_item(n) : nullptr;
        if (!ri) return false;
        left = ri->get_scroll_left();
        top = ri->get_scroll_top();
        return true;
    };
    p->b.scroll_element = [p](Frame *f, lxb_dom_node_t *n, double left, double top) {
        p->lay_out_for_script(f);
        p->scroll_element(f, n, static_cast<float>(left), static_cast<float>(top));
    };
    p->b.scrolled_within = [p](Frame *f, lxb_dom_node_t *n, lxb_dom_node_t *up) {
        std::pair<double, double> sum{0, 0};
        auto it = p->views.find(f);
        if (it == p->views.end()) return sum;
        it->second->each_scroller(n, false, [&](lxb_dom_node_t *s, const auto &ri) {
            if (up != nullptr && s != up) {  // past it: no part of the way
                bool in = false;
                for (lxb_dom_node_t *a = s; a != nullptr && !in; a = a->parent) in = a == up;
                if (!in) return false;
            }
            sum.first += static_cast<float>(ri->get_scroll_left());
            sum.second += static_cast<float>(ri->get_scroll_top());
            return s != up;
        });
        return sum;
    };
    p->b.scroll_into_view = [p](Frame *f, lxb_dom_node_t *n, Browser::Impl::Align block, Browser::Impl::Align line) {
        p->lay_out_for_script(f);
        p->reveal(f, n, block, line, 0);
    };
    p->b.visible_box = [p](Frame *f, lxb_dom_node_t *n, lxb_dom_node_t *root, double out[4]) {
        p->lay_out_for_script(f);
        auto it = p->views.find(f);
        if (it == p->views.end() || !it->second->rect_of(n, out) || !it->second->cut(n, root, out)) return false;
        if (f == p->b.main && !it->second->fixed(n)) {
            out[0] -= p->sx.load();
            out[1] -= p->sy.load();
        }
        return true;
    };
    p->b.scroll_position = [p](Frame *f) {
        return f == p->b.main ? std::pair<double, double>{p->sx.load(), p->sy.load()} : std::pair<double, double>{0, 0};
    };
    p->b.open_select = [p](Frame *f, lxb_dom_node_t *n, bool multiple, std::vector<Browser::Impl::ListRow> rows) {
        Impl::List l{f, f->generation, n, multiple, std::move(rows)};
        for (size_t i = 0; i < l.rows.size(); ++i) {
            if (l.rows[i].index >= 0 && !l.rows[i].disabled && (l.at < 0 || (l.rows[i].selected && !l.rows[l.at].selected))) l.at = static_cast<int>(i);
        }
        p->open_list = std::move(l);
        p->list_is_open = true;
        p->list_dirty = true;
    };
}

Page::~Page() {
    impl_->b.open_select = nullptr;
    impl_->b.layout_box = nullptr;
    impl_->b.frame_view = nullptr;
    impl_->b.computed_style = nullptr;
    impl_->b.takes_style = nullptr;
    impl_->b.custom_property = nullptr;
    impl_->b.line_boxes = nullptr;
    impl_->b.font_faces = nullptr;
    impl_->b.laid_out = nullptr;
    impl_->b.new_document = nullptr;
    impl_->b.wait_for_styles = nullptr;
    impl_->b.caret_at = nullptr;
    impl_->b.element_at = nullptr;
    impl_->b.want_sheet = nullptr;
    impl_->b.sheet_text = nullptr;
    impl_->b.show_message = nullptr;
    impl_->b.canvas_text = nullptr;
    impl_->b.canvas_image = nullptr;
    impl_->b.css_color = nullptr;
    impl_->b.scroll_to = nullptr;
    impl_->b.node_gone = nullptr;
    impl_->b.scroll_position = nullptr;
    impl_->b.element_scroll = nullptr;
    impl_->b.scroll_element = nullptr;
    impl_->b.scrolled_within = nullptr;
    impl_->b.scroll_into_view = nullptr;
    impl_->b.visible_box = nullptr;
}

void Page::Impl::lay_out_for_script(Frame *f, lxb_dom_node_t *asked) {
    if (in_script || f == nullptr || f->doc == nullptr || b.main == nullptr || b.main->doc == nullptr) return;
    auto v = views.find(f);
    const bool current = seen_epoch == b.epoch && seen_dom == b.dom_version && seen_focus == b.focus_version && !relayout && v != views.end() && !v->second->to_show();
    if (asked != nullptr && ++asked_boxes[asked] > kAsked) asked = nullptr;
    if (current) return;
    const auto t0 = std::chrono::steady_clock::now();
    script_layout_ms = std::min(kScriptLayout, script_layout_ms + std::chrono::duration<double, std::milli>(t0 - script_layout_at).count() / 6);
    script_layout_at = t0;
    if (script_layout_ms <= 0 && (asked == nullptr || asked_boxes[asked] < 2)) return;
    in_script = true;
    if (page->update()) made_for_script = true;
    in_script = false;
    // A build of the whole page, which there would be anyway, counts as a layout does.
    script_layout_ms -= std::min(100.0, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
}

// What was of the document before goes.
void Page::Impl::begin_document() {
    Impl &p = *this;
    p.seen_epoch = p.b.epoch;
    p.views.clear();
    p.images.clear();
    p.image_index.clear();
    p.css.clear();
    p.css_loading.clear();
    p.css_failed.clear();
    p.sheets = std::make_shared<Sheets>();
    p.scans.clear();
    std::erase_if(p.web_fonts, [](const auto &w) {
        for (const auto &face : w.second.faces)
            if (face.second == 0) return true;  // being made for the page left
        return w.second.state != Impl::WebFont::State::Ready;
    });
    p.fonts_pending = 0;
    p.fonts_arrived = false;
    p.alive = std::make_shared<bool>(true);  // drops callbacks of the old page's loads
    // The old document's focusables are freed: no list names them, and the new one comes at once.
    p.focus_nodes.clear(), p.focus_at.clear();
    p.focus_frame = nullptr;
    {
        std::lock_guard<std::mutex> lock(p.list_mutex);
        auto empty = std::make_shared<FocusList>();
        empty->page_moves = p.page_moves;
        p.focus_list = std::move(empty);
    }
    p.focus_made = {};
    p.focus_seen = p.focus_asked = nullptr;
    p.open_list.reset();
    p.list_is_open = false;
    p.scrolled.clear();
    p.has_scrollers = false;
    p.b.wheel_listened = false;
    p.sx = 0;
    p.sy = 0;
    p.seen_dom = ~0ull;
    p.first_by = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    p.fetch_sheets(p.b.main);
}

bool Page::update() {
    Impl &p = *impl_;
    const double began = p.b.now_ms();
    if (!p.in_script) p.asked_boxes.clear();
    if (p.made_for_script && !p.in_script) {
        p.made_for_script = false;
        update();
        return true;
    }
    // Fonts that came: everything takes its font again. Those on their way together are waited for a little.
    if (p.fonts_arrived && (p.fonts_pending <= 0 || std::chrono::steady_clock::now() - p.fonts_arrived_at > std::chrono::milliseconds(250))) {
        p.fonts_arrived = false;
        ++p.fonts_version;
        for (auto &[f, v] : p.views) v->fonts_changed();
        p.relayout = true;
    }
    if (p.seen_epoch != p.b.epoch) p.begin_document();
    // As browsers do: the page that was there stays on the screen until this one's styles have come.
    if (p.first_by != std::chrono::steady_clock::time_point{}) {
        if (p.css_loading.empty() || std::chrono::steady_clock::now() >= p.first_by) {
            p.first_by = {};
            p.seen_dom = ~0ull;
        } else if (!p.in_script) {  // (a script that measures gets what there is)
            return false;
        }
    }
    if (p.message && std::chrono::steady_clock::now() >= p.message->until) p.end_message();
    if (p.seen_focus != p.b.focus_version) {
        p.seen_focus = p.b.focus_version;
        p.focus_dirty = true;
        if (p.seen_dom == p.b.dom_version && !p.relayout)
            for (auto &[f, v] : p.views)
                if (v->sync_focus()) p.rerecord = true;
    }
    bool moved = false;
    if (!p.in_script)
        for (auto &[f, v] : p.views) v->rest(static_cast<double>(p.b.now_ms()));
    if (p.seen_dom != p.b.dom_version && !p.relayout && !p.rerecord && p.b.main != nullptr && p.b.main->doc != nullptr && p.views.count(p.b.main) != 0) {
        bool still = true;
        for (const auto &f : p.b.frames)
            if (f->doc != nullptr && f.get() != p.b.main) still = still && p.views.count(f.get()) != 0 && p.views[f.get()]->current();
        if (still && p.view(p.b.main)->only_slid()) moved = true, p.seen_dom = p.b.dom_version;
    }
    if (p.seen_dom == p.b.dom_version && !p.relayout)
        for (auto &[f, v] : p.views)
            if ((!p.in_script || v->to_show()) && v->moves(static_cast<double>(p.b.now_ms()))) (f == p.b.main ? moved : p.rerecord) = true;
    if (moved && !p.rerecord && !nears_edge()) {
        DisplayList dl = *display_list();
        dl.ops.resize(std::min(dl.ops.size(), p.page_ops));
        if (p.view(p.b.main)->draw_again(dl.ops)) {
            p.page_ops = dl.ops.size();
            p.draw_list(dl);
            p.publish(std::move(dl));
            ++p.stats.updates;
            return true;
        }
    }
    p.rerecord = p.rerecord || moved;
    bool slides = false;  // only what is near the screen is another part of the same page
    if (p.seen_dom == p.b.dom_version && !p.relayout && !p.rerecord) slides = nears_edge();
    if (p.seen_dom == p.b.dom_version && !p.relayout && !p.rerecord && !slides) {
        if (!p.list_dirty) return false;
        DisplayList dl = *display_list();  // the page as it was, with the list as it is now
        dl.ops.resize(std::min(dl.ops.size(), p.page_ops));
        p.draw_list(dl);
        p.publish(std::move(dl));
        return true;
    }
    p.seen_dom = p.b.dom_version;
    // Views of frames that are gone.
    for (auto it = p.views.begin(); it != p.views.end();) {
        bool live = false;
        for (auto &f : p.b.frames) live = live || f.get() == it->first;
        it = live && it->first->doc != nullptr ? std::next(it) : p.views.erase(it);
    }
    DisplayList dl;
    Frame *main = p.b.main;
    if (main != nullptr && main->doc != nullptr) {
        const float vw = static_cast<float>(p.b.opt.viewport_width), vh = static_cast<float>(p.b.opt.viewport_height);
        View *v = p.view(main);
        v->ensure(vw, vh);
        p.relayout = false;
        dl.width = std::max(vw, v->width());
        dl.height = std::max(vh, v->height());
        p.doc_width = dl.width;
        p.doc_height = dl.height;
        scroll_to(scroll_x(), scroll_y());  // clamp to the new size
        const float at = scroll_y();
        p.window_top = std::max(0.0f, at - vh * Impl::kAround);
        p.window_bottom = std::min(dl.height, at + vh * (1 + Impl::kAround));
        dl.ops.reserve(1024);
        const auto t0 = std::chrono::steady_clock::now();
        p.sticks.clear();
        ++p.recording;
        v->record(dl.ops, 0, 0, Box{0, 0, dl.width, dl.height}, Box{0, p.window_top, dl.width, p.window_bottom - p.window_top}, 1);
        p.let_go();
        if (!slides) v->ensure_children();
        // Includes the layout of child frames, which record() lays out as it meets them.
        p.stats.record_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        dl.sticks = p.sticks;
        dl.background = v->background();
        dl.title = v->title();
    } else {
        p.doc_width = p.doc_height = p.window_top = p.window_bottom = 0;
        scroll_to(0, 0);
    }
    if (!slides) p.focus_dirty = true;
    p.relayout = false;
    p.rerecord = false;
    p.page_ops = dl.ops.size();
    p.draw_list(dl);
    if (p.first_by == std::chrono::steady_clock::time_point{}) p.publish(std::move(dl));
    ++p.stats.updates;
    if (!slides) p.tell_laid_out();
    const double now = p.b.now_ms();
    for (auto &[f, v] : p.views) v->step_took(now - began, now);
    return true;
}

bool Page::nears_edge() const {
    const Impl &p = *impl_;
    const float vh = static_cast<float>(p.b.opt.viewport_height), y = p.sy.load(), spare = vh * Impl::kSpare;
    return (p.window_top > 0 && y - spare < p.window_top) || (p.window_bottom < p.doc_height.load() && y + vh + spare > p.window_bottom);
}

Page::Stats Page::stats() const { return impl_->stats; }

void Page::set_viewport(int width, int height) {
    Impl &p = *impl_;
    if (width <= 0 || height <= 0 || (width == p.b.opt.viewport_width && height == p.b.opt.viewport_height)) return;
    p.b.set_viewport(width, height);
    p.relayout = true;
}

std::shared_ptr<const DisplayList> Page::display_list() const {
    std::lock_guard<std::mutex> lock(impl_->list_mutex);
    return impl_->list;
}

void Page::scroll_to(float x, float y) {
    Impl &p = *impl_;
    const float maxx = std::max(0.0f, p.doc_width.load() - p.b.opt.viewport_width);
    const float maxy = std::max(0.0f, p.doc_height.load() - p.b.opt.viewport_height);
    x = std::clamp(x, 0.0f, maxx);
    y = std::clamp(y, 0.0f, maxy);
    const bool moved = x != p.sx.load() || y != p.sy.load();
    p.sx = x;
    p.sy = y;
    if (moved) p.tell_laid_out();
}

// As a task of the engine's, one at a time. Any thread.
void Page::Impl::tell_laid_out() {
    if (telling->exchange(true)) return;
    b.enqueue([browser = &b, waiting = telling] {
        waiting->store(false);
        if (browser->laid_out) browser->laid_out();
    });
}

void Page::scroll_by(float dx, float dy) { scroll_to(scroll_x() + dx, scroll_y() + dy); }
float Page::scroll_x() const { return impl_->sx.load(); }
float Page::scroll_y() const { return impl_->sy.load(); }

static lxb_dom_node_t *hit_test(Page::Impl &p, float x, float y, Frame **frame, float *fx, float *fy) {
    Frame *f = p.b.main;
    float dx = x + p.sx.load(), dy = y + p.sy.load(), cx = x, cy = y;
    lxb_dom_node_t *node = nullptr;
    for (int depth = 0; depth < 8 && f != nullptr; ++depth) {
        auto it = p.views.find(f);
        if (it == p.views.end()) break;
        Frame *child = nullptr;
        float lx = 0, ly = 0;
        lxb_dom_node_t *n = it->second->hit(dx, dy, cx, cy, &child, &lx, &ly);
        if (n == nullptr) break;
        node = n;
        *frame = f;
        *fx = cx;
        *fy = cy;
        if (child == nullptr) break;
        f = child;
        dx = cx = lx;
        dy = cy = ly;
    }
    return node;
}

// One part of what a pointer does, told to the document under it.
void Page::Impl::pointer(const char *what, float x, float y) {
    Frame *f = nullptr;
    float fx = 0, fy = 0;
    lxb_dom_node_t *node = hit_test(*this, x, y, &f, &fx, &fy);
    if (node == nullptr || (f != nullptr && f->ctx == nullptr)) f = nullptr;
    Frame *was = pointer_frame != nullptr && live(pointer_frame) ? pointer_frame : nullptr;
    auto tell = [&](Frame *to, const char *part, lxb_dom_node_t *n) {
        if (!live(to)) return;
        JSValue el = n != nullptr ? b.wrap(to, n) : JS_NULL;
        JSValue fn = JS_GetPropertyStr(to->ctx, to->hooks, "pointer");
        JSValue args[6] = {JS_NewString(to->ctx, part), el, JS_NewFloat64(to->ctx, fx), JS_NewFloat64(to->ctx, fy),
                           JS_NewFloat64(to->ctx, x), JS_NewFloat64(to->ctx, y)};
        b.active = to;
        JSValue r = JS_Call(to->ctx, fn, JS_UNDEFINED, 6, args);
        if (JS_IsException(r)) b.report_exception(to);
        JS_FreeValue(to->ctx, r);
        JS_FreeValue(to->ctx, fn);
        for (JSValue v : args) JS_FreeValue(to->ctx, v);
        b.run_jobs();
    };
    // :hover and :active, in this document and those it is in; before the scripts hear of it, as they may ask.
    const bool down = !std::strcmp(what, "down"), up = !std::strcmp(what, "up");
    std::vector<std::pair<Frame *, lxb_dom_node_t *>> over;
    lxb_dom_node_t *n = node;
    for (Frame *o = f; o != nullptr && n != nullptr && over.size() < 8; n = o->element, o = o->parent) over.emplace_back(o, n);
    for (auto &fr : b.frames) {
        lxb_dom_node_t *at = nullptr;
        for (const auto &[o, on] : over)
            if (o == fr.get()) at = on;
        lxb_dom_node_t *held = down ? at : up ? nullptr : fr->pressed;
        if (fr->hovered == at && fr->pressed == held) continue;
        fr->hovered = at;
        fr->pressed = held;
        if (auto v = views.find(fr.get()); v != views.end() && v->second->sync_pointer()) {
            v->second->restore_scrolls();
            rerecord = true;
        }
    }
    if (was != nullptr && was != f) tell(was, "leave", nullptr);
    pointer_frame = f;
    if (f != nullptr) tell(f, what, node);
}

bool Page::Impl::scroll_element(Frame *f, lxb_dom_node_t *node, float left, float top) {
    auto it = views.find(f);
    if (it == views.end() || !it->second->scroll_node(node, left, top)) return false;
    rerecord = true;
    if (std::find(scrolled.begin(), scrolled.end(), std::pair{f, node}) == scrolled.end()) scrolled.emplace_back(f, node);
    tell_laid_out();
    return true;
}

// Scrolls each element the node is in, then the page (and out of a frame, what the frame is in), so that it
// is where the alignment says in each.
void Page::Impl::reveal(Frame *f, lxb_dom_node_t *node, Browser::Impl::Align block, Browser::Impl::Align line, float margin) {
    using Align = Browser::Impl::Align;
    // how far to scroll for [at, at + size) in a window [from, from + room)
    auto move = [margin](Align a, double at, double size, double from, double room) {
        const double m = std::max(0.0, std::min<double>(margin, (room - size) / 2));
        const double start = at - m - from, end = at + size + m - (from + room);
        if (a == Align::Start) return start;
        if (a == Align::End) return end;
        if (a == Align::Center) return at + size / 2 - (from + room / 2);
        if (start >= 0 && end <= 0) return 0.0;
        return (start < 0) == (size + 2 * m <= room) ? start : end;
    };
    double r[4];
    auto v = views.find(f);
    if (v == views.end() || !v->second->rect_of(node, r)) return;
    for (int depth = 0; depth < 8; ++depth) {
        std::vector<lxb_dom_node_t *> in;
        v->second->each_scroller(node, false, [&](lxb_dom_node_t *n, const auto &) {
            in.push_back(n);
            return true;
        });
        for (lxb_dom_node_t *n : in) {
            double c[4], left = 0, top = 0, left2 = 0, top2 = 0;
            if (!v->second->inner_box(n, c) || !b.element_scroll(f, n, left, top)) continue;
            scroll_element(f, n, static_cast<float>(left + move(line, r[0], r[2], c[0], c[2])),
                           static_cast<float>(top + move(block, r[1], r[3], c[1], c[3])));
            b.element_scroll(f, n, left2, top2);
            r[0] -= left2 - left;
            r[1] -= top2 - top;
        }
        if (v->second->fixed(node)) return;
        if (f == b.main) break;
        Frame *up = f->parent;
        auto uv = up != nullptr ? views.find(up) : views.end();
        double box[4];
        if (uv == views.end() || !uv->second->frame_box(f->element, box)) return;
        r[0] += box[0];
        r[1] += box[1];
        node = f->element;
        f = up;
        v = uv;
    }
    if (f == b.main) {
        const float x = sx.load(), y = sy.load();
        page->scroll_to(x + static_cast<float>(move(line, r[0], r[2], x, b.opt.viewport_width)),
                        y + static_cast<float>(move(block, r[1], r[3], y, b.opt.viewport_height)));
    }
}

void Page::scroll_element(uintptr_t id, float dx, float dy) {
    Impl &p = *impl_;
    const Impl::FocusNode *e = p.focus_entry(id);
    double left = 0, top = 0;
    if (e == nullptr || !p.b.element_scroll(e->frame, e->node, left, top)) return;
    if (p.scroll_element(e->frame, e->node, static_cast<float>(left) + dx, static_cast<float>(top) + dy)) p.focus_made = {};
}

void Page::reveal(uintptr_t id, float margin) {
    Impl &p = *impl_;
    const Impl::FocusNode *e = p.focus_entry(id);
    if (e == nullptr) return;
    p.reveal(e->frame, e->node, Browser::Impl::Align::Nearest, Browser::Impl::Align::Nearest, margin);
    p.focus_made = {};  // the ring goes with it at once
}

bool Page::wheel_is_ours() const { return impl_->has_scrollers || impl_->b.wheel_listened; }

void Page::wheel(float x, float y, float dx, float dy) {
    Impl &p = *impl_;
    if (p.open_list) return;
    update();
    Frame *f = nullptr;
    float fx = 0, fy = 0;
    lxb_dom_node_t *node = hit_test(p, x, y, &f, &fx, &fy);
    if (node != nullptr && p.live(f)) {
        const auto epoch = p.b.epoch;
        JSValue el = p.b.wrap(f, node);
        JSValue fn = JS_GetPropertyStr(f->ctx, f->hooks, "wheel");
        JSValue args[7] = {el, JS_NewFloat64(f->ctx, fx), JS_NewFloat64(f->ctx, fy), JS_NewFloat64(f->ctx, x), JS_NewFloat64(f->ctx, y),
                           JS_NewFloat64(f->ctx, dx), JS_NewFloat64(f->ctx, dy)};
        p.b.active = f;
        JSContext *ctx = f->ctx;
        JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 7, args);
        const bool kept = JS_IsBool(r) && !JS_ToBool(ctx, r);
        if (JS_IsException(r)) p.b.report_exception(f);
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, fn);
        for (JSValue v : args) JS_FreeValue(ctx, v);
        p.b.run_jobs();
        if (kept || p.b.epoch != epoch) return;
        // Out through the frames, the innermost that still can.
        for (int depth = 0; depth < 8 && p.live(f) && node != nullptr; ++depth) {
            auto v = p.views.find(f);
            if (v == p.views.end()) break;
            bool done = false;
            v->second->each_scroller(node, true, [&](lxb_dom_node_t *n, const auto &ri) {
                if (!(dy != 0 && ri->is_v_scrollable(dy)) && !(dx != 0 && ri->is_h_scrollable(dx))) return true;
                done = p.scroll_element(f, n, static_cast<float>(ri->get_scroll_left()) + (ri->is_h_scrollable(dx) ? dx : 0),
                                        static_cast<float>(ri->get_scroll_top()) + (ri->is_v_scrollable(dy) ? dy : 0));
                return !done;
            });
            if (done) {
                p.pointer("move", x, y);  // something else is under it now
                return;
            }
            if (f == p.b.main) break;
            node = f->element;
            f = f->parent;
        }
    }
    scroll_by(dx, dy);
    p.pointer("move", x, y);
}

void Page::pointer_move(float x, float y) {
    if (impl_->open_list) return;
    impl_->pointer("move", x, y);
}

void Page::pointer_down(float x, float y) {
    update();  // hit-test the page as it is now
    Impl &p = *impl_;
    p.list_took_press = p.open_list.has_value();
    if (p.open_list) {  // it takes the click: on a row chooses it, beside the list closes it
        const Box &l = p.open_list->box;
        if (x < l.x || x >= l.x + l.w || y < l.y || y >= l.y + l.h) p.close_list();
        else p.choose_row(p.open_list->top + static_cast<int>((y - l.y - kListPad) / kListRow));
        return;
    }
    p.pointer("move", x, y);
    p.pointer("down", x, y);
}

void Page::pointer_up(float x, float y) {
    Impl &p = *impl_;
    if (std::exchange(p.list_took_press, false)) return;
    update();
    p.pointer("up", x, y);
}

void Page::click(float x, float y) {
    pointer_down(x, y);
    pointer_up(x, y);
}

std::string Page::hit_kind(float x, float y) {
    Impl &p = *impl_;
    Frame *f = nullptr;
    float fx = 0, fy = 0;
    for (lxb_dom_node_t *n = hit_test(p, x, y, &f, &fx, &fy); n != nullptr; n = n->parent) {
        const std::string tag = tag_name(n);
        if ((tag == "a" && has_attr(n, "href")) || tag == "button" || tag == "summary" || tag == "label" || tag == "select") return "link";
        if (tag == "input" || tag == "textarea") return "text";
    }
    return "";
}

}  // namespace lwv::render
