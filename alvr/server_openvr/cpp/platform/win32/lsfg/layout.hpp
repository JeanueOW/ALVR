#pragma once
#include "core.hpp"
#include <algorithm>
#include <cmath>

namespace lsfg {
struct Size {
    unsigned w, h;
    constexpr Size ceil_div(unsigned x, unsigned y) const {
        return { (w + x - 1) / x, (h + y - 1) / y };
    }
    constexpr Size down(unsigned level) const { return { w >> level, h >> level }; }
    constexpr bool operator==(const Size&) const = default;
};

inline Size scaled(Size size, float scale) {
    return { static_cast<unsigned>(size.w * scale), static_cast<unsigned>(size.h * scale) };
}
struct Layout4 {
    Size flow;
    unsigned levels = 0;
    Layout4(Size size, float scale)
        : flow(scaled(size, scale)) {
        while (levels < 10 && std::min(flow.w, flow.h) > (1u << (levels + 2)))
            ++levels;
    }
    Size f(unsigned i) const { return flow.ceil_div(1u << i, 1u << i); }
};
struct Layout3 {
    unsigned levels;
    float scale;
    Size flow;
    Layout3(Size size, float requested)
        : levels(size.h * requested > 512 ? 7u : 6u)
        , scale(requested)
        , flow(scaled(size, scale)) {
        if (q(0).w < 32 || q(0).h < 32) {
            scale = std::ceil(128.0f / std::min(size.w, size.h) * 100.0f) / 100.0f;
            flow = scaled(size, scale);
        }
    }
    Size h(unsigned i) const { return flow.down(i).ceil_div(2, 2); }
    Size q(unsigned i) const { return h(i).ceil_div(2, 2); }
    Size ui(unsigned i) const {
        Size s = q(0).down(i);
        return { std::max(1u, s.w), std::max(1u, s.h) };
    }
};
} // namespace lsfg
