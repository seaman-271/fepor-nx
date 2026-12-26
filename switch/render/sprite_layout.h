// SPDX-License-Identifier: GPL-2.0-or-later
// 2D pictures (sprites) in guest pixels: where they are on the screen, how far
// they move for the wide picture, and which part of their texture they show.
#pragma once

#include <cmath>
#include <cstdint>

#include "fepor/rt.h"

namespace fepor_nx {

// The visible picture in guest pixels, and what 16:9 leaves of the 4:3 layout in it.
constexpr float kGuestWidth = 608.f, kGuestHeight = 448.f, kGuestCentre = 304.f;
constexpr float kNarrowLeft = 76.f, kNarrowRight = 532.f;  // edges of a 4:3 picture
constexpr float kNarrowWidth = kNarrowRight - kNarrowLeft;
// Elements at the sides of the 4:3 layout move this far to reach the screen's sides.
constexpr float kMoveLeft = -61.f, kMoveRight = 62.f;
// The frame of the big dialogue box moves this far out when the box fills the width.
constexpr float kBoxApart = 70.25f;
// Upper edge of the HP bars of a fight on the map when they are at the bottom, away from
// the units. Those the game puts above kFightBarsAbove stay at the top.
constexpr float kFightBarTop = 278.f + 138.f * kGuestHeight / 720.f, kFightBarsAbove = 180.f;

// GX texture formats.
enum GxFormat : uint8_t {
    kGxI4 = 0,
    kGxI8 = 1,
    kGxIa4 = 2,
    kGxIa8 = 3,
    kGxRgb565 = 4,
    kGxRgb5a3 = 5,
    kGxRgba8 = 6,
    kGxC4 = 8,
    kGxC8 = 9,
    kGxC14 = 10,
    kGxCmpr = 14,
};

inline bool within(float v, float low, float high) { return v >= low && v <= high; }
inline bool near(float v, float target, float distance) { return std::abs(v - target) < distance; }

inline bool is_texture(const fepor::rt::GxTextureDesc& tex, GxFormat format, uint32_t width, uint32_t height) {
    return tex.format == format && tex.width == width && tex.height == height;
}

// Visible picture in output pixels. The guest's hidden margins use the same
// scale. Shared edges round once, so adjacent rectangles stay adjacent.
struct NativeGrid {
    int w, h;
    int x(int v) const { return (v * w + 304) / 608; }
    int y(int v) const { return (v * h + 224) / 448; }
};
constexpr NativeGrid native_grid(int resolution, bool wide = true) {
    if (!wide) return resolution == 0 ? NativeGrid{640, 480} : resolution == 2 ? NativeGrid{1440, 1080} : NativeGrid{960, 720};
    return resolution == 0 ? NativeGrid{854, 480} : resolution == 2 ? NativeGrid{1920, 1080} : NativeGrid{1280, 720};
}

struct GuestBox {
    float left = 0, right = 0, top = 0, bottom = 0;
    float width() const { return right - left; }
    float height() const { return bottom - top; }
    float middle() const { return 0.5f * (left + right); }
};

// Screen bounds of a few vertices. False when one is behind the camera.
bool guest_box(const fepor::rt::GxVertex* v, const fepor::rt::GxRenderState& st, int count, GuestBox& box);

// One quad: how far it moves, and the limits that keep its texture coordinates
// from sampling the neighbours on a shared texture.
struct SpriteCell {
    float shift = 0;  // guest pixels to the right
    float drop = 0;   // guest pixels down
    // Pictures of the base that fill the wide screen (render_base.cpp).
    // Apart: every corner moves outwards by kBoxApart.
    enum class Fill : uint8_t { None, Picture, Width, Apart, BarLeft, BarRight };
    Fill fill = Fill::None;
    float uExtend = 0;  // of the inner edge of a bar
    float uvLow[2]{}, uvHigh[2]{};
    GuestBox box;  // when hasBox
    bool clampUv = false, hasBox = false;

    void fit(const fepor::rt::GxVertex* v, const fepor::rt::GxRenderState& st, const fepor::rt::GxTextureDesc* tex,
             bool battle, int count);

private:
    void fit_texture(const fepor::rt::GxVertex* v, const fepor::rt::GxRenderState& st,
                     const fepor::rt::GxTextureDesc& tex, int count);
};

enum class SpriteKind { Other, Face, Portrait, Glyph, Popup, Dialogue };

// What a draw's texture and the scene allow its quads to be.
struct SpriteHints {
    bool unitScreen = false, font = false, popup = false, dialogue = false;
    bool wide = true;  // the picture is squeezed to 3/4 around the middle
    bool any() const { return unitScreen || font || popup || dialogue; }
};

// An upright rectangle that shows an upright part of its texture. Index 0 is x, 1 is y.
struct SpriteRect {
    float snap[2][2]{};        // clip-space moves that put both edges on whole output pixels
    float origin[2], span[2];  // position and size in guest pixels
    float uvStart[2];          // texture coordinates at the left / top edge
    float edge[2];             // clip-space position of the left / top edge
    float texels[2];           // size in the texture
    bool measured = false;

    SpriteKind classify(const fepor::rt::GxVertex* v, int count, const fepor::rt::GxRenderState& st,
                        const fepor::rt::GxTextureDesc& tex, const SpriteHints& hints);
    // After classify(): shown whole and as big as the parts of a portrait that move.
    bool small_tile(const fepor::rt::GxTextureDesc& tex, bool wide) const {
        return tex.format == kGxC8 && within(tex.width, 8, 48) && within(tex.height, 8, 40) && whole(tex, .02f) &&
               natural_size(wide);
    }
    void align_pixels(const NativeGrid& grid, float shift, const fepor::rt::GxRenderState& st, float w);
    // Start on the pixel the left and top edges touch, even when they miss its centre.
    bool align_filler(const fepor::rt::GxVertex* v, const fepor::rt::GxTextureDesc& tex, const NativeGrid& grid,
                      float shift, const fepor::rt::GxRenderState& st);
    // Shown at the texture's full size.
    bool whole(const fepor::rt::GxTextureDesc& tex, float tolerance) const {
        return std::abs(texels[0] - tex.width) < tolerance && std::abs(texels[1] - tex.height) < tolerance;
    }

private:
    bool measure(const fepor::rt::GxVertex* v, int count, const fepor::rt::GxRenderState& st,
                 const fepor::rt::GxTextureDesc& tex);
    // Drawn at the size the picture gives a texture shown 1:1.
    bool natural_size(bool wide) const {
        return std::abs(span[0] - (wide ? .75f : 1.f) * texels[0]) < 1.25f && std::abs(span[1] - texels[1]) < 1.25f;
    }
    bool is_glyph(const fepor::rt::GxTextureDesc& tex) const;
};

}  // namespace fepor_nx
