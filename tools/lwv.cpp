// SPDX-License-Identifier: MIT
// lwv: load a page headless and print what it requested.
//   lwv <url> [--sniff REGEX] [--all] [--timeout MS] [--block REGEX] [--ua UA] [--cache DIR] [--header 'Name: value']...
//       [--console] [--errors] [--html] [--eval JS] [--json] [--images]
// With --sniff, prints the first request whose URL matches (every match with --all) and exits 0 when
// there was one, 1 when not. Without it, prints every request.
#include <cstdio>
#include <cstring>
#include <regex>
#include <string>

#include "lightwebview.hpp"

namespace {

std::string json_str(const std::string &s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) {
                    char b[8];
                    std::snprintf(b, sizeof b, "\\u%04x", c);
                    o += b;
                } else {
                    o += static_cast<char>(c);
                }
        }
    }
    return o + "\"";
}

int usage() {
    std::fprintf(stderr,
                 "usage: lwv <url> [--sniff REGEX] [--all] [--timeout MS] [--block REGEX] [--ua UA] [--cache DIR]\n"
                 "           [--header 'Name: value']... [--console] [--errors] [--html] [--eval JS] [--json] [--images]\n");
    return 2;
}

}  // namespace

int main(int argc, char **argv) {
    if (argc < 2) return usage();
    std::string url, sniff, eval;
    bool all = false, console = false, errors = false, html = false, json = false;
    lwv::Options opt;
    opt.load_images = false;  // images are reported, not downloaded, unless --images
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "lwv: %s needs a value\n", a.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--sniff") sniff = next();
        else if (a == "--all") all = true;
        else if (a == "--images") opt.load_images = true;
        else if (a == "--timeout") opt.timeout_ms = std::stoi(next());
        else if (a == "--block") opt.block_regex = next();
        else if (a == "--ua") opt.user_agent = next();
        else if (a == "--cache") opt.cache_dir = next();
        else if (a == "--header") {
            const std::string h = next();
            const size_t c = h.find(':');
            if (c == std::string::npos) return usage();
            opt.headers.emplace_back(h.substr(0, c), h.substr(h.find_first_not_of(' ', c + 1)));
        } else if (a == "--console") console = true;
        else if (a == "--errors") errors = true;
        else if (a == "--html") html = true;
        else if (a == "--eval") eval = next();
        else if (a == "--json") json = true;
        else if (!a.empty() && a[0] == '-') return usage();
        else url = a;
    }
    if (url.empty()) return usage();

    std::vector<lwv::RequestInfo> hits;
    std::unique_ptr<std::regex> re;
    if (!sniff.empty()) re = std::make_unique<std::regex>(sniff, std::regex::ECMAScript | std::regex::icase);
    lwv::Browser *self = nullptr;
    opt.on_request = [&](const lwv::RequestInfo &r) {
        if (re && std::regex_search(r.url, *re)) {
            hits.push_back(r);
            if (!all && self != nullptr) self->stop();
        }
        return true;
    };
    if (console) {
        opt.on_console = [](const std::string &level, const std::string &text) {
            std::fprintf(stderr, "console.%s: %s\n", level.c_str(), text.c_str());
        };
    }
    lwv::Browser browser(opt);
    self = &browser;
    const lwv::LoadResult r = browser.load(url);
    std::string evaluated;
    if (!eval.empty()) evaluated = browser.evaluate(eval);

    if (json) {
        std::printf("{\"ok\":%s,\"error\":%s,\"final_url\":%s,\"stopped_early\":%s,\"requests\":[", r.ok ? "true" : "false",
                    json_str(r.error).c_str(), json_str(r.final_url).c_str(), r.stopped_early ? "true" : "false");
        for (size_t i = 0; i < r.requests.size(); ++i) {
            const auto &q = r.requests[i];
            std::printf("%s{\"kind\":\"%s\",\"method\":%s,\"status\":%ld,\"url\":%s,\"frame\":%s}", i ? "," : "",
                        lwv::kind_name(q.kind), json_str(q.method).c_str(), q.status, json_str(q.url).c_str(),
                        json_str(q.frame_url).c_str());
        }
        std::printf("],\"matches\":[");
        for (size_t i = 0; i < hits.size(); ++i) std::printf("%s%s", i ? "," : "", json_str(hits[i].url).c_str());
        std::printf("],\"script_errors\":[");
        for (size_t i = 0; i < r.script_errors.size(); ++i) std::printf("%s%s", i ? "," : "", json_str(r.script_errors[i]).c_str());
        std::printf("]%s%s}\n", eval.empty() ? "" : ",\"eval\":", eval.empty() ? "" : json_str(evaluated).c_str());
    } else {
        if (!r.ok) std::fprintf(stderr, "lwv: %s\n", r.error.empty() ? "page did not load" : r.error.c_str());
        if (re) {
            for (const auto &h : hits) std::printf("%s\n", h.url.c_str());
        } else {
            for (const auto &q : r.requests) {
                std::printf("%-8s %4ld %s\n", lwv::kind_name(q.kind), q.status, q.url.c_str());
            }
        }
        if (errors) {
            for (const auto &e : r.script_errors) std::fprintf(stderr, "script error: %s\n", e.c_str());
        }
        if (html) std::printf("%s\n", r.html.c_str());
        if (!eval.empty()) std::printf("%s\n", evaluated.c_str());
    }
    if (re) return hits.empty() ? 1 : 0;
    return r.ok ? 0 : 1;
}
