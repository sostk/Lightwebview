// SPDX-License-Identifier: MIT
// Images for scripts: bytes shared with drawing, data: URLs, and sizes read from file headers (no decoding).
#include "impl.hpp"

#include <cctype>
#include <cstdlib>
#include <cstring>

namespace lwv {

namespace {

constexpr size_t kImageCacheBytes = 48u << 20;

uint32_t be16(const unsigned char *p) { return static_cast<uint32_t>(p[0]) << 8 | p[1]; }
uint32_t be32(const unsigned char *p) { return static_cast<uint32_t>(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint32_t le16(const unsigned char *p) { return static_cast<uint32_t>(p[1]) << 8 | p[0]; }
uint32_t le24(const unsigned char *p) { return static_cast<uint32_t>(p[2]) << 16 | p[1] << 8 | p[0]; }
uint32_t le32(const unsigned char *p) { return static_cast<uint32_t>(p[3]) << 24 | p[2] << 16 | p[1] << 8 | p[0]; }

// The number at the start of an SVG length ("24", "24px", "1.5em" as 1.5); 0 for percentages.
double svg_length(const std::string &v) {
    char *end = nullptr;
    const double d = std::strtod(v.c_str(), &end);
    if (end == v.c_str() || (end != nullptr && *end == '%')) return 0;
    return d;
}

// The value of attribute name in the start tag tag (lower case names), or "".
std::string tag_attr(const std::string &tag, const std::string &name) {
    for (size_t at = tag.find(name); at != std::string::npos; at = tag.find(name, at + 1)) {
        if (at == 0 || !std::isspace(static_cast<unsigned char>(tag[at - 1]))) continue;
        size_t i = at + name.size();
        while (i < tag.size() && std::isspace(static_cast<unsigned char>(tag[i]))) i++;
        if (i >= tag.size() || tag[i] != '=') continue;
        i++;
        while (i < tag.size() && std::isspace(static_cast<unsigned char>(tag[i]))) i++;
        if (i >= tag.size()) return {};
        const char q = tag[i];
        if (q == '"' || q == '\'') {
            const size_t close = tag.find(q, i + 1);
            return close == std::string::npos ? std::string() : tag.substr(i + 1, close - i - 1);
        }
        size_t e = i;
        while (e < tag.size() && !std::isspace(static_cast<unsigned char>(tag[e])) && tag[e] != '>') e++;
        return tag.substr(i, e - i);
    }
    return {};
}

bool svg_dimensions(const std::string &bytes, int *w, int *h) {
    std::string head = bytes.substr(0, 8192);
    for (char &c : head) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const size_t open = head.find("<svg");
    if (open == std::string::npos) return false;
    const size_t close = head.find('>', open);
    const std::string tag = head.substr(open, close == std::string::npos ? std::string::npos : close - open);
    double width = svg_length(tag_attr(tag, "width")), height = svg_length(tag_attr(tag, "height"));
    if (width <= 0 || height <= 0) {
        double vb[4] = {0, 0, 0, 0};
        const std::string box = tag_attr(tag, "viewbox");
        if (std::sscanf(box.c_str(), "%lf%*[ ,]%lf%*[ ,]%lf%*[ ,]%lf", &vb[0], &vb[1], &vb[2], &vb[3]) == 4 && vb[2] > 0 && vb[3] > 0) {
            if (width > 0) height = width * vb[3] / vb[2];
            else if (height > 0) width = height * vb[2] / vb[3];
            else width = vb[2], height = vb[3];
        }
    }
    if (width <= 0 || height <= 0) width = 300, height = 150;  // a replaced element's default size
    *w = static_cast<int>(width + 0.5);
    *h = static_cast<int>(height + 0.5);
    return true;
}

}  // namespace

std::string data_url_bytes(const std::string &url) {
    if (url.rfind("data:", 0) != 0) return {};
    const size_t comma = url.find(',');
    if (comma == std::string::npos) return {};
    const bool base64 = url.substr(0, comma).find(";base64") != std::string::npos;
    const std::string payload = url.substr(comma + 1);
    std::string out;
    if (base64) {
        static const std::string chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        int val = 0, bits = -8;
        for (char ch : payload) {
            const char c = ch == '-' ? '+' : ch == '_' ? '/' : ch;  // base64url too
            const size_t p = chars.find(c);
            if (p == std::string::npos) continue;
            val = (val << 6) + static_cast<int>(p);
            bits += 6;
            if (bits >= 0) {
                out.push_back(static_cast<char>((val >> bits) & 0xFF));
                bits -= 8;
            }
        }
        return out;
    }
    for (size_t i = 0; i < payload.size(); i++) {
        if (payload[i] == '%' && i + 2 < payload.size() && std::isxdigit(static_cast<unsigned char>(payload[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(payload[i + 2]))) {
            out.push_back(static_cast<char>(std::strtol(payload.substr(i + 1, 2).c_str(), nullptr, 16)));
            i += 2;
        } else {
            out.push_back(payload[i]);
        }
    }
    return out;
}

bool image_dimensions(const std::string &bytes, int *width, int *height) {
    const auto *p = reinterpret_cast<const unsigned char *>(bytes.data());
    const size_t n = bytes.size();
    uint32_t w = 0, h = 0;
    if (n >= 24 && std::memcmp(p, "\x89PNG\r\n\x1a\n", 8) == 0 && std::memcmp(p + 12, "IHDR", 4) == 0) {
        w = be32(p + 16), h = be32(p + 20);
    } else if (n >= 10 && std::memcmp(p, "GIF8", 4) == 0) {
        w = le16(p + 6), h = le16(p + 8);
    } else if (n >= 4 && p[0] == 0xFF && p[1] == 0xD8) {
        // Segments up to a start-of-frame (SOF0-SOF15 but DHT C4, JPG C8 and DAC CC).
        size_t i = 2;
        while (i + 9 < n) {
            if (p[i] != 0xFF) return false;
            const unsigned char m = p[i + 1];
            if (m == 0xFF) { i++; continue; }
            if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { i += 2; continue; }
            if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
                h = be16(p + i + 5), w = be16(p + i + 7);
                break;
            }
            i += 2 + be16(p + i + 2);
        }
    } else if (n >= 30 && std::memcmp(p, "RIFF", 4) == 0 && std::memcmp(p + 8, "WEBP", 4) == 0) {
        if (std::memcmp(p + 12, "VP8 ", 4) == 0) {
            w = le16(p + 26) & 0x3FFF, h = le16(p + 28) & 0x3FFF;
        } else if (std::memcmp(p + 12, "VP8L", 4) == 0 && n >= 25) {
            const uint32_t b = le32(p + 21);
            w = (b & 0x3FFF) + 1, h = ((b >> 14) & 0x3FFF) + 1;
        } else if (std::memcmp(p + 12, "VP8X", 4) == 0) {
            w = le24(p + 24) + 1, h = le24(p + 27) + 1;
        }
    } else if (n >= 26 && p[0] == 'B' && p[1] == 'M') {
        w = le32(p + 18);
        const int32_t sh = static_cast<int32_t>(le32(p + 22));
        h = static_cast<uint32_t>(sh < 0 ? -sh : sh);
    } else if (n >= 12 && std::memcmp(p + 4, "ftyp", 4) == 0) {
        // AVIF/HEIF: the first image spatial extents box (ispe: version/flags, width, height).
        const size_t limit = std::min<size_t>(n, 65536);
        for (size_t i = 8; i + 16 <= limit; i++) {
            if (std::memcmp(p + i, "ispe", 4) == 0) {
                w = be32(p + i + 8), h = be32(p + i + 12);
                break;
            }
        }
    } else {
        return svg_dimensions(bytes, width, height);
    }
    if (w == 0 || h == 0 || w > 65535 || h > 65535) return false;
    *width = static_cast<int>(w);
    *height = static_cast<int>(h);
    return true;
}

// One more is kept: the oldest make room.
void Browser::Impl::count_image(const std::string &url, size_t size) {
    image_cache_bytes += size;
    image_order.push_back(url);
    while (image_cache_bytes > kImageCacheBytes && image_order.size() > 1) {
        auto old = image_loads.find(image_order.front());
        image_order.pop_front();
        if (old == image_loads.end() || !old->second.done) continue;
        image_cache_bytes -= old->second.bytes ? old->second.bytes->size() : 0;
        image_loads.erase(old);
    }
}

void Browser::Impl::keep_image(const std::string &url, std::string bytes, const std::string &origin) {
    if (url.rfind("blob:", 0) != 0 || bytes.empty() || image_loads.count(url)) return;
    ImageLoad &e = image_loads[url];
    e.done = true;
    e.origin = origin;
    e.bytes = std::make_shared<const std::string>(std::move(bytes));
    count_image(url, e.bytes->size());
}

void Browser::Impl::image_bytes(Frame *f, const std::string &url, ImageDone done) {
    auto it = image_loads.find(url);
    if (it != image_loads.end()) {
        ImageLoad &e = it->second;
        if (e.done) {
            auto bytes = e.bytes;
            post(f, [done, bytes] { done(bytes); });
            return;
        }
        // Loading for this frame: wait for it. A load of another frame (or of a page since navigated away)
        // is answered in that frame's tasks; start one of this frame's own.
        if (e.frame == f && e.generation == f->generation) {
            e.waiters.push_back(std::move(done));
            return;
        }
    }
    ImageLoad &e = image_loads[url];
    e = ImageLoad{};
    e.frame = f;
    e.generation = f->generation;
    e.waiters.push_back(std::move(done));
    HttpRequest req;
    req.url = url;
    req.headers.emplace_back("Accept", "image/avif,image/webp,image/png,image/svg+xml,image/*;q=0.8,*/*;q=0.5");
    if (!f->referrer().empty()) req.headers.emplace_back("Referer", f->referrer());
    fetch_async(f, RequestKind::Image, req, [this, url](HttpResponse &r) {
        auto it = image_loads.find(url);
        if (it == image_loads.end() || it->second.done) return;
        ImageLoad &e = it->second;
        std::shared_ptr<const std::string> bytes;
        if (r.status >= 200 && r.status < 300 && !r.body.empty()) bytes = std::make_shared<const std::string>(std::move(r.body));
        std::vector<ImageDone> waiters = std::move(e.waiters);
        if (bytes) {
            e.done = true;
            e.bytes = bytes;
            e.origin = url_origin(r.url.empty() ? url : r.url);
            e.shared_with = r.header("access-control-allow-origin");
            count_image(url, bytes->size());
        } else {
            image_loads.erase(it);  // a failure is not kept: a later use tries again
        }
        for (auto &w : waiters) w(bytes);
    });
}

}  // namespace lwv
