// SPDX-License-Identifier: GPL-2.0-or-later
#include "side_border.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "disc_art.h"

namespace fepor_nx {
namespace {
constexpr int kArtW = 608, kArtH = 448;
Picture g_stone;
}  // namespace

bool border_load(const fepor::rt::Disc& disc) {
    std::vector<uint8_t> fst, head(0x100), data;
    uint32_t off = 0, size = 0;
    // ending/war_rec.tpl, picture 0: 608x448 CMPR, the wall behind the war record.
    if (!disc.sys_file("fst.bin", fst, nullptr) || !find_file(fst, "ending", "war_rec.tpl", off, size) ||
        size < head.size() || !disc.read_at(off, head.data(), head.size()))
        return false;
    const uint32_t table = be32(head.data() + 8);
    if (be32(head.data() + 4) < 1 || table > head.size() - 8) return false;
    const uint32_t image = be32(head.data() + table);
    if (image > head.size() - 12) return false;
    const uint8_t* t = head.data() + image;
    const uint32_t texels = be32(t + 8), bytes = kArtW * kArtH / 2;
    if (be16(t) != kArtH || be16(t + 2) != kArtW || be32(t + 4) != 14 || texels > size || size - texels < bytes)
        return false;
    data.resize(bytes);
    if (!disc.read_at(off + texels, data.data(), bytes)) return false;
    g_stone = decode_cmpr(data.data(), kArtW, kArtH);
    return true;
}

bool border_ready() { return g_stone.w != 0; }

int border_render(uint8_t* pixels, int screenHeight, bool dialogueBox) {
    const int h = std::min(screenHeight, kBorderMaxH);
    const float s = h / 720.f;
    const int side = (int)std::lround(160 * s), w = std::min((int)std::lround(192 * s), kBorderMaxW);
    static Picture stone;  // the same for both kinds
    if (stone.h != h) {
        stone = Picture(w, h);
        stretch(stone, 0, 0, w, h, g_stone, 0, 0, (int)std::lround(w * float(kArtH) / h), kArtH);
        // The wall is very dark on the disc: bring it up to the brightness of the frames around it.
        for (Pixel& p : stone.px) {
            const float v = (.299f * p.r + .587f * p.g + .114f * p.b) * 255.f / 57.f;
            const float light = std::min(1.f, .07f + .62f * std::pow(v, .8f));
            p = {light, light * .87f, light * .66f, 1.f};
        }
    }
    const int box = dialogueBox ? (int)std::lround(476 * s) : h;
    const auto byte = [](float v) { return (uint8_t)std::clamp((int)std::lround(v * 255.f), 0, 255); };
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const Pixel& p = stone.at(x, y);
            const float shade = 1.f - .2f * std::max(0.f, (20.f - x / s) / 20.f);
            float a = 1.f;
            if (x >= side) a = y < box ? std::pow(1.f - (x - side) / float(w - side), 1.3f) : 0.f;
            *pixels++ = byte(p.r * shade), *pixels++ = byte(p.g * shade), *pixels++ = byte(p.b * shade);
            *pixels++ = byte(a);
        }
    return w;
}
}  // namespace fepor_nx
