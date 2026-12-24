// SPDX-License-Identifier: GPL-2.0-or-later
#include "jpeg.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace fepor::rt {
namespace {

constexpr uint8_t kZigZag[64] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
                                 41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
                                 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

// The tables printed in the standard (ITU T.81, annex K).
constexpr uint8_t kQuant[2][64] = {
    {16, 11, 10, 16, 24,  40,  51,  61,  12, 12, 14, 19, 26,  58,  60,  55,  14, 13, 16, 24, 40,  57,
     69, 56, 14, 17, 22,  29,  51,  87,  80, 62, 18, 22, 37,  56,  68,  109, 103, 77, 24, 35, 55, 64,
     81, 104, 113, 92, 49, 64, 78,  87,  103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99},
    {17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99,
     99, 99, 47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
     99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99}};

constexpr uint8_t kDcBits[2][16] = {{0, 1, 5, 1, 1, 1, 1, 1, 1}, {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1}};
constexpr uint8_t kDcValues[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
constexpr uint8_t kAcBits[2][16] = {{0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d},
                                    {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77}};
constexpr uint8_t kAcValues[2][162] = {
    {0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71,
     0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72,
     0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37,
     0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
     0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83,
     0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3,
     0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
     0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
     0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa},
    {0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22,
     0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1,
     0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36,
     0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
     0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
     0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a,
     0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba,
     0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
     0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa}};

/// cosine[x][u] of the 8-point transform, with its scale.
struct Cosines {
    float at[8][8];
    Cosines() {
        for (int x = 0; x < 8; x++)
            for (int u = 0; u < 8; u++)
                at[x][u] = (u ? 0.5f : 0.35355339f) * std::cos(float(2 * x + 1) * float(u) * 3.14159265f / 16.f);
    }
};
const Cosines& cosines() {
    static const Cosines c;
    return c;
}

// ---- Writing

struct Codes {
    uint16_t code[256] = {};
    uint8_t length[256] = {};
    Codes(const uint8_t* bits, const uint8_t* values) {
        uint32_t next = 0, k = 0;
        for (int n = 1; n <= 16; n++, next <<= 1)
            for (int i = 0; i < bits[n - 1]; i++, k++) {
                code[values[k]] = uint16_t(next++);
                length[values[k]] = uint8_t(n);
            }
    }
};

class Writer {
public:
    std::vector<uint8_t> out;
    void byte(uint32_t v) { out.push_back(uint8_t(v)); }
    void word(uint32_t v) { byte(v >> 8), byte(v); }
    void bits(uint32_t v, int n) {
        held_ = held_ << n | (v & ((1u << n) - 1));
        count_ += n;
        while (count_ >= 8) {
            const uint8_t b = uint8_t(held_ >> (count_ - 8));
            byte(b);
            if (b == 0xFF) byte(0);
            count_ -= 8;
        }
    }
    void end_bits() {
        if (count_) bits(0x7F, 8 - count_);
    }

private:
    uint32_t held_ = 0;
    int count_ = 0;
};

int magnitude(int v) {
    int n = 0;
    for (unsigned a = unsigned(std::abs(v)); a; a >>= 1) n++;
    return n;
}

void put_block(Writer& w, const float* px, const float* scale, int& dcBefore, const Codes& dc, const Codes& ac) {
    const auto& cs = cosines().at;
    float rows[64];
    for (int y = 0; y < 8; y++)
        for (int u = 0; u < 8; u++) {
            float s = 0;
            for (int x = 0; x < 8; x++) s += px[y * 8 + x] * cs[x][u];
            rows[y * 8 + u] = s;
        }
    int q[64];
    for (int i = 0; i < 64; i++) {
        const int at = kZigZag[i], v = at >> 3, u = at & 7;
        float s = 0;
        for (int y = 0; y < 8; y++) s += rows[y * 8 + u] * cs[y][v];
        q[i] = int(std::lround(s * scale[i]));
    }
    const auto value = [&](int v, int n) { w.bits(uint32_t(v < 0 ? v - 1 : v), n); };
    const int step = q[0] - dcBefore, n = magnitude(step);
    dcBefore = q[0];
    w.bits(dc.code[n], dc.length[n]);
    if (n) value(step, n);
    int zeros = 0;
    for (int i = 1; i < 64; i++) {
        if (!q[i]) {
            zeros++;
            continue;
        }
        for (; zeros > 15; zeros -= 16) w.bits(ac.code[0xF0], ac.length[0xF0]);
        const int m = magnitude(q[i]), symbol = zeros << 4 | m;
        w.bits(ac.code[symbol], ac.length[symbol]);
        value(q[i], m);
        zeros = 0;
    }
    if (zeros) w.bits(ac.code[0], ac.length[0]);
}

// ---- Reading

struct Table {
    bool set = false;
    uint8_t values[256] = {};
    int first[17] = {}, last[17] = {}, start[17] = {};  // codes of each length, -1: none
};

struct Reader {
    const uint8_t* p;
    const uint8_t* end;
    uint32_t held = 0;
    int count = 0;
    bool bad = false;

    int bit() {
        if (!count) {
            if (p >= end) return bad = true, 0;
            held = *p++;
            if (held == 0xFF) {
                if (p < end && *p == 0) p++;
                else return --p, bad = true, 0;  // a marker inside the data
            }
            count = 8;
        }
        return int(held >> --count & 1);
    }
    int bits(int n) {
        int v = 0;
        while (n--) v = v << 1 | bit();
        return v;
    }
    int value(int n) {
        const int v = bits(n);
        return n && v < 1 << (n - 1) ? v - (1 << n) + 1 : v;
    }
    int symbol(const Table& t) {
        int code = 0;
        for (int n = 1; n <= 16 && !bad; n++) {
            code = code << 1 | bit();
            if (t.last[n] >= 0 && code <= t.last[n]) return t.values[(t.start[n] + code - t.first[n]) & 255];
        }
        return bad = true, 0;
    }
};

struct Component {
    int id = 0, h = 1, v = 1, quant = 0, dc = 0, ac = 0, before = 0;
    uint32_t stride = 0;
    std::vector<uint8_t> pixels;
};

bool get_block(Reader& r, Component& c, const Table& dc, const Table& ac, const uint16_t* quant, uint8_t* out) {
    float f[64] = {};
    const int n = r.symbol(dc);
    if (n > 11) return false;
    c.before += r.value(n);
    f[0] = float(c.before * quant[0]);
    for (int i = 1; i < 64; i++) {
        const int s = r.symbol(ac), size = s & 15;
        if (r.bad) return false;
        if (!size) {
            if (s != 0xF0) break;
            i += 15;
            continue;
        }
        i += s >> 4;
        if (i > 63) return false;
        f[kZigZag[i]] = float(r.value(size) * quant[i]);
    }
    const auto& cs = cosines().at;
    float rows[64];
    for (int v = 0; v < 8; v++)
        for (int x = 0; x < 8; x++) {
            float s = 0;
            for (int u = 0; u < 8; u++) s += f[v * 8 + u] * cs[x][u];
            rows[v * 8 + x] = s;
        }
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++) {
            float s = 128.5f;
            for (int v = 0; v < 8; v++) s += rows[v * 8 + x] * cs[y][v];
            out[size_t(y) * c.stride + x] = uint8_t(std::clamp(s, 0.f, 255.f));
        }
    return !r.bad;
}

}  // namespace

std::vector<uint8_t> jpeg_encode(const uint8_t* rgba, uint32_t w, uint32_t h, int quality) {
    Writer out;
    const int percent = quality < 50 ? 5000 / std::max(quality, 1) : 200 - 2 * std::min(quality, 100);
    uint8_t quant[2][64];
    float scale[2][64];
    for (int t = 0; t < 2; t++)
        for (int i = 0; i < 64; i++) {
            quant[t][i] = uint8_t(std::clamp((kQuant[t][kZigZag[i]] * percent + 50) / 100, 1, 255));
            scale[t][i] = 1.f / quant[t][i];
        }
    out.word(0xFFD8);
    out.word(0xFFE0), out.word(16);
    for (const uint8_t b : {'J', 'F', 'I', 'F', '\0', '\1', '\1', '\0', '\0', '\1', '\0', '\1', '\0', '\0'}) out.byte(b);
    for (int t = 0; t < 2; t++) {
        out.word(0xFFDB), out.word(67), out.byte(t);
        for (const uint8_t q : quant[t]) out.byte(q);
    }
    out.word(0xFFC0), out.word(17), out.byte(8), out.word(h), out.word(w), out.byte(3);
    out.byte(1), out.byte(0x22), out.byte(0);
    out.byte(2), out.byte(0x11), out.byte(1);
    out.byte(3), out.byte(0x11), out.byte(1);
    for (int t = 0; t < 2; t++) {
        out.word(0xFFC4), out.word(19 + 12), out.byte(t);
        for (const uint8_t b : kDcBits[t]) out.byte(b);
        for (const uint8_t b : kDcValues) out.byte(b);
        out.word(0xFFC4), out.word(19 + 162), out.byte(0x10 | t);
        for (const uint8_t b : kAcBits[t]) out.byte(b);
        for (const uint8_t b : kAcValues[t]) out.byte(b);
    }
    out.word(0xFFDA), out.word(12), out.byte(3);
    out.byte(1), out.byte(0x00), out.byte(2), out.byte(0x11), out.byte(3), out.byte(0x11);
    out.byte(0), out.byte(63), out.byte(0);

    const Codes dc[2] = {{kDcBits[0], kDcValues}, {kDcBits[1], kDcValues}};
    const Codes ac[2] = {{kAcBits[0], kAcValues[0]}, {kAcBits[1], kAcValues[1]}};
    int before[3] = {};
    for (uint32_t my = 0; my < h; my += 16)
        for (uint32_t mx = 0; mx < w; mx += 16) {
            float luma[4][64], chroma[2][64] = {};
            for (uint32_t y = 0; y < 16; y++)
                for (uint32_t x = 0; x < 16; x++) {
                    const uint8_t* p = rgba + (size_t(std::min(my + y, h - 1)) * w + std::min(mx + x, w - 1)) * 4;
                    const float r = p[0], g = p[1], b = p[2];
                    luma[(y >> 3) * 2 + (x >> 3)][(y & 7) * 8 + (x & 7)] = 0.299f * r + 0.587f * g + 0.114f * b - 128.f;
                    const uint32_t at = (y >> 1) * 8 + (x >> 1);
                    chroma[0][at] += 0.25f * (-0.168736f * r - 0.331264f * g + 0.5f * b);
                    chroma[1][at] += 0.25f * (0.5f * r - 0.418688f * g - 0.081312f * b);
                }
            for (const auto& block : luma) put_block(out, block, scale[0], before[0], dc[0], ac[0]);
            put_block(out, chroma[0], scale[1], before[1], dc[1], ac[1]);
            put_block(out, chroma[1], scale[1], before[2], dc[1], ac[1]);
        }
    out.end_bits();
    out.word(0xFFD9);
    return std::move(out.out);
}

bool jpeg_decode(const uint8_t* data, size_t size, std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h) {
    if (size < 4 || data[0] != 0xFF || data[1] != 0xD8) return false;
    const uint8_t* p = data + 2;
    const uint8_t* const end = data + size;
    uint16_t quant[4][64] = {};
    Table tables[2][4];
    std::vector<Component> parts;
    int restart = 0, mostH = 1, mostV = 1;
    w = h = 0;
    while (end - p >= 4) {
        if (*p != 0xFF) return false;
        const int marker = p[1];
        if (marker == 0xFF) {
            p++;
            continue;
        }
        const size_t length = size_t(p[2]) << 8 | p[3];
        if (length < 2 || size_t(end - p) - 2 < length) return false;
        const uint8_t* q = p + 4;
        const uint8_t* const stop = p + 2 + length;
        p = stop;
        if (marker == 0xDB) {
            while (q < stop) {
                const int id = *q & 15, wide = *q >> 4;
                q++;
                if (id > 3 || stop - q < 64 * (wide ? 2 : 1)) return false;
                for (uint16_t& v : quant[id]) {
                    v = *q++;
                    if (wide) v = uint16_t(v << 8 | *q++);
                }
            }
        } else if (marker == 0xC4) {
            while (stop - q >= 17) {
                const int kind = *q >> 4, id = *q & 15;
                q++;
                if (kind > 1 || id > 3) return false;
                Table& t = tables[kind][id];
                int code = 0, k = 0;
                for (int n = 1; n <= 16; n++, code <<= 1) {
                    t.start[n] = k;
                    t.first[n] = code;
                    k += q[n - 1];
                    code += q[n - 1];
                    t.last[n] = q[n - 1] ? code - 1 : -1;
                }
                q += 16;
                if (k > 256 || stop - q < k) return false;
                std::memcpy(t.values, q, size_t(k));
                q += k;
                t.set = true;
            }
        } else if (marker == 0xDD) {
            if (stop - q < 2) return false;
            restart = q[0] << 8 | q[1];
        } else if (marker == 0xC0 || marker == 0xC1) {
            if (stop - q < 6 || q[0] != 8 || !parts.empty()) return false;
            h = uint32_t(q[1] << 8 | q[2]);
            w = uint32_t(q[3] << 8 | q[4]);
            const int n = q[5];
            q += 6;
            if (!w || !h || w > 1280 || h > 1280 || (n != 1 && n != 3) || stop - q < 3 * n) return false;
            for (int i = 0; i < n; i++, q += 3) {
                Component c;
                c.id = q[0];
                c.h = q[1] >> 4;
                c.v = q[1] & 15;
                c.quant = q[2] & 3;
                if (c.h < 1 || c.h > 2 || c.v < 1 || c.v > 2) return false;
                mostH = std::max(mostH, c.h);
                mostV = std::max(mostV, c.v);
                parts.push_back(std::move(c));
            }
        } else if (marker == 0xDA) {
            if (parts.empty() || stop - q < 1 + 2 * int(parts.size()) || *q != parts.size()) return false;
            q++;
            const uint32_t across = (w + 8 * mostH - 1) / (8 * mostH), down = (h + 8 * mostV - 1) / (8 * mostV);
            for (Component& c : parts) {
                c.dc = q[1] >> 4 & 3;
                c.ac = q[1] & 3;
                if (q[0] != c.id || !tables[0][c.dc].set || !tables[1][c.ac].set) return false;
                q += 2;
                c.stride = across * 8 * c.h;
                c.pixels.assign(size_t(c.stride) * down * 8 * c.v, 0);
            }
            Reader r{stop, end};
            for (uint32_t m = 0; m < across * down; m++) {
                if (restart && m && m % uint32_t(restart) == 0) {
                    r.count = 0;
                    if (end - r.p < 2 || r.p[0] != 0xFF || (r.p[1] & 0xF8) != 0xD0) return false;
                    r.p += 2;
                    for (Component& c : parts) c.before = 0;
                }
                for (Component& c : parts)
                    for (int y = 0; y < c.v; y++)
                        for (int x = 0; x < c.h; x++) {
                            uint8_t* to = &c.pixels[size_t(m / across * c.v + y) * 8 * c.stride + (m % across * c.h + x) * 8];
                            if (!get_block(r, c, tables[0][c.dc], tables[1][c.ac], quant[c.quant], to)) return false;
                        }
            }
            rgba.resize(size_t(w) * h * 4);
            uint8_t* out = rgba.data();
            for (uint32_t y = 0; y < h; y++)
                for (uint32_t x = 0; x < w; x++, out += 4) {
                    float v[3] = {0, 128, 128};
                    for (size_t i = 0; i < parts.size(); i++) {
                        const Component& c = parts[i];
                        v[i] = c.pixels[size_t(y * c.v / mostV) * c.stride + x * c.h / mostH];
                    }
                    const float cb = v[1] - 128.f, cr = v[2] - 128.f;
                    const auto put = [](float f) { return uint8_t(std::clamp(f + 0.5f, 0.f, 255.f)); };
                    out[0] = put(v[0] + 1.402f * cr);
                    out[1] = put(v[0] - 0.344136f * cb - 0.714136f * cr);
                    out[2] = put(v[0] + 1.772f * cb);
                    out[3] = 255;
                }
            return true;
        } else if (marker >= 0xC2 && marker <= 0xCF && marker != 0xC8 && marker != 0xCC) {
            return false;  // progressive and other kinds
        }
    }
    return false;
}

}  // namespace fepor::rt
