#pragma once

// Text contrast: how readable one color is on another, and the smallest
// change that makes it readable enough. Behind the improve_contrast and
// minimum_contrast settings.
//
// Contrast is WCAG 2's ratio of relative luminances, from 1 (the same) to 21
// (black on white): 4.5 is its bar for body text, 3 for large text.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace contrast {

struct Color { uint8_t r = 0, g = 0, b = 0; };

// sRGB's encoding undone, for a value from 0 to 1.
inline float to_linear(float v) {
    return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
}

inline float luminance(const Color& c) {
    static const std::array<float, 256> linear = [] {
        std::array<float, 256> t{};
        for (int i = 0; i < 256; ++i) t[static_cast<size_t>(i)] = to_linear(i / 255.0f);
        return t;
    }();
    return 0.2126f * linear[c.r] + 0.7152f * linear[c.g] + 0.0722f * linear[c.b];
}

inline float ratio(float a, float b) { return (std::max(a, b) + 0.05f) / (std::min(a, b) + 0.05f); }

enum class Toward { Lighter, Darker };

// `c` moved toward white or black only as far as it takes to reach `target`
// against a background of luminance `bg`; as it is when it already does, and
// all the way when nothing would.
inline Color raise(const Color& c, float bg, float target, Toward toward) {
    if (ratio(luminance(c), bg) >= target) return c;
    const float end = toward == Toward::Lighter ? 255.0f : 0.0f;
    auto moved = [&](int step) {
        auto mix = [&](uint8_t v) { return static_cast<uint8_t>(std::lround(v + (end - v) * step / 255.0f)); };
        return Color{ mix(c.r), mix(c.g), mix(c.b) };
    };
    // The far side of the background counts, not passing it on the way: a
    // color darker than the background and moving lighter gets less readable
    // before it gets more so.
    auto reaches = [&](int step) {
        const float l = luminance(moved(step));
        return (toward == Toward::Lighter ? l > bg : l < bg) && ratio(l, bg) >= target;
    };
    int lo = 0, hi = 255;
    while (lo < hi) {
        const int mid = (lo + hi) / 2;
        if (reaches(mid)) hi = mid;
        else lo = mid + 1;
    }
    return moved(lo);
}

// Which way to move text on a background a program painted: the way it
// already leans if there's room that way, else whichever has more.
inline Toward direction_on(const Color& c, float bg, float target) {
    const float white = ratio(1.0f, bg), black = ratio(0.0f, bg);
    const Toward roomier = white >= black ? Toward::Lighter : Toward::Darker;
    const bool lighter = luminance(c) >= bg;
    if ((lighter ? white : black) >= target) return lighter ? Toward::Lighter : Toward::Darker;
    return roomier;
}

} // namespace contrast
