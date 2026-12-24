// SPDX-License-Identifier: GPL-2.0-or-later
// Big spells pile up hundreds of glowing sprites, each one larger than the screen. Most of
// that is wasted: a glow fills less than half of its square, and where enough of them
// overlap a colour cannot get any brighter. This collects such sprites while they follow each
// other and draws them as one, without the parts that cannot change a pixel.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include "frame_queue.h"

namespace fepor_nx {

class GlowRun {
public:
    using Event = fepor::rt::Event;
    using GxVertex = fepor::rt::GxVertex;

    // Takes a draw that adds light through one texture. False when it is something else, or
    // does not go with the ones collected before: then build() comes first.
    bool take(const Event& ev);
    bool empty() const { return corners_.empty(); }
    // The collected sprites as triangles, and starts anew. No vertices when nothing is left.
    Event& build();

    struct Report {
        uint32_t sprites = 0, dropped = 0;
    };
    Report take_report() { return std::exchange(report_, {}); }

private:
    struct Point {
        float s, t;  // along the first and the last side of the sprite, 0..1
    };
    struct Polygon {
        static constexpr int kMost = 20;
        int count = 0;
        Point at[kMost];
        void clip(float a, float b, float c);  // keeps a*s + b*t + c >= 0
    };
    struct Sprite;
    // Facts about one texture. The glow in it is described by its outermost columns, rows and diagonals.
    struct Glow {
        struct Hull {
            float side[8];  // least x, most x, least y, most y, least x+y, most, least x-y, most
            bool nothing = true;
        };
        std::shared_ptr<const fepor::rt::TexSnap> picture;
        std::unordered_map<uint64_t, Hull> hulls;  // by part of the texture and least light
        // Of every square block of texels of some sizes, the least and the most light: each
        // colour times alpha
        using Light = uint16_t __attribute__((vector_size(8)));
        struct Block {
            Light least, most;
        };
        std::array<std::vector<Block>, 8> blocks;
        Light most{};  // in the whole texture
    };
    Glow& glow_of(const std::shared_ptr<const fepor::rt::TexSnap>& picture);
    const Glow::Hull& hull_of(Glow& glow, const float (&from)[2], const float (&to)[2], int least);
    const Glow::Block* blocks_of(Glow& glow, size_t number);

    bool measure(const GxVertex* v, Sprite& sprite) const;
    void find_useful(const Sprite& sprite, Glow& glow);
    void put_useful(const Sprite& sprite, const Polygon& shape);
    void put(const Sprite& sprite, const Polygon& shape);
    void put_quad(const GxVertex* v);

    // Light that is certain to be there, in steps of 1/255, for every tile of the screen.
    static constexpr int kTile = 16, kColumns = 38, kRows = 28;
    using Colour = float __attribute__((vector_size(16)));
    Colour light_[kRows][kColumns];
    // The tiles of a row in which the current sprite makes a difference: from left to right
    // without those from gap to gapEnd. None when left > right.
    struct Row {
        int left = 0, right = -1, gap = 0, gapEnd = -1;
        bool none() const { return left > right; }
        int tiles() const { return right - left - (gapEnd - gap); }
        bool join(const Row& other);  // false when that adds too many tiles
    };
    Row useful_[kRows];

    Event out_;
    std::vector<GxVertex> corners_;  // four per sprite
    std::vector<uint32_t> order_;
    std::unordered_map<uint64_t, Glow> glows_;
    Report report_;
};

}  // namespace fepor_nx
