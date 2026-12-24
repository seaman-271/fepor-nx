// SPDX-License-Identifier: GPL-2.0-or-later
#include "smaa_tables.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace fepor_nx {
namespace {

struct Area {
    float above = 0, below = 0;
};
struct Point {
    float x, y;
};

// Between the edge (y = 0) and the line from a to b, inside the pixel that starts at x.
Area under(Point a, Point b, float x) {
    const float slope = (b.y - a.y) / (b.x - a.x);
    const float x2 = x + 1.f;
    const float y1 = a.y + slope * (x - a.x), y2 = a.y + slope * (x2 - a.x);
    if (!((x >= a.x && x < b.x) || (x2 > a.x && x2 <= b.x))) return {};
    constexpr float kFlat = 1e-4f;
    if ((y1 < 0) == (y2 < 0) || std::fabs(y1) < kFlat || std::fabs(y2) < kFlat) {
        const float mean = (y1 + y2) / 2.f;
        return mean < 0 ? Area{-mean, 0} : Area{0, mean};
    }
    // The line crosses the edge in this pixel: a triangle on either side.
    const float cross = a.x - a.y / slope;
    const float part = cross - std::floor(cross);
    const float first = cross > a.x ? std::fabs(y1) * part / 2.f : 0.f;
    const float second = cross < b.x ? std::fabs(y2) * (1.f - part) / 2.f : 0.f;
    return y1 < 0 ? Area{first, second} : Area{second, first};
}

Area sum(Area a, Area b) { return {a.above + b.above, a.below + b.below}; }

// Short U shapes are rounder than the straight lines say.
Area rounded(float length, Area a, Area b) {
    const float p = std::min(length / 32.f, 1.f);
    const auto soften = [&](float v) { return std::sqrt(v * 2.f) * 0.5f * (1.f - p) + v * p; };
    return {soften(a.above) + soften(b.above), soften(a.below) + soften(b.below)};
}

// What crosses the line's end: 1 a pixel edge on the far side, 3 on this side, 4 both.
Area shape(int leftEnd, int rightEnd, float left, float right) {
    const float d = left + right + 1.f;
    const auto height = [](int end) { return end == 1 ? 0.5f : end == 3 ? -0.5f : 0.f; };
    float l = height(leftEnd), r = height(rightEnd);
    if (leftEnd == 4 && rightEnd == 4) return {};
    // A line with both at one end goes on straight from the other end's side.
    if (leftEnd == 4 && r != 0) l = -r;
    if (rightEnd == 4 && l != 0) r = -l;
    if (l == 0 && r == 0) return {};
    const Point middle{d / 2.f, 0};
    if (l != 0 && r != 0 && l != r) return under({0, l}, {d, r}, left);
    const Area a = l != 0 ? under({0, l}, middle, left) : Area{};
    const Area b = r != 0 ? under(middle, {d, r}, left) : Area{};
    if (l != 0 && r != 0) return rounded(d, a, b);
    if (l != 0) return left <= right ? a : Area{};
    return left >= right ? b : Area{};
}

}  // namespace

void smaa_area_table(uint8_t* out) {
    std::memset(out, 0, kSmaaAreaSize * kSmaaAreaSize * 2);
    const auto byte = [](float v) { return uint8_t(std::clamp(v, 0.f, 1.f) * 255.f + 0.5f); };
    for (const int leftEnd : {0, 1, 3, 4})
        for (const int rightEnd : {0, 1, 3, 4})
            for (int y = 0; y < 16; y++)
                for (int x = 0; x < 16; x++) {
                    // The distances are stored by their square root.
                    const Area a = shape(leftEnd, rightEnd, float(x * x), float(y * y));
                    uint8_t* texel = out + 2 * (size_t(rightEnd * 16 + y) * kSmaaAreaSize + size_t(leftEnd * 16 + x));
                    texel[0] = byte(a.above);
                    texel[1] = byte(a.below);
                }
}

void smaa_ends_table(uint8_t* out) {
    std::memset(out, 0, kSmaaEndsW * kSmaaEndsH);
    // Four neighbours as bits: 1 the far pixel in the row before, 2 the near one
    // there, 4 the far and 8 the near one in this row. The filter weighs them
    // 1, 3, 7 and 21 thirty-seconds.
    const auto filtered = [](int bits) {
        return (bits & 1 ? 1 : 0) + (bits & 2 ? 3 : 0) + (bits & 4 ? 7 : 0) + (bits & 8 ? 21 : 0);
    };
    for (int cross = 0; cross < 16; cross++)
        for (int line = 0; line < 16; line++) {
            int left = 0, right = 0;
            if (line & 8) {
                left = (line & 4) && !(cross & 2) && !(cross & 8) ? 2 : 1;
                if (!(cross & 2) && !(cross & 8)) right = (line & 4) && !(cross & 1) && !(cross & 4) ? 2 : 1;
            }
            uint8_t* row = out + size_t(filtered(line)) * kSmaaEndsW;
            row[filtered(cross)] = uint8_t(127 * left);
            row[filtered(cross) + kSmaaEndsW / 2] = uint8_t(127 * right);
        }
}

}  // namespace fepor_nx
