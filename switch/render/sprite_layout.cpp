// SPDX-License-Identifier: GPL-2.0-or-later
#include "sprite_layout.h"

#include <algorithm>

namespace fepor_nx {

using fepor::rt::GxRenderState;
using fepor::rt::GxTextureDesc;
using fepor::rt::GxVertex;

bool guest_box(const GxVertex* v, const GxRenderState& st, int count, GuestBox& box) {
    float left = 1e6f, right = -1e6f, top = 1e6f, bottom = -1e6f;
    for (int i = 0; i < count; i++) {
        const float* p = v[i].pos;
        if (!(p[3] > 0.00001f)) return false;
        const float x = st.viewport[0] + (0.5f + 0.5f * p[0] / p[3]) * st.viewport[2];
        const float y = st.viewport[1] + (0.5f - 0.5f * p[1] / p[3]) * st.viewport[3];
        left = std::min(left, x);
        right = std::max(right, x);
        top = std::min(top, y);
        bottom = std::max(bottom, y);
    }
    box = GuestBox{left, right, top, bottom};
    return true;
}

void SpriteCell::fit(const GxVertex* v, const GxRenderState& st, const GxTextureDesc* tex, bool battle, int count) {
    shift = 0;
    drop = 0;
    fill = Fill::None;
    clampUv = false;
    hasBox = false;
    if (battle && !st.perspective && st.viewport[2] > 1) {
        if (!guest_box(v, st, count, box)) return;
        hasBox = true;
        // Top: crest, gauges, digits, weapon. Bottom: the two name plates.
        const bool topRow = box.top >= 3 && box.bottom <= 103;
        const bool bottomRow = box.top >= 350 && box.bottom <= 416;
        if ((topRow || bottomRow) && box.width() <= 208 && box.height() <= 82) {
            if (box.left >= 70 && box.right <= kGuestCentre) shift = kMoveLeft;
            else if (box.left >= kGuestCentre && box.right <= 535) shift = kMoveRight;
        }
    }
    if (tex) fit_texture(v, st, *tex, count);
}

void SpriteCell::fit_texture(const GxVertex* v, const GxRenderState& st, const GxTextureDesc& tex, int count) {
    if (st.perspective && (tex.width > 256 || tex.height > 256)) return;
    const float dim[2] = {tex.width * tex.uv_s, tex.height * tex.uv_t};
    const float q = v[0].uv[0][2];
    if (!(q > 0.00001f)) return;
    bool inset = false;
    for (int k = 0; k < 2; k++) {
        if (!(dim[k] >= 8)) return;
        float low = 1e6f, high = -1e6f;
        for (int i = 0; i < count; i++) {
            if (v[i].uv[0][2] != q) return;
            const float u = v[i].uv[0][k];
            low = std::min(low, u);
            high = std::max(high, u);
        }
        for (int i = 0; i < count; i++) {
            const float u = v[i].uv[0][k];
            if (u != low && u != high) return;  // not a rectangle
        }
        const float size = k ? float(tex.height) : float(tex.width);
        const float first = low * dim[k] / q, last = high * dim[k] / q;  // in texels
        if (!(first >= -0.01f && last <= size + 0.01f && last - first >= 4)) return;
        uvLow[k] = low;
        uvHigh[k] = high;
        // Leave the outer edges of clamped textures alone, and pictures that
        // already start and end at texel centres.
        const bool repeat = k ? tex.wrap_t : tex.wrap_s;
        const float halfTexel = 0.5f * q / dim[k];
        if ((first > 0.1f || repeat) && std::abs(first - std::round(first)) < 0.05f) {
            uvLow[k] += halfTexel;
            inset = true;
        }
        if ((last < size - 0.1f || repeat) && std::abs(last - std::round(last)) < 0.05f) {
            uvHigh[k] -= halfTexel;
            inset = true;
        }
    }
    clampUv = inset;
}

bool SpriteRect::measure(const GxVertex* v, int count, const GxRenderState& st, const GxTextureDesc& tex) {
    const float w = v->pos[3], q = v->uv[0][2];
    if (!(w > 0 && q > 0)) return false;
    unsigned corners = 0;  // bit per corner found
    for (int j = 0; j < 2; ++j) {
        float low = 1e8f, high = -1e8f, uvMin = 1e8f, uvMax = -1e8f;
        for (int i = 0; i < count; ++i) {
            if (v[i].pos[3] != w || v[i].uv[0][2] != q) return false;
            const float x = v[i].pos[j], u = v[i].uv[0][j];
            low = std::min(low, x);
            high = std::max(high, x);
            uvMin = std::min(uvMin, u);
            uvMax = std::max(uvMax, u);
        }
        const float size = j ? tex.height : tex.width;
        const float scale = size * (j ? tex.uv_t : tex.uv_s);
        if (!(scale > 0 && high > low && st.viewport[j + 2] > 0)) return false;
        const float first = uvMin * scale / q, last = uvMax * scale / q;  // in texels
        if (!(first >= -0.01f && last <= size + 0.01f && last - first >= 1)) return false;
        span[j] = (high - low) * st.viewport[2 + j] / (2 * w);
        // Clip-space y points up: the top edge is the high one.
        origin[j] = st.viewport[j] + st.viewport[2 + j] * (0.5f + (j ? -high : low) / (2 * w));
        edge[j] = j ? high : low;
        texels[j] = last - first;
        const bool flip = (v->pos[j] == edge[j]) != (v->uv[0][j] == uvMin);
        uvStart[j] = flip ? uvMax : uvMin;
        const float uvEnd = flip ? uvMin : uvMax;
        for (int i = 0; i < count; ++i) {
            const float x = v[i].pos[j];
            if ((x != low && x != high) || v[i].uv[0][j] != (x == edge[j] ? uvStart[j] : uvEnd)) return false;
            if (j) corners |= 1u << ((x == high ? 2 : 0) + (v[i].pos[0] == v[0].pos[0] ? 0 : 1));
        }
    }
    return corners == 15;
}

bool SpriteRect::is_glyph(const GxTextureDesc& tex) const {
    if (!(texels[0] <= 32 && texels[1] <= 32)) return false;
    // The font. In the wide picture a 16 texel glyph covers 12 guest columns.
    // Accept punctuation too, so that one dot does not disqualify a whole line.
    if (is_texture(tex, kGxI4, 256, 256) && span[0] > .65f && span[1] > .8f && std::abs(span[1] - texels[1]) < .15f &&
        (std::abs(span[0] - texels[0] * .75f) < .16f || std::abs(span[0] - texels[0]) < .15f))
        return true;
    return within(span[0], 2, 26) && within(span[1], 7, 26) && texels[1] >= 6 && std::abs(texels[0] - span[0]) < 1.1f &&
           std::abs(texels[1] - span[1]) < 1.1f;
}

SpriteKind SpriteRect::classify(const GxVertex* v, int count, const GxRenderState& st, const GxTextureDesc& tex,
                                const SpriteHints& hints) {
    measured = measure(v, count, st, tex);
    if (!measured) return SpriteKind::Other;
    // The places below are those in the wide picture.
    const float narrow = hints.wide ? 1.f : .75f;
    const float x = (origin[0] + span[0] * .5f - kGuestCentre) * narrow + kGuestCentre, width = span[0] * narrow;
    const float y = origin[1] + span[1] * .5f;  // x and y: the centre
    // The unit photo that follows the map cursor.
    if (hints.popup && within(width, 44, 52) && within(span[1], 58, 66) && within(texels[0], 59, 66) &&
        within(texels[1], 56, 66) && natural_size(hints.wide))
        return SpriteKind::Popup;
    // Talk portraits and the tiles that animate their eyes and mouth.
    if (!hints.unitScreen && tex.format == kGxC8 && whole(tex, .02f) && natural_size(hints.wide)) {
        const bool base = tex.width == 192 && tex.height == 128;
        const bool tile = within(tex.width, 8, 48) && within(tex.height, 8, 40) && (x < 229 || x > 370) &&
                          (within(y, 27, 117) || within(y, 322, 421));
        if (base || tile) return SpriteKind::Dialogue;
    }
    // The portrait on the unit screen, and its animated tiles.
    if (hints.unitScreen && within(x, 286, 343) && within(y, 52, 106) && within(width, 6, 39) &&
        within(span[1], 7, 37) && within(texels[0], 8, 48) && within(texels[1], 8, 48))
        return SpriteKind::Face;
    if (hints.unitScreen && within(x, 285, 344) && within(y, 42, 92) && within(width, 64, 160) &&
        within(span[1], 64, 144) && texels[0] >= 56 && texels[1] >= 56)
        return SpriteKind::Portrait;
    return hints.font && is_glyph(tex) ? SpriteKind::Glyph : SpriteKind::Other;
}

// Keep the covered pixel centres, but put the edges on whole pixels instead of
// sampling beyond a glyph's cell in the texture.
void SpriteRect::align_pixels(const NativeGrid& grid, float shift, const GxRenderState& st, float w) {
    for (int j = 0; j < 2; ++j) {
        const float scale = j ? grid.h / kGuestHeight : grid.w / kGuestWidth;
        const float start = (origin[j] + (j ? 0 : shift)) * scale, end = start + span[j] * scale;
        const float first = std::ceil(start - .5f), last = std::ceil(end - .5f);
        const float toClip = (j ? -2.f : 2.f) * w / (scale * st.viewport[j + 2]);
        snap[j][0] = last > first ? (first - start) * toClip : 0.f;
        snap[j][1] = last > first ? (last - end) * toClip : 0.f;
    }
}

bool SpriteRect::align_filler(const GxVertex* v, const GxTextureDesc& tex, const NativeGrid& grid, float shift,
                              const GxRenderState& st) {
    if (!measure(v, 4, st, tex)) return false;
    for (int j = 0; j < 2; ++j) {
        const float scale = j ? grid.h / kGuestHeight : grid.w / kGuestWidth;
        const float start = (origin[j] + (j ? 0 : shift)) * scale, end = start + span[j] * scale;
        const float toClip = (j ? -2.f : 2.f) * v->pos[3] / (scale * st.viewport[j + 2]);
        snap[j][0] = (std::floor(start + .02f) - start) * toClip;
        snap[j][1] = (std::floor(end + .02f) - end) * toClip;
    }
    return true;
}

}  // namespace fepor_nx
