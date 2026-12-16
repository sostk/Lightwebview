// SPDX-License-Identifier: MIT
#include "websocket.hpp"

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <random>

#include "crypto.hpp"

namespace lwv {
namespace {

constexpr size_t kMaxMessage = 32u << 20;
constexpr int64_t kHandshakeMs = 15000, kCloseMs = 3000;

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string random_bytes(size_t n) {
    std::random_device rd;
    std::string s(n, '\0');
    for (char &c : s) c = static_cast<char>(rd() & 0xff);
    return s;
}

std::string base64(const std::string &s) {
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < s.size(); i += 3) {
        uint32_t v = 0;
        for (size_t j = 0; j < 3; ++j) v = v << 8 | (i + j < s.size() ? static_cast<uint8_t>(s[i + j]) : 0);
        for (size_t j = 0; j < 4; ++j) out += i + j <= s.size() ? kAlphabet[v >> (18 - 6 * j) & 63] : '=';
    }
    return out;
}

std::string lower(std::string s) {
    for (char &c : s) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return s;
}

std::string trim(const std::string &s) {
    const size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t\r");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

bool valid_utf8(const std::string &s) {
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<uint8_t>(s[i]);
        const size_t n = c < 0x80 ? 1 : c >= 0xc2 && c < 0xe0 ? 2 : c >= 0xe0 && c < 0xf0 ? 3 : c >= 0xf0 && c < 0xf5 ? 4 : 0;
        if (n == 0 || i + n > s.size()) return false;
        for (size_t j = 1; j < n; ++j)
            if ((static_cast<uint8_t>(s[i + j]) & 0xc0) != 0x80) return false;
        const uint8_t next = n > 1 ? static_cast<uint8_t>(s[i + 1]) : 0;
        if ((c == 0xe0 && next < 0xa0) || (c == 0xed && next > 0x9f) || (c == 0xf0 && next < 0x90) || (c == 0xf4 && next > 0x8f)) return false;
        i += n;
    }
    return true;
}

}  // namespace

WebSocket::WebSocket(Request request, Events events) : request_(std::move(request)), events_(std::move(events)) {
    if (pipe2(pipe_, O_NONBLOCK | O_CLOEXEC) != 0) pipe_[0] = pipe_[1] = -1;
    thread_ = std::thread([this] { run(); });
}

WebSocket::~WebSocket() {
    stop();
    thread_.join();
    for (const int fd : pipe_)
        if (fd >= 0) ::close(fd);
}

void WebSocket::wake() {
    const char c = 0;
    if (pipe_[1] >= 0 && write(pipe_[1], &c, 1) < 0) return;  // full: it will wake anyway
}

void WebSocket::stop() {
    stopped_ = true;
    wake();
}

void WebSocket::queue(int opcode, const std::string &payload, uint64_t counted) {
    std::string f(1, static_cast<char>(0x80 | opcode));
    const uint64_t n = payload.size();
    if (n < 126) {
        f += static_cast<char>(0x80 | n);
    } else {
        const int bytes = n < 65536 ? 2 : 8;
        f += static_cast<char>(0x80 | (bytes == 2 ? 126 : 127));
        for (int i = bytes; i-- > 0;) f += static_cast<char>(n >> (8 * i));
    }
    const std::string mask = random_bytes(4);
    f += mask;
    const size_t at = f.size();
    f += payload;
    for (size_t i = 0; i < payload.size(); ++i) f[at + i] = static_cast<char>(f[at + i] ^ mask[i & 3]);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closing_) return;  // nothing follows a close frame
        closing_ = opcode == 8;
        out_.push_back(Out{std::move(f), counted, opcode == 8});
    }
    wake();
}

void WebSocket::send(bool text, std::string data) {
    buffered_ += data.size();  // also when it cannot go any more, as browsers count it
    const uint64_t n = data.size();
    queue(text ? 1 : 2, data, n);
}

void WebSocket::close(int code, const std::string &reason) {
    std::string p;
    if (code != 0) p = std::string{static_cast<char>(code >> 8), static_cast<char>(code)} + reason;
    queue(8, p, 0);
}

bool WebSocket::handshake(Connection &c, std::string *rest, std::string *protocol) {
    const std::string http = "http" + request_.url.substr(2);  // ws: is http:, wss: is https:
    const size_t host_at = http.find("://") + 3, path_at = http.find_first_of("/?", host_at);
    std::string host = http.substr(host_at, path_at == std::string::npos ? path_at : path_at - host_at);
    if (const size_t at = host.rfind('@'); at != std::string::npos) host.erase(0, at + 1);
    std::string path = path_at == std::string::npos ? "/" : http.substr(path_at);
    if (path[0] != '/') path = "/" + path;
    const std::string key = base64(random_bytes(16));
    std::string head = "GET " + path + " HTTP/1.1\r\nHost: " + host + "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key +
                       "\r\nSec-WebSocket-Version: 13\r\nOrigin: " + request_.origin + "\r\nUser-Agent: " + request_.user_agent + "\r\n";
    if (!request_.protocols.empty()) head += "Sec-WebSocket-Protocol: " + request_.protocols + "\r\n";
    const std::string cookies = request_.jar != nullptr ? request_.jar->header_for(http) : std::string();
    if (!cookies.empty()) head += "Cookie: " + cookies + "\r\n";
    head += "\r\n";
    const int64_t until = now_ms() + kHandshakeMs;
    size_t sent = 0, end = std::string::npos;
    std::string in;
    while (end == std::string::npos) {
        if (stopped_ || now_ms() > until || in.size() > 65536) return false;
        if (sent < head.size()) {
            const long n = c.send(head.data() + sent, head.size() - sent);
            if (n < 0) return false;
            sent += static_cast<size_t>(n);
        }
        char buf[4096];
        const long n = c.receive(buf, sizeof buf);
        if (n < 0) return false;
        if (n == 0) {
            pollfd p[2] = {{c.socket(), static_cast<short>(sent < head.size() ? POLLIN | POLLOUT : POLLIN), 0}, {pipe_[0], POLLIN, 0}};
            poll(p, 2, 200);
            char drop[64];
            while (pipe_[0] >= 0 && read(pipe_[0], drop, sizeof drop) > 0) {}
            continue;
        }
        in.append(buf, static_cast<size_t>(n));
        end = in.find("\r\n\r\n");
    }
    *rest = in.substr(end + 4);
    in.resize(end + 2);
    if (in.rfind("HTTP/1.1 101", 0) != 0) return false;
    bool upgrade = false, connection = false, accept = false;
    for (size_t at = in.find("\r\n") + 2; at < in.size();) {
        const size_t stop = in.find("\r\n", at), colon = in.find(':', at);
        if (colon < stop) {
            const std::string name = lower(trim(in.substr(at, colon - at))), v = trim(in.substr(colon + 1, stop - colon - 1));
            if (name == "upgrade") upgrade = lower(v) == "websocket";
            else if (name == "connection") connection = lower(v).find("upgrade") != std::string::npos;
            else if (name == "sec-websocket-accept") accept = v == base64(crypto::digest(crypto::Hash::Sha1, key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"));
            else if (name == "sec-websocket-protocol") *protocol = v;
            else if (name == "sec-websocket-extensions") return false;  // none was offered
            else if (name == "set-cookie" && request_.jar != nullptr) request_.jar->set_from_header(http, v);
        }
        at = stop + 2;
    }
    if (!protocol->empty() && (", " + request_.protocols + ", ").find(", " + *protocol + ", ") == std::string::npos) return false;
    return upgrade && connection && accept;
}

void WebSocket::run() {
    int code = 1006;
    std::string reason;
    bool clean = false;
    Connection c;
    std::string in, protocol;
    const auto finish = [&] {
        if (!stopped_) events_.closed(code, reason, clean);
        connecting_ = false;
        ended_ = true;
    };
    if (!c.open("http" + request_.url.substr(2), &stopped_) || !handshake(c, &in, &protocol)) return finish();
    if (!stopped_) events_.opened(protocol);
    connecting_ = false;

    std::string message;
    int kind = 0;            // of the message in pieces: 1 text, 2 binary
    bool close_sent = false, gone = false;
    int64_t close_by = 0;
    const auto fail = [&](int why) {  // a protocol error: say so, then end
        code = 1006;
        close(why, "");
        close_by = now_ms() + 500;
        gone = true;
    };
    while (!stopped_) {
        // what has arrived
        while (!gone && !clean && in.size() >= 2) {
            const auto b0 = static_cast<uint8_t>(in[0]), b1 = static_cast<uint8_t>(in[1]);
            const int opcode = b0 & 15;
            const bool last = (b0 & 0x80) != 0;
            uint64_t n = b1 & 127;
            size_t head = 2;
            if (n >= 126) {
                const size_t bytes = n == 126 ? 2 : 8;
                if (in.size() < 2 + bytes) break;
                n = 0;
                for (size_t i = 0; i < bytes; ++i) n = n << 8 | static_cast<uint8_t>(in[2 + i]);
                head += bytes;
            }
            if ((b0 & 0x70) != 0 || (b1 & 0x80) != 0 || (opcode >= 8 && (!last || n > 125))) { fail(1002); break; }
            if (n > kMaxMessage || message.size() + n > kMaxMessage) { fail(1009); break; }
            if (in.size() < head + n) break;
            const std::string payload = in.substr(head, n);
            in.erase(0, head + n);
            if (opcode == 8) {
                if (payload.size() == 1 || (payload.size() > 2 && !valid_utf8(payload.substr(2)))) { fail(1002); break; }
                code = payload.empty() ? 1005 : static_cast<uint8_t>(payload[0]) << 8 | static_cast<uint8_t>(payload[1]);
                reason = payload.size() > 2 ? payload.substr(2) : std::string();
                clean = true;
                close(payload.empty() ? 0 : code, "");  // the answer, unless ours went first
                if (close_by == 0) close_by = now_ms() + kCloseMs;
            } else if (opcode == 9) {
                queue(10, payload, 0);
            } else if (opcode == 1 || opcode == 2 || opcode == 0) {
                if ((opcode == 0) != (kind != 0)) { fail(1002); break; }
                if (opcode != 0) kind = opcode;
                message += payload;
                if (last) {
                    if (kind == 1 && !valid_utf8(message)) { fail(1007); break; }
                    if (!stopped_) events_.message(kind == 1, std::move(message));
                    message.clear();
                    kind = 0;
                }
            } else if (opcode != 10) {
                fail(1002);
                break;
            }
        }
        // what is to go
        bool waiting = false, broken = false;
        for (;;) {
            std::string *bytes = nullptr;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!out_.empty()) bytes = &out_.front().bytes;  // only this thread takes away; a deque's elements stay put
            }
            if (bytes == nullptr) break;
            const long n = c.send(bytes->data(), bytes->size());
            if (n < 0) { broken = true; break; }
            if (n == 0) { waiting = true; break; }
            bytes->erase(0, static_cast<size_t>(n));
            if (!bytes->empty()) continue;
            std::lock_guard<std::mutex> lock(mutex_);
            buffered_ -= out_.front().message;
            if (out_.front().close) {
                close_sent = true;
                if (close_by == 0) close_by = now_ms() + kCloseMs;
            }
            out_.pop_front();
        }
        if (broken || (close_sent && (clean || gone)) || (close_by != 0 && now_ms() > close_by)) break;
        char buf[16384];
        const long n = c.receive(buf, sizeof buf);
        if (n < 0) break;
        if (n > 0) {
            in.append(buf, static_cast<size_t>(n));
            continue;
        }
        pollfd p[2] = {{c.socket(), static_cast<short>(waiting ? POLLIN | POLLOUT : POLLIN), 0}, {pipe_[0], POLLIN, 0}};
        poll(p, 2, close_by != 0 ? 100 : pipe_[0] < 0 ? 50 : 30000);
        char drop[64];
        while (pipe_[0] >= 0 && read(pipe_[0], drop, sizeof drop) > 0) {}
    }
    finish();
}

}  // namespace lwv
