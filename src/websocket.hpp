// SPDX-License-Identifier: MIT
// A WebSocket client (RFC 6455, no extensions) over a connection libcurl makes, on a thread of its own.
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "net.hpp"

namespace lwv {

class WebSocket {
 public:
    struct Request {
        std::string url;        // ws: or wss:
        std::string protocols;  // comma-separated, or ""
        std::string origin, user_agent;
        CookieJar *jar = nullptr;  // outlives the socket
    };
    // Called on the socket's thread. closed() is the last one, and always comes unless stop() was called.
    struct Events {
        std::function<void(std::string protocol)> opened;
        std::function<void(bool text, std::string data)> message;
        std::function<void(int code, std::string reason, bool clean)> closed;
    };

    WebSocket(Request request, Events events);
    ~WebSocket();  // waits for the thread
    void send(bool text, std::string data);
    void close(int code, const std::string &reason);  // code 0: none given
    bool connecting() const { return connecting_; }    // until opened() or closed() has returned
    bool ended() const { return ended_; }              // its thread has nothing left to do
    void stop();                                       // no more events; returns at once
    uint64_t buffered() const { return buffered_; }    // bytes of messages not sent yet

 private:
    struct Out {
        std::string bytes;
        uint64_t message = 0;  // the message's own size
        bool close = false;
    };
    void run();
    bool handshake(Connection &c, std::string *rest, std::string *protocol);
    void queue(int opcode, const std::string &payload, uint64_t counted);
    void wake();

    Request request_;
    Events events_;
    std::mutex mutex_;
    std::deque<Out> out_;
    std::atomic<uint64_t> buffered_{0};
    std::atomic<bool> stopped_{false}, ended_{false}, connecting_{true};
    bool closing_ = false;  // a close frame is queued or sent
    int pipe_[2] = {-1, -1};
    std::thread thread_;
};

}  // namespace lwv
