// SPDX-License-Identifier: GPL-2.0-or-later
#include "disc_art.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace fepor_nx {
bool find_file(const std::vector<uint8_t>& fst, const char* dir, const char* name, uint32_t& off, uint32_t& size) {
    if (fst.size() < 12) return false;
    const size_t n = be32(fst.data() + 8);
    if (n == 0 || n > fst.size() / 12) return false;
    const auto is = [&](const uint8_t* e, const char* want) {
        const size_t at = n * 12 + (be32(e) & 0xffffffu), len = std::strlen(want) + 1;
        return at + len <= fst.size() && std::memcmp(fst.data() + at, want, len) == 0;
    };
    for (size_t i = 1, end = 0; i < n; i++) {
        const uint8_t* e = fst.data() + i * 12;
        if (e[0]) {
            if (is(e, dir)) end = std::min<size_t>(be32(e + 8), n);
        } else if (i < end && is(e, name)) {
            off = be32(e + 4);
            size = be32(e + 8);
            return true;
        }
    }
    return false;
}

Picture decode_cmpr(const uint8_t* p, int w, int h) {
    Picture out(w, h);
    const auto colour = [](uint32_t v) {
        return Pixel{float(v >> 11) / 31.f, float(v >> 5 & 63) / 63.f, float(v & 31) / 31.f, 1.f};
    };
    const auto mix = [](const Pixel& a, const Pixel& b, float t) {
        return Pixel{a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, 1.f};
    };
    for (int ty = 0; ty < h; ty += 8)
        for (int tx = 0; tx < w; tx += 8)
            for (int k = 0; k < 4; k++, p += 8) {
                const uint32_t a = be16(p), b = be16(p + 2), bits = be32(p + 4);
                Pixel c[4] = {colour(a), colour(b)};
                if (a > b) c[2] = mix(c[0], c[1], .375f), c[3] = mix(c[0], c[1], .625f);
                else c[2] = mix(c[0], c[1], .5f);  // c[3] stays transparent
                for (int i = 0; i < 16; i++) {
                    const int x = tx + (k & 1) * 4 + i % 4, y = ty + (k >> 1) * 4 + i / 4;
                    if (x < w && y < h) out.at(x, y) = c[bits >> (30 - 2 * i) & 3];
                }
            }
    return out;
}

void stretch(Picture& dst, int x, int y, int w, int h, const Picture& src, int sx, int sy, int sw, int sh) {
    struct Tap {
        int from = 0;
        std::vector<float> w;
    };
    const auto taps = [](int to, int from) {
        std::vector<Tap> out(to);
        const float scale = float(from) / to, support = 2.f * std::max(scale, 1.f);
        for (int i = 0; i < to; i++) {
            const float c = (i + .5f) * scale - .5f;
            const int a = std::max(0, (int)std::ceil(c - support)),
                      b = std::min(from - 1, (int)std::floor(c + support));
            float sum = 0;
            out[i].from = a;
            for (int j = a; j <= b; j++) {
                const float t = std::abs(j - c) / std::max(scale, 1.f);
                const float v = t < 1 ? (1.5f * t - 2.5f) * t * t + 1 : t < 2 ? ((-.5f * t + 2.5f) * t - 4) * t + 2 : 0;
                out[i].w.push_back(v);
                sum += v;
            }
            for (float& v : out[i].w) v /= sum;
        }
        return out;
    };
    const auto tx = taps(w, sw), ty = taps(h, sh);
    Picture mid(w, sh);
    const auto add = [](Pixel& d, const Pixel& s, float k) {
        d.r += s.r * k, d.g += s.g * k, d.b += s.b * k, d.a += s.a * k;
    };
    for (int j = 0; j < sh; j++)
        for (int i = 0; i < w; i++)
            for (size_t k = 0; k < tx[i].w.size(); k++)
                add(mid.at(i, j), src.at(sx + tx[i].from + int(k), sy + j), tx[i].w[k]);
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            Pixel p;
            for (size_t k = 0; k < ty[j].w.size(); k++) add(p, mid.at(i, ty[j].from + int(k)), ty[j].w[k]);
            const auto lim = [](float v) { return std::clamp(v, 0.f, 1.f); };
            dst.at(x + i, y + j) = {lim(p.r), lim(p.g), lim(p.b), lim(p.a)};
        }
}
}  // namespace fepor_nx
