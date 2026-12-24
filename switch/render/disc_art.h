// SPDX-License-Identifier: GPL-2.0-or-later
// Pictures read from the player's disc image, for the forecast panel and the side borders.
#pragma once

#include <cstdint>
#include <vector>

namespace fepor_nx {
struct Pixel {
    float r = 0, g = 0, b = 0, a = 0;  // colour times alpha, 0..1
};
struct Picture {
    int w = 0, h = 0;
    std::vector<Pixel> px;
    Picture() = default;
    Picture(int w_, int h_) : w(w_), h(h_), px(size_t(w_) * h_) {}
    Pixel& at(int x, int y) { return px[size_t(y) * w + x]; }
    const Pixel& at(int x, int y) const { return px[size_t(y) * w + x]; }
};

inline uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
inline uint32_t be16(const uint8_t* p) { return (uint32_t)p[0] << 8 | p[1]; }

/// Where a file of a top-level folder is on the disc.
bool find_file(const std::vector<uint8_t>& fst, const char* dir, const char* name, uint32_t& off, uint32_t& size);
/// CMPR texture: 8x8 tiles of four 4x4 blocks.
Picture decode_cmpr(const uint8_t* p, int w, int h);
/// Copy part of src to dst at (x, y), resized to w x h (Catmull-Rom, widened when shrinking).
void stretch(Picture& dst, int x, int y, int w, int h, const Picture& src, int sx, int sy, int sw, int sh);
}  // namespace fepor_nx
