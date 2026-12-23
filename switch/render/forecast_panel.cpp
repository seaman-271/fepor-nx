// SPDX-License-Identifier: GPL-2.0-or-later
#include "forecast_panel.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace fepor_nx {
namespace {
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
struct Glyph {
    char c = 0;
    int w = 0, h = 0, top = 0;
    std::vector<uint8_t> alpha;
};

Picture g_parchment;          // right half; the left one is its mirror image
std::vector<Glyph> g_glyphs;  // the letters the panel needs

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint32_t be16(const uint8_t* p) { return (uint32_t)p[0] << 8 | p[1]; }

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

// CMPR texture: 8x8 tiles of four 4x4 blocks.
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

// Copy part of src to dst at (x, y), resized to w x h (Catmull-Rom, widened when shrinking).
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

const Glyph* glyph(char c) {
    for (const Glyph& g : g_glyphs)
        if (g.c == c) return &g;
    return nullptr;
}

constexpr int kLineH = 48, kBase = 30, kMiddle = 22;  // text line in font pixels
constexpr int kGap = 2;

int text_width(const char* t) {
    int w = -kGap;
    for (; *t; t++)
        if (const Glyph* g = glyph(*t)) w += g->w + kGap;
    return std::max(w, 1);
}

// align: 0 centred on x, 1 ends at x. y is the middle of the line.
void draw_text(Picture& dst, const char* t, float x, float y, int align, float scale, float r, float g, float b) {
    Picture line(text_width(t), kLineH);
    int pen = 0;
    for (; *t; t++) {
        const Glyph* gl = glyph(*t);
        if (!gl) continue;
        for (int j = 0; j < gl->h; j++)
            for (int i = 0; i < gl->w; i++) {
                const int yy = kBase - gl->top + j;
                if (yy < 0 || yy >= line.h || pen + i >= line.w) continue;
                const float a = gl->alpha[size_t(j) * gl->w + i] / 15.f;
                line.at(pen + i, yy) = {r * a, g * a, b * a, a};
            }
        pen += gl->w + kGap;
    }
    const int w = std::max(1, (int)std::lround(line.w * scale)), h = std::max(1, (int)std::lround(line.h * scale));
    Picture big(w, h);
    stretch(big, 0, 0, w, h, line, 0, 0, line.w, line.h);
    const int ox = (int)std::lround(x - (align ? w : w * .5f)), oy = (int)std::lround(y - kMiddle * scale);
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            const int dx = ox + i, dy = oy + j;
            if (dx < 0 || dy < 0 || dx >= dst.w || dy >= dst.h) continue;
            const Pixel& s = big.at(i, j);
            Pixel& d = dst.at(dx, dy);
            const float k = 1.f - s.a;
            d = {s.r + d.r * k, s.g + d.g * k, s.b + d.b * k, s.a + d.a * k};
        }
}

// The frame: corners keep their shape, edges and centre stretch.
Picture make_panel(int w, int h, int corner) {
    const Picture& s = g_parchment;
    Picture out(w, h);
    const int k = 26, half = w / 2, c = corner;  // k: corner size in the texture
    Picture r(w - half, h);
    const int cx = r.w - c;
    // The texture has no writing in its right half, below or beside row and column k.
    stretch(r, 0, c, cx, h - 2 * c, s, 0, k, s.w - k, s.h - 2 * k);
    stretch(r, 0, 0, cx, c, s, 0, 0, s.w - k, k);
    stretch(r, 0, h - c, cx, c, s, 0, s.h - k, s.w - k, k);
    stretch(r, cx, c, c, h - 2 * c, s, s.w - k, k, k, s.h - 2 * k);
    stretch(r, cx, 0, c, c, s, s.w - k, 0, k, k);
    stretch(r, cx, h - c, c, c, s, s.w - k, s.h - k, k, k);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < r.w; x++) {
            out.at(half + x, y) = r.at(x, y);
            if (half - 1 - x >= 0) out.at(half - 1 - x, y) = r.at(x, y);
        }
    return out;
}
}  // namespace

bool forecast_load(const fepor::rt::Disc& disc) {
    std::vector<uint8_t> fst, head(0x400), data;
    uint32_t off = 0, size = 0;
    if (!disc.sys_file("fst.bin", fst, nullptr)) return false;
    // window/jyokyo.tpl, picture 1: 352x144 CMPR, parchment with a border.
    if (!find_file(fst, "window", "jyokyo.tpl", off, size) || size < head.size() ||
        !disc.read_at(off, head.data(), head.size()))
        return false;
    const uint32_t table = be32(head.data() + 8);
    if (be32(head.data() + 4) < 2 || table > head.size() - 16) return false;
    const uint32_t image = be32(head.data() + table + 8);
    if (image > head.size() - 12) return false;
    const uint8_t* t = head.data() + image;
    const uint32_t texels = be32(t + 8), bytes = 352 * 144 / 2;
    if (be16(t) != 144 || be16(t + 2) != 352 || be32(t + 4) != 14 || texels > size || size - texels < bytes)
        return false;
    data.resize(bytes);
    if (!disc.read_at(off + texels, data.data(), bytes)) return false;
    const Picture whole = decode_cmpr(data.data(), 352, 144);
    Picture right(175, 138);  // the frame itself is 350x138
    for (int y = 0; y < right.h; y++)
        for (int x = 0; x < right.w; x++) right.at(x, y) = whole.at(175 + x, y);

    // Fonts/system.gcf: 16-byte glyph records, then 256x256 I4 sheets.
    if (!find_file(fst, "Fonts", "system.gcf", off, size) || size < 0x30 || !disc.read_at(off, head.data(), 0x30))
        return false;
    const uint32_t sheets = be32(head.data() + 0x24);
    if (sheets > size || sheets < 0x30 || sheets > 0x40000) return false;
    const uint32_t count = (sheets - 0x30) / 16;
    std::vector<uint8_t> records(count * 16), sheet(0x8000);
    if (!disc.read_at(off + 0x30, records.data(), records.size())) return false;
    std::vector<Glyph> glyphs;
    for (const char c : std::string("0123456789-HitDmgCrx")) {
        const uint8_t* rec = nullptr;
        for (uint32_t i = 0; i < count && !rec; i++)
            if (be16(&records[i * 16]) == (uint8_t)c) rec = &records[i * 16];
        if (!rec) return false;
        const uint32_t from = sheets + be16(rec + 2) * 0x8000u, u = be16(rec + 4), v = be16(rec + 6);
        Glyph g{c, rec[8], rec[9], rec[11], {}};
        if (from > size || size - from < sheet.size() || u + g.w > 256 || v + g.h > 256 ||
            !disc.read_at(off + from, sheet.data(), sheet.size()))
            return false;
        for (uint32_t y = v; y < v + g.h; y++)
            for (uint32_t x = u; x < u + g.w; x++) {
                const uint8_t b = sheet[(y / 8 * 32 + x / 8) * 32 + y % 8 * 4 + x % 8 / 2];
                g.alpha.push_back(x & 1 ? b & 15 : b >> 4);
            }
        glyphs.push_back(std::move(g));
    }
    g_glyphs = std::move(glyphs);
    g_parchment = std::move(right);
    return true;
}

bool forecast_ready() { return g_parchment.w != 0; }

ForecastImage forecast_render(uint8_t* pixels, int screenHeight, const fepor::rt::Forecast& f) {
    const float s = screenHeight / 720.f;
    const auto px = [&](float v) { return (int)std::lround(v * s); };
    const int w = std::min(px(250), kForecastMaxW), h = std::min(px(112), kForecastMaxH);
    static Picture frame;  // kept: only the numbers change between battles
    if (frame.w != w || frame.h != h) frame = make_panel(w, h, px(30));
    Picture p = frame;
    // Numbers end at these columns; the number of blows, if more than one, follows the damage.
    const float left = 65 * s, right = 212 * s;
    const auto row = [&](int i, const char* label, uint8_t a, uint8_t b) {
        const float y = (25 + i * 28) * s, scale = 1.12f * s;
        char n[8];
        draw_text(p, label, w * .5f, y, 0, scale, .44f, .29f, .11f);
        std::snprintf(n, sizeof n, "%d", a);
        draw_text(p, f.left.strikes ? n : "--", left, y, 1, scale, .15f, .11f, .07f);
        std::snprintf(n, sizeof n, "%d", b);
        draw_text(p, f.right.strikes ? n : "--", right, y, 1, scale, .15f, .11f, .07f);
    };
    row(0, "Hit", f.left.hit, f.right.hit);
    row(1, "Dmg", f.left.damage, f.right.damage);
    row(2, "Crt", f.left.crit, f.right.crit);
    const auto blows = [&](uint8_t strikes, float x) {
        if (strikes < 2) return;
        const char t[3] = {'x', char('0' + strikes), 0};
        const float scale = .95f * s;
        draw_text(p, t, x + 3 * s + text_width(t) * scale, 54 * s, 1, scale, .62f, .09f, .05f);
    };
    blows(f.left.strikes, left);
    blows(f.right.strikes, right);
    for (const Pixel& q : p.px) {
        const float k = q.a > 0 ? 255.f / q.a : 0;
        const auto b = [](float v) { return (uint8_t)std::clamp((int)std::lround(v), 0, 255); };
        *pixels++ = b(q.r * k), *pixels++ = b(q.g * k), *pixels++ = b(q.b * k);
        *pixels++ = b(q.a * .86f * 255.f);
    }
    return {w, h};
}
}  // namespace fepor_nx
