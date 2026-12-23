// SPDX-License-Identifier: GPL-2.0-or-later
// Removes the interlacing lines of the game's movies. The story movies are
// 24 pictures per second film spread over 30 by 3:2 pulldown (top field first),
// so two of every five pictures mix the lines of two film pictures. The odd
// lines of the picture before complete them without any loss. Lines that still
// comb (a scene cut, the resized opening movie) are averaged from their
// neighbours, only where something moved. Only the brightness needs this: the
// colours have half the lines, already averaged over both halves of the picture. Works on the GX I8 texture bytes:
// tiles of 8 x 4 pixels, 32 bytes each. No console code; tested on the PC.
#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace fepor_nx {

class MovieFilm {
public:
    enum Mode { Keep, Weave };
    struct Stats {
        unsigned pictures = 0, woven = 0, smoothed = 0;
    };

    // Brightness plane of the next movie picture. hold keeps src alive.
    const uint8_t* luma(uint64_t uid, const uint8_t* src, unsigned w, unsigned h, std::shared_ptr<const void> hold) {
        if (uid == uid_ && w == w_ && h == h_) return out_;
        const uint8_t* before = w == w_ && h == h_ ? cur_ : nullptr;
        std::shared_ptr<const void> beforeHold = std::move(hold_);
        w_ = w;
        h_ = h;
        uid_ = uid;
        cur_ = src;
        hold_ = std::move(hold);
        out_ = src;
        mode_ = Keep;
        ++stats.pictures;
        if (!before || (w & 7) || (h & 3) || h < 8) return src;
        const unsigned own = comb(src, src, before, 4), mixed = own > limit() ? comb(src, before, before, 4) : ~0u;
        const uint8_t* odd = src;
        if (own > limit() && mixed * 2 < own) {
            odd = before;
            mode_ = Weave;
            ++stats.woven;
        }
        const unsigned left = mode_ == Weave ? mixed : own;
        if (mode_ == Keep && left <= limit()) return src;
        build(buf_, src, odd, w, h);
        if (left > limit()) {
            smooth(buf_.data(), src, before);
            ++stats.smoothed;
        }
        return out_ = buf_.data();
    }
    void reset() { *this = MovieFilm(); }
    Mode mode() const { return mode_; }
    Stats stats;

private:
    static constexpr int kStep = 100;                     // product of both differences that counts as a comb
    static constexpr int kSmooth = 24;                    // the same, in a picture already found to comb
    static constexpr int kMove = 8;                       // difference to the picture before that counts as motion
    unsigned limit() const { return w_ * h_ / 8 / 400; }  // 0.25 % of the odd-line pixels looked at

    static bool combed(int a, int b, int e, int step = kStep) { return (b - a) * (b - e) > step; }
    static bool moved(int x, int y) { return std::abs(x - y) > kMove; }

    // Combing pixels when the even lines of top meet the odd lines of odd, in a quarter of the tiles.
    unsigned comb(const uint8_t* top, const uint8_t* odd, const uint8_t* before, unsigned skip) const {
        const unsigned row = w_ * 4;
        unsigned n = 0;
        for (unsigned y = 0; y + 4 < h_; y += 4)
            for (unsigned x = (y / 4 % skip) * 32; x < row; x += 32 * skip) {
                const uint8_t* t = top + y * w_ + x;
                const uint8_t* o = odd + y * w_ + x;
                const uint8_t* q = before + y * w_ + x;
                const uint8_t* below = t + row;
                unsigned m = 0;
                for (int i = 0; i < 8; i++) {
                    m += combed(t[i], o[8 + i], t[16 + i]) &
                         (moved(t[i], q[i]) | moved(top[y * w_ + x + 16 + i], q[16 + i]));
                    m += combed(t[16 + i], o[24 + i], below[i]) &
                         (moved(t[16 + i], q[16 + i]) | moved(below[i], q[row + i]));
                }
                n += m;
            }
        return n;
    }
    static void build(std::vector<uint8_t>& b, const uint8_t* even, const uint8_t* odd, unsigned w, unsigned h) {
        b.resize((size_t)w * h);
        uint8_t* d = b.data();
        for (size_t i = 0; i < (size_t)w * h; i += 32) {
            std::memcpy(d + i, even + i, 32);
            std::memcpy(d + i + 8, odd + i + 8, 8);
            std::memcpy(d + i + 24, odd + i + 24, 8);
        }
    }
    void smooth(uint8_t* d, const uint8_t* now, const uint8_t* before) {
        const unsigned row = w_ * 4;
        for (unsigned y = 0; y < h_; y += 4)
            for (unsigned x = 0; x < row; x += 32) {
                uint8_t* t = d + y * w_ + x;
                const uint8_t* s = now + y * w_ + x;
                const uint8_t* q = before + y * w_ + x;
                const bool last = y + 4 >= h_;
                const uint8_t* below = last ? t + 16 : t + row;
                const uint8_t* belowS = last ? s + 16 : s + row;
                const uint8_t* belowQ = last ? q + 16 : q + row;
                for (int i = 0; i < 8; i++) {
                    const int a = t[i], c = t[16 + i], e = below[i];
                    if (combed(a, t[8 + i], c, kSmooth) & (moved(s[i], q[i]) | moved(s[16 + i], q[16 + i])))
                        t[8 + i] = (uint8_t)((a + c + 1) >> 1);
                    if (combed(c, t[24 + i], e, kSmooth) & (moved(s[16 + i], q[16 + i]) | moved(belowS[i], belowQ[i])))
                        t[24 + i] = (uint8_t)((c + e + 1) >> 1);
                }
            }
    }

    uint64_t uid_ = 0;
    unsigned w_ = 0, h_ = 0;
    const uint8_t* cur_ = nullptr;
    const uint8_t* out_ = nullptr;
    std::shared_ptr<const void> hold_;
    std::vector<uint8_t> buf_;
    Mode mode_ = Keep;
};

}  // namespace fepor_nx
