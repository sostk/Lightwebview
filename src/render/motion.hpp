// SPDX-License-Identifier: MIT
// What moves: the arithmetic of CSS animations and transitions. When and on what is the View's (page.cpp).
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "render/faces.hpp"

namespace lwv::render {

// ease, linear, cubic-bezier(...), steps(...), ...: how far (0 to 1, or a little beyond) at a part of the time.
double eased(const std::string &function, double t);

// One of a property's comma-separated list (which is repeated when shorter than others).
std::string nth(const std::string &list, size_t i);
double milliseconds(const std::string &time);  // 1.5s, 200ms

// An animation as its element's style has it.
struct Timing {
    double duration = 0, delay = 0;  // ms
    double iterations = 1;           // infinity
    std::string easing = "ease", direction = "normal", fill = "none";
    std::string whole = "linear";  // of a scripted one: how far all of it is
    bool paused = false;
};
struct Moment {
    bool applies = false;  // the element shows what the keyframes say
    bool active = false, over = false;
    double iteration = 0;
    double part = 0;       // of the keyframes, 0 to 1 (direction taken into account)
};
Moment moment(const Timing &t, double since);  // ms since it began, before the delay

// The two frames a property is between at `part`, and how far from one to the other. A null value: the style's own.
struct Between {
    const std::string *from = nullptr, *to = nullptr;
    double part = 0;
};
std::optional<Between> between(const Keyframes &k, const std::string &property, double part, const std::string &easing);

// Values that are numbers with units, colours and words alike in both, part of the way; nothing when they are not alike.
std::optional<std::string> mixed(const std::string &a, const std::string &b, double part);
// Of a transform: functions alike, or one of them none.
std::optional<std::string> mixed_transform(const std::string &a, const std::string &b, double part);

}  // namespace lwv::render
