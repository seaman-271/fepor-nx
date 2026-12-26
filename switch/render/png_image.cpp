// SPDX-License-Identifier: GPL-2.0-or-later
#include "png_image.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <new>

namespace fepor_nx {
namespace {

constexpr uint8_t kSignature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
constexpr const char* kDamaged = "damaged";
constexpr const char* kNoMemory = "too large for the free memory";

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

// ---- Inflate (RFC 1951)

class Bits {
public:
    Bits(const uint8_t* data, size_t size) : at_(data), end_(data + size) {}
    void fill() {
        while (count_ <= 56) {
            if (at_ < end_) bits_ |= uint64_t(*at_++) << count_;
            else if (++beyond_ > 16) return;
            count_ += 8;
        }
    }
    uint32_t peek(int n) const { return uint32_t(bits_ & ((uint64_t(1) << n) - 1)); }
    void skip(int n) {
        bits_ >>= n;
        count_ -= n;
    }
    uint32_t take(int n) {
        fill();
        const uint32_t v = peek(n);
        skip(n);
        return v;
    }
    void to_byte() { skip(count_ & 7); }
    bool bad() const { return beyond_ > 16 || count_ < 0; }

private:
    const uint8_t *at_, *end_;
    uint64_t bits_ = 0;
    int count_ = 0, beyond_ = 0;
};

// Codes of up to 10 bits are looked up at once, longer ones bit by bit.
class Huffman {
public:
    bool build(const uint8_t* lengths, int n) {
        std::memset(count_, 0, sizeof count_);
        std::memset(fast_, 0, sizeof fast_);
        for (int i = 0; i < n; i++) count_[lengths[i]]++;
        count_[0] = 0;
        int left = 1, first[16] = {};
        for (int bits = 1; bits < 16; bits++) {
            left = left * 2 - count_[bits];
            if (left < 0) return false;
            first[bits] = first[bits - 1] + count_[bits - 1];
        }
        int next[16], code[16] = {};
        std::memcpy(next, first, sizeof next);
        for (int bits = 1; bits < 16; bits++) code[bits] = (code[bits - 1] + count_[bits - 1]) << 1;
        for (int i = 0; i < n; i++) {
            const int bits = lengths[i];
            if (!bits) continue;
            symbols_[next[bits]++] = uint16_t(i);
            const int c = code[bits]++;
            if (bits > kFast) continue;
            int back = 0;
            for (int k = 0; k < bits; k++) back |= (c >> k & 1) << (bits - 1 - k);
            for (; back < 1 << kFast; back += 1 << bits) fast_[back] = uint16_t(i << 4 | bits);
        }
        return true;
    }
    int read(Bits& in) const {
        if (const uint16_t hit = fast_[in.peek(kFast)]) {
            in.skip(hit & 15);
            return hit >> 4;
        }
        int code = 0, first = 0, index = 0;
        const uint32_t bits = in.peek(15);
        for (int n = 1; n < 16; n++) {
            code |= bits >> (n - 1) & 1;
            if (code - count_[n] < first) {
                in.skip(n);
                return symbols_[index + code - first];
            }
            index += count_[n];
            first = (first + count_[n]) << 1;
            code <<= 1;
        }
        return -1;
    }

private:
    static constexpr int kFast = 10;
    uint16_t count_[16], symbols_[288], fast_[1 << kFast];
};

bool inflate(const uint8_t* data, size_t size, uint8_t* out, size_t room) {
    static constexpr uint16_t kLength[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                             31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static constexpr uint8_t kLengthBits[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                                2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static constexpr uint16_t kBack[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                                           193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static constexpr uint8_t kBackBits[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                              6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    static constexpr uint8_t kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    Bits in(data, size);
    size_t at = 0;
    Huffman codes, backs;
    for (bool last = false; !last;) {
        last = in.take(1);
        const uint32_t kind = in.take(2);
        if (kind == 0) {
            in.to_byte();
            const uint32_t n = in.take(16), check = in.take(16);
            if ((n ^ check) != 0xFFFF || n > room - at) return false;
            for (uint32_t i = 0; i < n; i++) out[at++] = uint8_t(in.take(8));
            if (in.bad()) return false;
            continue;
        }
        if (kind == 3) return false;
        uint8_t lengths[320];
        int literals = 288, distances = 30;
        if (kind == 1) {
            for (int i = 0; i < 288; i++) lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            std::memset(lengths + 288, 5, 30);
        } else {
            literals = int(in.take(5)) + 257;
            distances = int(in.take(5)) + 1;
            const int n = int(in.take(4)) + 4;
            if (literals > 286 || distances > 30) return false;
            uint8_t small[19] = {};
            for (int i = 0; i < n; i++) small[kOrder[i]] = uint8_t(in.take(3));
            if (!codes.build(small, 19)) return false;
            for (int i = 0; i < literals + distances;) {
                in.fill();
                const int symbol = codes.read(in);
                if (symbol < 0 || in.bad()) return false;
                if (symbol < 16) {
                    lengths[i++] = uint8_t(symbol);
                    continue;
                }
                if (symbol == 16 && !i) return false;
                const uint8_t v = symbol == 16 ? lengths[i - 1] : 0;
                int times = symbol == 16 ? 3 + int(in.take(2)) : symbol == 17 ? 3 + int(in.take(3)) : 11 + int(in.take(7));
                if (times > literals + distances - i) return false;
                while (times--) lengths[i++] = v;
            }
        }
        if (!codes.build(lengths, literals) || !backs.build(lengths + literals, distances)) return false;
        for (;;) {
            in.fill();  // enough for one length and distance: 15 + 5 + 15 + 13 bits
            int symbol = codes.read(in);
            if (symbol < 0 || in.bad()) return false;
            if (symbol < 256) {
                if (at == room) return false;
                out[at++] = uint8_t(symbol);
                continue;
            }
            if (symbol == 256) break;
            symbol -= 257;
            if (symbol >= 29) return false;
            size_t length = kLength[symbol] + in.peek(kLengthBits[symbol]);
            in.skip(kLengthBits[symbol]);
            const int far = backs.read(in);
            if (far < 0 || far >= 30) return false;
            const size_t back = kBack[far] + in.peek(kBackBits[far]);
            in.skip(kBackBits[far]);
            if (back > at || length > room - at) return false;
            const uint8_t* from = out + at - back;
            for (uint8_t* to = out + at; to < out + at + length; to++) *to = *from++;
            at += length;
        }
    }
    return at == room;
}

// ---- Lines of pixels

int paeth(int a, int b, int c) {
    const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

// line: the filter's number, then the bytes. above: the line before, or null.
bool unfilter(uint8_t* line, const uint8_t* above, size_t bytes, size_t step) {
    uint8_t* p = line + 1;
    const uint8_t* up = above ? above + 1 : nullptr;
    switch (line[0]) {
        case 0: return true;
        case 1:
            for (size_t i = step; i < bytes; i++) p[i] = uint8_t(p[i] + p[i - step]);
            return true;
        case 2:
            if (up)
                for (size_t i = 0; i < bytes; i++) p[i] = uint8_t(p[i] + up[i]);
            return true;
        case 3:
            for (size_t i = 0; i < bytes; i++)
                p[i] = uint8_t(p[i] + (((i >= step ? p[i - step] : 0) + (up ? up[i] : 0)) >> 1));
            return true;
        case 4:
            for (size_t i = 0; i < bytes; i++)
                p[i] = uint8_t(p[i] + paeth(i >= step ? p[i - step] : 0, up ? up[i] : 0, up && i >= step ? up[i - step] : 0));
            return true;
    }
    return false;
}

struct Format {
    uint32_t depth = 0, type = 0, channels = 0;
    uint8_t palette[256][4];
    bool keyed = false;  // one colour is transparent
    uint32_t key[3] = {};
};

void convert(const Format& f, const uint8_t* line, uint32_t count, uint8_t* to, size_t step) {
    if (f.depth == 8 && f.type == 6 && step == 4) {
        std::memcpy(to, line, size_t(count) * 4);
        return;
    }
    const uint32_t most = (1u << std::min(f.depth, 8u)) - 1;
    for (uint32_t x = 0; x < count; x++, to += step) {
        uint32_t v[4] = {}, full[4] = {};
        for (uint32_t c = 0; c < f.channels; c++) {
            if (f.depth == 16) {
                const uint8_t* p = line + (size_t(x) * f.channels + c) * 2;
                full[c] = p[0] << 8 | p[1];
                v[c] = p[0];
            } else if (f.depth == 8) {
                full[c] = v[c] = line[size_t(x) * f.channels + c];
            } else {
                const uint32_t bit = x * f.depth;
                full[c] = line[bit >> 3] >> (8 - f.depth - (bit & 7)) & most;
                v[c] = f.type == 3 ? full[c] : full[c] * 255 / most;
            }
        }
        if (f.type == 3) {
            std::memcpy(to, f.palette[v[0]], 4);
            continue;
        }
        const bool grey = f.channels < 3;
        to[0] = uint8_t(v[0]);
        to[1] = uint8_t(v[grey ? 0 : 1]);
        to[2] = uint8_t(v[grey ? 0 : 2]);
        to[3] = f.type & 4 ? uint8_t(v[f.channels - 1]) : 255;
        if (f.keyed && full[0] == f.key[0] && (grey || (full[1] == f.key[1] && full[2] == f.key[2]))) to[3] = 0;
    }
}

}  // namespace

bool png_size(const uint8_t* file, size_t size, uint32_t& width, uint32_t& height) {
    if (size < 33 || std::memcmp(file, kSignature, 8) || std::memcmp(file + 12, "IHDR", 4)) return false;
    width = be32(file + 16);
    height = be32(file + 20);
    return true;
}

const char* png_read(const uint8_t* file, size_t size, uint32_t maxSide, size_t spare, PngImage& out) {
    if (!png_size(file, size, out.width, out.height)) return "not a .png file";
    const uint32_t w = out.width, h = out.height;
    if (!w || !h || w > maxSide || h > maxSide) return "too wide or too high";
    Format f;
    f.depth = file[24];
    f.type = file[25];
    const bool interlaced = file[28] == 1;
    static constexpr uint8_t kChannels[7] = {1, 0, 3, 1, 2, 0, 4};
    f.channels = f.type < 7 ? kChannels[f.type] : 0;
    const bool small = f.depth == 1 || f.depth == 2 || f.depth == 4;
    if (!f.channels || file[28] > 1 || !(f.depth == 8 || (small && (f.type == 0 || f.type == 3)) || (f.depth == 16 && f.type != 3)))
        return kDamaged;
    for (int i = 0; i < 256; i++) f.palette[i][0] = f.palette[i][1] = f.palette[i][2] = 0, f.palette[i][3] = 255;

    // The compressed data comes in pieces: join them in the order they are in.
    std::unique_ptr<uint8_t[]> data(new (std::nothrow) uint8_t[size]);
    if (!data) return kNoMemory;
    size_t packed = 0;
    for (size_t at = 8; size - at >= 12;) {
        const uint32_t n = be32(file + at);
        const uint8_t *name = file + at + 4, *from = name + 4;
        if (n > size - at - 12) return kDamaged;
        const auto is = [&](const char* text) { return !std::memcmp(name, text, 4); };
        if (is("IDAT")) {
            std::memcpy(data.get() + packed, from, n);
            packed += n;
        } else if (is("PLTE")) {
            for (uint32_t i = 0; i < std::min(n / 3, 256u); i++) std::memcpy(f.palette[i], from + i * 3, 3);
        } else if (is("tRNS") && f.type == 3) {
            for (uint32_t i = 0; i < std::min(n, 256u); i++) f.palette[i][3] = from[i];
        } else if (is("tRNS") && n >= f.channels * 2) {
            f.keyed = true;
            for (uint32_t i = 0; i < std::min(f.channels, 3u); i++) f.key[i] = from[i * 2] << 8 | from[i * 2 + 1];
        } else if (is("IEND")) {
            break;
        }
        at += size_t(n) + 12;
    }
    if (packed < 6) return kDamaged;

    struct Part {
        uint32_t x, y, dx, dy;
    };
    static constexpr Part kWhole[1] = {{0, 0, 1, 1}};
    static constexpr Part kAdam[7] = {{0, 0, 8, 8}, {4, 0, 8, 8}, {0, 4, 4, 8}, {2, 0, 4, 4}, {0, 2, 2, 4}, {1, 0, 2, 2}, {0, 1, 1, 2}};
    const Part* parts = interlaced ? kAdam : kWhole;
    const int count = interlaced ? 7 : 1;
    const uint32_t bits = f.depth * f.channels;
    const auto columns = [&](const Part& p) { return w > p.x ? (w - p.x + p.dx - 1) / p.dx : 0; };
    const auto rows = [&](const Part& p) { return h > p.y ? (h - p.y + p.dy - 1) / p.dy : 0; };
    const auto line = [&](uint32_t n) { return (size_t(n) * bits + 7) / 8; };
    size_t raw = 0;
    for (int i = 0; i < count; i++)
        if (columns(parts[i])) raw += (line(columns(parts[i])) + 1) * rows(parts[i]);
    std::unique_ptr<uint8_t[]> lines(new (std::nothrow) uint8_t[raw]);
    out.rgba.reset(new (std::nothrow) uint8_t[size_t(w) * h * 4 + spare]);
    if (!lines || !out.rgba) return kNoMemory;
    if ((data[0] & 15) != 8 || (data[1] & 32) || !inflate(data.get() + 2, packed - 2, lines.get(), raw)) return kDamaged;
    uint8_t* p = lines.get();
    for (int i = 0; i < count; i++) {
        const Part& part = parts[i];
        const uint32_t n = columns(part);
        const size_t bytes = line(n);
        const uint8_t* above = nullptr;
        for (uint32_t y = 0; n && y < rows(part); y++) {
            if (!unfilter(p, above, bytes, std::max(bits / 8, 1u))) return kDamaged;
            convert(f, p + 1, n, &out.rgba[(size_t(part.y + y * part.dy) * w + part.x) * 4], size_t(part.dx) * 4);
            above = p;
            p += bytes + 1;
        }
    }
    return nullptr;
}

}  // namespace fepor_nx
