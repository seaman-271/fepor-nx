// SPDX-License-Identifier: GPL-2.0-or-later
// 2D draws. The game lays its screens out for 4:3 and its widescreen patch
// squeezes them into the middle of the picture. Here the parts that belong to a
// side move to the side of the screen, quad by quad and without stretching, and
// small pictures and text get a sampler that keeps them sharp.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "button_pictures.h"
#include "draw_call.h"
#include "renderer.h"

namespace fepor_nx {

using fepor::rt::log_printf;

namespace {

uint8_t color_byte(float x) {
    // Same rounding as lround(x * 255) for x in [0, 1], without a libm call.
    if (!(x > 0.0f)) return 0;
    if (x >= 1.0f) return 255;
    return (uint8_t)(int)(x * 255.0f + 0.5f);
}

bool whole_number(float v) { return std::abs(v - std::round(v)) <= .001f; }

const char* name_of(SpriteKind kind) {
    switch (kind) {
        case SpriteKind::Dialogue: return "dialogue";
        case SpriteKind::Glyph: return "glyph";
        case SpriteKind::Face: return "face";
        case SpriteKind::Popup: return "map-photo";
        default: return "base";
    }
}

// The first few sprites of every kind go to the log.
void report_sprite(SpriteKind kind, const SpriteRect& rect, const GxTextureDesc& tex) {
    static unsigned seen[6]{};
    if (seen[int(kind)] >= 6) return;
    ++seen[int(kind)];
    log_printf("pixel-ui %s fmt=%u %ux%u at %.2f,%.2f size %.2fx%.2f src %.2fx%.2f\n", name_of(kind),
               unsigned(tex.format), tex.width, tex.height, rect.origin[0], rect.origin[1], rect.span[0], rect.span[1],
               rect.texels[0], rect.texels[1]);
}

void report_aligned(const SpriteRect& rect, const GxTextureDesc& tex) {
    static unsigned reports = 0;
    if (reports >= 12 || rect.texels[0] < 6 || rect.origin[0] < 0) return;
    ++reports;
    log_printf("area-ui glyph fmt=%u atlas=%ux%u src=%.2fx%.2f guest=%.2fx%.2f\n", unsigned(tex.format), tex.width,
               tex.height, rect.texels[0], rect.texels[1], rect.span[0], rect.span[1]);
}

}  // namespace

// Recognise a 4:3 picture that fills the screen (a dialogue backdrop) by its
// edges: bits 0 and 1 for its left and right side at the top, 2 and 3 for the
// same at the dialogue box or the bottom. Its tiles can be separate draws.
void Renderer::note_picture_edges(const DrawCall& d) {
    const size_t n = d.input_vertices();
    if (!d.flat() || scene_.mapDraws || !d.traits.usedMaps || d.traits.stages > 2 || scene_.pictureEdges == 15 ||
        n < 4 || n > 64)
        return;
    const float* viewport = d.st.viewport;
    const float left = wide_ ? kNarrowLeft : 0.f, right = wide_ ? kNarrowRight : kGuestWidth;
    for (const GxVertex& v : d.ev.verts) {
        if (!(v.pos[3] > 0.00001f)) continue;
        const float x = viewport[0] + (0.5f + 0.5f * v.pos[0] / v.pos[3]) * viewport[2];
        const unsigned side = near(x, left, 2) ? 1u : near(x, right, 2) ? 2u : 0u;
        if (!side) continue;
        const float y = viewport[1] + (0.5f - 0.5f * v.pos[1] / v.pos[3]) * viewport[3];
        if (y < 4) scene_.pictureEdges |= side;  // some maps are taller than the screen and scroll
        if (near(y, 297, 6)) scene_.dialogueBox = true;
        if (near(y, 297, 6) || y > kGuestHeight - 4) scene_.pictureEdges |= side << 2;
    }
}

// The battle screen's display: note its opacity for the forecast.
void Renderer::watch_battle_hud(const DrawCall& d, const GxTextureDesc* tex) {
    if (d.st.perspective) return;
    const GxVertex* v = d.ev.verts.data();
    const float* color = v->col[0];
    GuestBox box;
    // The gauges have a texture of their own, drawn before anything that
    // belongs to them. The HP bars are its pieces at the top of the picture.
    if (tex && is_texture(*tex, kGxRgb5a3, 600, 224)) {
        scene_.battleHud = true;
        if (guest_box(v, d.st, 4, box) && box.top < 60.f) {
            scene_.hudAlpha = std::max(scene_.hudAlpha, color[3]);
            hudTop_ = 17.f;  // the frame; its fill and digits sit lower
            // In 4:3 there is no room between the bars: the forecast goes to the bottom.
            hudBelow_ = !wide_;
        }
    }
    // In 4:3 the bars of a fight on the map stay where they are, see note_window().
    if (!wide_ && scene_.mapDraws >= 32 && tex && is_texture(*tex, kGxCmpr, 272, 80) && guest_box(v, d.st, 4, box) &&
        (near(box.left, 32, 6) || near(box.left, 307, 6))) {
        scene_.fightAlpha = std::max(scene_.fightAlpha, color[3]);
        // Below the bars, or at the top when they are low: the units stand right above them.
        hudTop_ = box.bottom < kGuestHeight - 76.f ? box.bottom : 0.f;
        hudBelow_ = false;
    }
    // Down there it makes room for what somebody says.
    if (!wide_ && tex && is_texture(*tex, kGxCmpr, 496, 152)) scene_.talkAlpha = std::max(scene_.talkAlpha, color[3]);
    // The experience bar takes the forecast's place when the fight is over.
    if (tex && is_texture(*tex, kGxCmpr, 304, 96)) scene_.expAlpha = std::max(scene_.expAlpha, color[3]);
    // The scene fades in and out under a black picture drawn over the bars.
    const size_t n = d.input_vertices();
    const bool black = color[0] + color[1] + color[2] < 0.02f && color[3] > 0.f;
    if (scene_.hudAlpha > 0.f && !d.traits.usedMaps && n <= 6 && black && guest_box(v, d.st, int(n), box) &&
        box.left <= 4.f && box.right >= 600.f && box.top <= 4.f && box.bottom >= 440.f)
        scene_.hudFade = 1.f - (1.f - scene_.hudFade) * (1.f - std::min(color[3], 1.f));
}

// The window with help, wherever it is. Its frame begins with the lower right corner.
void Renderer::watch_help(const DrawCall& d, const GxTextureDesc* tex) {
    if (!tex || d.st.perspective || tex->height != 32 || tex->format != kGxCmpr ||
        (tex->width != 32 && tex->width != 64))
        return;
    GuestBox box;
    if (!guest_box(d.ev.verts.data(), d.st, 4, box)) return;
    GuestBox& help = scene_.help;
    if (help.width() <= 0) {
        if (tex->width == 32 && near(box.width(), wide_ ? 24 : 32, 1) && near(box.height(), 32, 1)) help = box;
        return;
    }
    if (box.left > help.right + 1.f || box.right < help.left - 1.f || box.top > help.bottom + 1.f ||
        box.bottom < help.top - 1.f)
        return;
    help = {std::min(help.left, box.left), std::max(help.right, box.right), std::min(help.top, box.top),
            std::max(help.bottom, box.bottom)};
}

// The row with the buttons and what they do. The game leaves hardly any room between them, and
// its icons differ in width while ours do not: space them evenly. The row is not drawn from left
// to right, so the places come from the frame before. Until a new row is known it stays as it is.
void Renderer::place_caption(const DrawCall& d, SpriteBatch& batch) {
    SpriteCell& cell = batch.cell;
    const GuestBox& box = cell.box;
    if (box.top < 402.f || box.bottom > 440.f) return;
    if (d.buttonStrip) {
        // L, R and Z come in two halves.
        const float cell_width = wide_ ? 18.f : 24.f;
        if (scene_.captionCount) {
            Caption& last = scene_.captions[scene_.captionCount - 1];
            if (last.end == last.icon && near(box.middle(), last.first + cell_width, 1)) {
                last.icon = last.end = last.first + .5f * cell_width;
                cell.shift += last.iconShift;
                return;
            }
        }
        if (scene_.captionCount >= kMaxCaptions) return;
        Caption& caption = scene_.captions[scene_.captionCount++];
        caption.first = caption.icon = caption.end = box.middle();
        for (uint32_t i = 0; i < captionCount_; ++i)
            if (near(captions_[i].first, caption.first, .5f)) {
                caption.iconShift = captions_[i].iconShift;
                caption.textShift = captions_[i].textShift;
            }
        cell.shift += caption.iconShift;
        return;
    }
    if (!scene_.captionCount || !batch.hints.font || batch.filler) return;
    Caption& caption = scene_.captions[scene_.captionCount - 1];
    const float reach = caption.end + (wide_ ? 42.f : 56.f);  // L, R and Z are two icons wide
    if (box.left < caption.icon || box.left > reach || box.width() > 40.f) return;
    if (caption.end == caption.icon) caption.text = box.left;
    caption.text = std::min(caption.text, box.left);
    caption.end = std::max(caption.end, box.right);
    cell.shift += caption.textShift;
}

// The frame is complete: where its captions go in the next one.
void Renderer::space_captions() {
    captionCount_ = scene_.captionCount;
    std::copy_n(scene_.captions, captionCount_, captions_);
    std::sort(captions_, captions_ + captionCount_, [](const Caption& a, const Caption& b) { return a.icon < b.icon; });
    if (!captionCount_) return;
    const float scale = wide_ ? kNarrowWidth / kGuestWidth : 1.f;
    const float half = 11.f * scale, beside = 5.f * scale;
    float wide = 0;
    for (uint32_t i = 0; i < captionCount_; ++i) {
        const Caption& c = captions_[i];
        if (c.end <= c.icon) {  // an icon without a name: not such a row
            captionCount_ = 0;
            return;
        }
        wide += 2 * half + beside + (c.end - c.text);
    }
    const float left = captions_[0].icon - half, right = captions_[captionCount_ - 1].end;
    float apart = 18.f * scale;
    if (captionCount_ > 1) apart = std::clamp((570.f - wide) / float(captionCount_ - 1), 4.f * scale, apart);
    float x = .5f * (left + right - wide - apart * float(captionCount_ - 1));
    for (uint32_t i = 0; i < captionCount_; ++i) {
        Caption& c = captions_[i];
        c.iconShift = x + half - c.icon;
        c.textShift = x + 2 * half + beside - c.text;
        // "Y / B Close": the stroke belongs to both.
        const bool stroke = c.end - c.text < 9.f * scale;
        x += 2 * half + beside + (c.end - c.text) + (stroke ? std::min(beside, apart) : apart);
    }
}

void Renderer::describe_batch(const DrawCall& d, SpriteBatch& batch) {
    const GxRenderState& st = d.st;
    const uint32_t maps = d.traits.usedMaps, stages = d.traits.stages;
    const bool oneMap = maps && !(maps & (maps - 1)) && d.traits.nuv == 1 && stages <= 2;
    const unsigned map = oneMap ? __builtin_ctz(maps) : 0;
    if (oneMap && d.ev.efb_tex[map] < 0) batch.tex = &st.textures[map];
    const GxTextureDesc* tex = batch.tex;
    watch_battle_hud(d, tex);
    watch_help(d, tex);

    const bool simple2d = stages <= 2 && !st.perspective && (!maps || tex);
    // The convoy's tabs come before the shade that everything else of the preparations is drawn on.
    const bool tabs = tex && st.z_mode == 0x17 && (is_texture(*tex, kGxC8, 768, 216) || is_texture(*tex, kGxCmpr, 192, 32));
    batch.base = wide_ && !scene_.wideBackdrop && (scene_.base || baseShown_ || (prepareShown_ && (scene_.shade || tabs))) && d.flat() && st.viewport[2] > 1;
    batch.battle = wide_ && scene_.battleHud && simple2d;
    // A talk over a 3D scene (map or battle), not over a 4:3 backdrop.
    batch.talk = wide_ && !batch.base && scene_.mapDraws >= 32 && simple2d && st.viewport[2] > 1;
    batch.talkPanel = batch.talk && (!maps || is_texture(*tex, kGxCmpr, 496, 152));
    batch.windows = batch.talk && !scene_.battleHud && (scene_.windowCount || tex);
    if (!tex || st.perspective) return;

    const uint32_t w = tex->width, h = tex->height;
    const uint8_t format = tex->format;
    // The tiles between the borders of a window. The borders fade out where the tiles
    // begin; when that is inside a pixel, neither filled it and a thin line showed.
    batch.filler = format == kGxRgb5a3 && w == 8 && h == 24;
    const bool only2d = !scene_.mapDraws && !scene_.multiStageDraws;
    const bool scene3d = scene_.mapDraws && scene_.multiStageDraws;
    batch.place = wide_ && only2d && !batch.base && format == kGxCmpr && w > 608 && h == 448;
    batch.placeName = wide_ && scene_.placePicture && only2d && simple2d;
    const bool photoFormat =
        format == kGxC4 || format == kGxC8 || format == kGxC14 || format == kGxRgba8 || format == kGxRgb5a3;
    batch.hints.wide = wide_;
    batch.hints.unitScreen = only2d && (scene_.outline || statsShown_);
    batch.hints.font = format <= kGxIa8 && within(w, 32, 512) && within(h, 32, 512);
    batch.hints.popup = scene3d && photoFormat && within(w, 60, 512) && within(h, 56, 512);
    // Portraits of a talk and the tiles that animate them.
    batch.hints.dialogue = format == kGxC8 && ((w == 192 && h == 128) || (within(w, 8, 48) && within(h, 8, 40)));
    batch.sharpen = batch.hints.any();
    // The sampler applies to the whole draw, so every quad has to qualify.
    const size_t n = d.input_vertices();
    if (batch.sharpen && d.ev.prim == GxPrim::Quads && n > 4) {
        for (size_t i = 0; i + 3 < n && batch.sharpen; i += 4)
            batch.sharpen = batch.rect.classify(&d.ev.verts[i], 4, st, *tex, batch.hints) != SpriteKind::Other;
    }
    batch.allKnown = batch.sharpen;
}

// One draw can carry a whole line of dialogue. Group glyph-size quads into
// runs on one baseline; a run across the middle of the screen is text, not a
// part of the display at a side, and stays where it is.
void Renderer::find_centred_runs(const DrawCall& d, SpriteBatch& batch) const {
    const size_t quads = d.input_vertices() / 4;
    batch.hasRuns = batch.battle && d.ev.prim == GxPrim::Quads && quads >= 2 && quads <= SpriteBatch::kMaxRunQuads &&
                    d.st.viewport[2] > 1;
    if (!batch.hasRuns) return;
    GuestBox boxes[SpriteBatch::kMaxRunQuads];
    uint16_t order[SpriteBatch::kMaxRunQuads];  // glyphs by line, then from left to right
    size_t count = 0;
    for (size_t quad = 0; quad < quads; ++quad) {
        batch.inCentredRun[quad] = false;
        GuestBox& box = boxes[quad];
        if (guest_box(&d.ev.verts[quad * 4], d.st, 4, box) && box.width() <= 40.f && box.height() <= 40.f)
            order[count++] = (uint16_t)quad;
    }
    std::sort(order, order + count, [&](uint16_t a, uint16_t b) {
        const float lineA = std::floor(boxes[a].top * 0.25f), lineB = std::floor(boxes[b].top * 0.25f);
        return lineA != lineB ? lineA < lineB : boxes[a].left < boxes[b].left;
    });
    for (size_t first = 0, end; first < count; first = end) {
        const float left = boxes[order[first]].left;
        float right = boxes[order[first]].right;
        for (end = first + 1; end < count; ++end) {
            const GuestBox& box = boxes[order[end]];
            const GuestBox& previous = boxes[order[end - 1]];
            const bool sameLine =
                std::abs(box.top - previous.top) <= 3.f && std::abs(box.bottom - previous.bottom) <= 3.f;
            if (!sameLine || box.left - right > 16.f) break;
            right = std::max(right, box.right);
        }
        if (end - first >= 2 && left < kGuestCentre && right > kGuestCentre)
            for (size_t i = first; i < end; ++i) batch.inCentredRun[order[i]] = true;
    }
}

// Battle display. Mid-size panels that stay in the middle (the dialogue box)
// keep the small cells inside them. Full-screen layers (fades, backdrops) are
// not panels.
void Renderer::place_battle_quad(SpriteCell& cell, bool inCentredRun) {
    const GuestBox& box = cell.box;
    if (cell.shift == 0) {
        uint32_t& count = panelCount_[panelFrame_];
        if (box.width() > 208.f && box.width() < 533.f && within(box.height(), 24, 200) && count < kMaxPanels)
            panels_[panelFrame_][count++] = box;
        return;
    }
    if (inCentredRun) {
        cell.shift = 0;
        ++stats_.keptInRun;
        return;
    }
    if (box.width() > 40.f || box.height() > 40.f) return;
    for (uint32_t frame = 0; frame < 2; ++frame)
        for (uint32_t i = 0; i < panelCount_[frame]; ++i) {
            const GuestBox& panel = panels_[frame][i];
            if (box.left >= panel.left - 1.f && box.right <= panel.right + 1.f && box.top >= panel.top - 1.f &&
                box.bottom <= panel.bottom + 1.f) {
                cell.shift = 0;
                ++stats_.keptInPanel;
                return;
            }
        }
}

// Talks on the map. The box at the top starts at the left, the one at the
// bottom ends at the right. The background (drawn first) and the pieces of its
// frame have fixed places; everything drawn inside one this frame (portrait,
// name, text, arrow) moves with it.
void Renderer::place_talk_quad(SpriteCell& cell, const GxVertex* v, const GxTextureDesc* tex, bool panelCandidate) {
    const GuestBox& box = cell.box;
    // The big box with the large portraits: the only part of the display that is stretched.
    // Its background comes in two halves; the ornaments at the sides keep their shape.
    if (tex && panelCandidate && near(box.top, 296, 1.5f)) {
        if (near(box.bottom, kGuestHeight, 1.5f)) cell.fill = SpriteCell::Fill::Width;
        else if (near(box.bottom, 436, 1.5f)) cell.fill = SpriteCell::Fill::Apart;
        if (cell.fill != SpriteCell::Fill::None) return;
    }
    const auto either = [](float x, float background, float frame) {
        return near(x, background, 1.5f) || near(x, frame, 1.5f);
    };
    // Invisible boxes are drawn before a talk fades in: ignore them.
    if (panelCandidate && box.width() >= 30.f && v->col[0][3] > 0.004f) {
        if (either(box.top, 20, 22) && either(box.bottom, 138, 134) && either(box.left, 94.0f, 95.6f)) {
            scene_.talkLeft = true;
            scene_.talkLeftEnd = std::max(scene_.talkLeftEnd, box.right);
        } else if (either(box.top, 316, 318) && either(box.bottom, 434, 430) && either(box.right, 514, 511)) {
            scene_.talkRightStart = scene_.talkRight ? std::min(scene_.talkRightStart, box.left) : box.left;
            scene_.talkRight = true;
        }
    }
    // Text that scrolls out of the box is cut off by its scissor; it moves too.
    if (scene_.talkLeft && box.left >= 67.f && box.right <= scene_.talkLeftEnd + 30.f && box.top >= -40.f &&
        box.bottom <= 165.f) {
        cell.shift = kMoveLeft;
        ++talkQuads_;
    } else if (scene_.talkRight && box.left >= scene_.talkRightStart - 30.f && box.right <= 551.f && box.top >= 285.f &&
               box.bottom <= 488.f) {
        cell.shift = kMoveRight;
        ++talkQuads_;
    }
}

// The box with Equip/Trade/Drop sits further in than the command list. Line
// its right edge up with the weapon stats below it, unless it is tall enough
// to reach the weapon triangle there.
float Renderer::item_box_shift(const GuestBox& box, float shift) const {
    if (!near(box.middle(), 409, 5) || box.width() >= 95.f) return shift;
    // It is drawn before both: they were there in the frame before.
    bool besideList = itemsShown_;
    float limit = itemsShown_ ? triangleTop_ + 12.f : kGuestHeight;
    for (uint32_t i = 0; i < scene_.windowCount; ++i) {
        const SideWindow& window = scene_.windows[i];
        if (window.kind == WindowKind::List && window.shift < 0.f) besideList = true;
        if (window.kind == WindowKind::Triangle) limit = window.area.top + 12.f;
    }
    // It opens by growing from the middle: judge the full size.
    constexpr float kFullWidth = 84.f;
    const float fullHeight = box.height() * kFullWidth / std::max(box.width(), 1.f);
    const float bottom = 0.5f * (box.top + box.bottom) + 0.5f * fullHeight + 8.f;
    return besideList && bottom <= limit ? shift + 60.f : shift;
}

// Map windows move to the side of the screen they are on. A window draws its
// background before its contents: recognise that by its texture and note the
// area whose contents move along.
void Renderer::note_window(const GuestBox& box, const GxVertex* v, const GxTextureDesc& tex) {
    if (scene_.windowCount >= kMaxWindows) return;
    const float middle = box.middle();
    const float shift = near(middle, kGuestCentre, 40) ? 0.f : middle < kGuestCentre ? kMoveLeft : kMoveRight;
    const auto is = [&](GxFormat format, uint32_t w, uint32_t h) { return is_texture(tex, format, w, h); };
    struct Margin {
        float left, right, top, bottom;
    };
    const auto add = [&](WindowKind kind, const Margin& m, float by) {
        const GuestBox area{box.left - m.left, box.right + m.right, box.top - m.top, box.bottom + m.bottom};
        scene_.windows[scene_.windowCount++] = SideWindow{area, kind, box.left, by};
    };
    // HP bars of a fight on the map. The shade behind each name comes first,
    // then the frame; digits, fill and name follow. The game puts them below or above
    // the units, wherever those are. Below, they go on to the bottom edge.
    const auto bar_at = [&](float left, float right) { return near(box.left, left, 4) || near(box.left, right, 4); };
    const auto add_bar = [&](float side, float frameTop) {
        add(WindowKind::FightBar, {side, side, 2, 2}, shift);
        return scene_.windows[scene_.windowCount - 1].drop = frameTop > kFightBarsAbove ? kFightBarTop - frameTop : 0.f;
    };
    if (is(kGxIa4, 176, 24)) {
        if (bar_at(134.5f, 340.7f)) add_bar(12, box.top + 12.f);
    } else if (is(kGxCmpr, 272, 80)) {
        if (!bar_at(100, 306.2f)) return;
        const float drop = add_bar(2, box.top);
        scene_.fightAlpha = std::max(scene_.fightAlpha, v->col[0][3]);
        hudTop_ = box.top + drop;
        hudBelow_ = false;
    } else if (is(kGxRgba8, 184, 32)) {  // command name: already at the side
        add(WindowKind::Plain, {2, 2, 2, 2}, 0);
    } else if (is(kGxCmpr, 112, 8)) {  // menu or item list
        const WindowKind kind = box.left >= 0.f ? WindowKind::List : WindowKind::Plain;
        add(kind, {9, 9, 14, 14}, item_box_shift(box, shift));
    } else if (is(kGxCmpr, 264, 32) || is(kGxCmpr, 224, 32)) {
        // Name bar above an item list or a unit (Rescue). There, an arrow is between it and the unit above.
        const float above = tex.width == 224 ? 26.f : 4.f;
        for (uint32_t i = scene_.windowCount; i-- > 0;) {
            const SideWindow& list = scene_.windows[i];
            if (list.kind != WindowKind::List || !near(list.area.middle(), middle, 8)) continue;
            add(WindowKind::Plain, {2, 2, above, 4}, list.shift);
            break;
        }
    } else if (is(kGxCmpr, 264, 96)) {  // unit panel, portrait above it
        add(WindowKind::Plain, {8, 20, 40, 6}, shift);
    } else if (is(kGxCmpr, 272, 128)) {  // weapon stats
        add(WindowKind::Plain, {4, 4, 4, 4}, shift);
    } else if (is(kGxCmpr, 56, 56)) {  // weapon triangle
        add(WindowKind::Triangle, {12, 12, 12, 12}, shift);
    } else if (is(kGxCmpr, 168, 272)) {  // battle forecast
        // The "x2" circles around the damage, partly outside.
        add(WindowKind::Plain, {30, 30, 4, 4}, shift);
    } else if (is(kGxCmpr, 32, 40)) {
        // Place name: the right end comes first, then the rest leftwards.
        // It is at the bottom or, when the talk box there needs the room, at the top.
        // On the right its edge lines up with that of the talk box. On the left it
        // starts further out over the picture of a place than over a 3D scene.
        const bool end = (box.top > 300.f || near(box.top, 52, 16)) && near(box.width(), 19.5f, 1.5f) && near(box.height(), 40, 2);
        const bool known = scene_.windowCount && scene_.windows[scene_.windowCount - 1].kind == WindowKind::PlaceName;
        if (end && !known)
            add(WindowKind::PlaceName, {230, 2, 3, 3},
                box.right > kGuestCentre ? std::round(576.f - box.right) : scene_.placePicture ? -24.f : kMoveLeft);
    }
}

void Renderer::place_window_quad(SpriteCell& cell, const GxVertex* v, const GxTextureDesc* tex) {
    const GuestBox& box = cell.box;
    if (tex) note_window(box, v, *tex);
    // Damage numbers and other effects may fly over the HP bars without being part of them.
    const bool barPiece = !tex || tex->format == kGxIa4 || (tex->format == kGxI4 && tex->width == 256) ||
                          is_texture(*tex, kGxCmpr, 272, 80) || is_texture(*tex, kGxCmpr, 200, 32) ||
                          is_texture(*tex, kGxCmpr, 208, 16);
    const bool hand = tex && is_texture(*tex, kGxCmpr, 40, 40);
    // Help comes last and may cover any window. It begins with the lower right corner of its
    // frame and stays, as a whole, next to the hand.
    if (!scene_.message && tex && is_texture(*tex, kGxCmpr, 32, 32) && near(box.width(), 24, 1) &&
        near(box.height(), 32, 1)) {
        scene_.message = true;
        scene_.messageRight = box.right + 2.f;
        scene_.messageBottom = box.bottom + 2.f;
    }
    if (scene_.message && box.right <= scene_.messageRight && box.bottom <= scene_.messageBottom) {
        cell.shift = scene_.handShift;
        return;
    }
    // Of two hands, the one further right is in the newer window.
    const auto point = [&](float shift) {
        if (scene_.handShown && box.left < scene_.handLeft) return;
        scene_.handShown = true;
        scene_.handLeft = box.left;
        scene_.handShift = shift;
    };
    // The hand moves to and fro and hangs over other windows: it belongs to what its finger is on.
    const float fingerX = box.right - 3.f, fingerY = box.top + box.height() * .4f;
    for (uint32_t i = scene_.windowCount; hand && i-- > 0;) {
        const SideWindow& window = scene_.windows[i];
        const GuestBox& area = window.area;
        if (window.kind == WindowKind::FightBar || fingerX < area.left || fingerX > area.right || fingerY < area.top ||
            fingerY > area.bottom)
            continue;
        cell.shift = window.shift;
        point(window.shift);
        return;
    }
    for (uint32_t i = scene_.windowCount; i-- > 0;) {
        const SideWindow& window = scene_.windows[i];
        const GuestBox& area = window.area;
        if (window.kind == WindowKind::FightBar && !barPiece) continue;
        const bool inside =
            box.left >= area.left && box.right <= area.right && box.top >= area.top && box.bottom <= area.bottom;
        // The pointing hand hangs over the left edge of its list.
        const bool pointing = hand && window.kind == WindowKind::List && box.right > window.left - 12.f &&
                              box.left < window.left + 12.f && box.top >= area.top - 20.f &&
                              box.bottom <= area.bottom + 24.f;
        if (inside || pointing) {
            cell.shift = window.shift;
            if (hand) point(window.shift);
            if (window.kind == WindowKind::FightBar) cell.drop = window.drop;
            return;
        }
    }
    // Any other box over the windows (a question, say) stays, and so does its text.
    if (scene_.windowCount && scene_.windowCount < kMaxWindows && box.width() >= 90.f && box.width() < 560.f &&
        box.height() >= 60.f && v->col[0][3] > 0.004f)
        scene_.windows[scene_.windowCount++] = SideWindow{box, WindowKind::Plain, box.left, 0.f};
}

// Decide how a sprite is filtered, and move its edges if that needs it.
void Renderer::sharpen_quad(DrawCall& d, SpriteBatch& batch, const GxVertex* v, int count) {
    const GxTextureDesc& tex = *batch.tex;
    SpriteRect& rect = batch.rect;
    const SpriteKind kind = rect.classify(v, count, d.st, tex, batch.hints);
    batch.align = false;
    if (kind == SpriteKind::Other) {
        batch.allKnown = false;
        // The moving parts of a large portrait, see below. Behind a list it is
        // translucent and nothing may be drawn twice. Moved down a little together,
        // neither the parts nor the base have an edge on a pixel centre.
        const bool solid = v->col[0][3] >= 1.f;
        if (count == 4 && rect.measured && rect.small_tile(tex, batch.hints.wide)) {
            batch.grow = solid;
            batch.lower = !solid;
            ++grownTiles_;
        } else if (count == 4 && !solid && tex.format == kGxC8 && tex.height >= 200 && tex.width < 700) {
            batch.lower = true;
        }
        return;
    }
    batch.anyKnown = true;
    const bool glyph = kind == SpriteKind::Glyph, photo = kind == SpriteKind::Popup;
    const bool whole = rect.whole(tex, .001f);
    d.text |= glyph;
    batch.photo |= photo;
    batch.align = glyph || (photo && !whole);
    if (glyph || photo) {
        // Average the texels only when the source rectangle ends between texels.
        for (int axis = 0; axis < 2; ++axis) {
            const float size = axis ? tex.height * tex.uv_t : tex.width * tex.uv_s;
            if (!whole_number(rect.uvStart[axis] * size / v->uv[0][2]) || !whole_number(rect.texels[axis]))
                batch.wholeTexels = false;
        }
    } else {
        // The base of a portrait and the tiles over it need the same filter, or
        // the pixels behind the moving tiles show.
        d.portrait = true;
        // Portraits must fill their texture, or neighbouring tiles would bleed in.
        if (tex.format != kGxC8 || !whole) batch.wholeTexels = false;
    }
    if (kind == SpriteKind::Face) ++batch.faceTiles;
    // Eye and mouth tiles fill holes in the base portrait, which is drawn after
    // them. With an edge within the rasteriser's precision of a pixel centre,
    // neither covered a 1 px column. Grown by 1/16 px, the opaque base hides the rest.
    const bool base = tex.width == 192 && tex.height == 128;
    batch.grow = (kind == SpriteKind::Dialogue || kind == SpriteKind::Face) && count == 4 && !base;
    if (batch.grow) ++grownTiles_;
    report_sprite(kind, rect, tex);
    if (batch.align) {
        rect.align_pixels(grid(), batch.cell.shift, d.st, v->pos[3]);
        report_aligned(rect, tex);
    }
    batch.cell.clampUv = false;
}

void Renderer::prepare_quad(DrawCall& d, SpriteBatch& batch, size_t first, int count) {
    const GxVertex* v = &d.ev.verts[first];
    SpriteCell& cell = batch.cell;
    cell.fit(v, d.st, batch.tex, batch.battle, count);
    if (batch.battle && cell.hasBox) place_battle_quad(cell, batch.hasRuns && batch.inCentredRun[first / 4]);
    if (batch.talk && (cell.hasBox || guest_box(v, d.st, count, cell.box))) {
        place_talk_quad(cell, v, batch.tex, batch.talkPanel);
        if (batch.windows && cell.shift == 0 && cell.fill == SpriteCell::Fill::None) place_window_quad(cell, v, batch.tex);
    }
    if (batch.base && count != 6 && guest_box(v, d.st, count, cell.box)) place_base_quad(d, batch, v);
    // The picture of a place in a cutscene. It is wider than the 4:3 screen and slides past it: enlarge it to 16:9.
    if (batch.place && count == 4 && guest_box(v, d.st, count, cell.box) && cell.box.left < kNarrowLeft + 2.f &&
        cell.box.right > kNarrowRight - 2.f && cell.box.width() > kNarrowWidth + 8.f && cell.box.top < 1.f &&
        cell.box.bottom > kGuestHeight - 1.f) {
        cell.fill = SpriteCell::Fill::Picture;
        scene_.placePicture = true;
    }
    if (batch.placeName && count == 4 && (scene_.windowCount || is_texture(*batch.tex, kGxCmpr, 32, 40)) &&
        guest_box(v, d.st, count, cell.box))
        place_window_quad(cell, v, batch.tex);
    if (batch.tex && count == 4 && cell.fill == SpriteCell::Fill::None && (d.buttonStrip || scene_.captionCount) &&
        guest_box(v, d.st, count, cell.box))
        place_caption(d, batch);
    batch.grow = batch.lower = false;
    if (batch.sharpen) sharpen_quad(d, batch, v, count);
    if (batch.filler) batch.align = count == 4 && batch.rect.align_filler(v, *batch.tex, grid(), cell.shift, d.st);
    if (cell.clampUv) ++scene_.clampedCells;
    if (cell.shift < 0) {
        batch.shiftLeft = (int)cell.shift;
        ++scene_.movedLeft;
    }
    if (cell.shift > 0) {
        batch.shiftRight = (int)cell.shift;
        ++scene_.movedRight;
    }
}

// Position f32x4, two colours unorm8x4, then the texture coordinate sets f32x3.
void Renderer::write_vertex(const DrawCall& d, const SpriteBatch& batch, const GxVertex& v, uint8_t* out) const {
    const SpriteCell& cell = batch.cell;
    const SpriteRect& rect = batch.rect;
    const float* viewport = d.st.viewport;
    float pos[4] = {v.pos[0], v.pos[1], v.pos[2], v.pos[3]};
    bool inner = false;  // edge of a bar in the middle of the screen
    if (batch.align)
        for (int j = 0; j < 2; ++j) pos[j] += rect.snap[j][v.pos[j] == rect.edge[j] ? 0 : 1];
    if (batch.grow) {
        const NativeGrid grid = this->grid();
        const float x = 2.f * pos[3] * (kGuestWidth / grid.w) / (16.f * viewport[2]);
        const float y = 2.f * pos[3] * (kGuestHeight / grid.h) / (16.f * viewport[3]);
        pos[0] += v.pos[0] == rect.edge[0] ? -x : x;
        pos[1] += v.pos[1] == rect.edge[1] ? y : -y;
    }
    if (batch.lower) {
        // Whole guest lines are at multiples of 1/28 (720p) or 1/56 pixel (1080p): go half of that.
        const float steps = grid().h == 720.f ? 28.f : 56.f;
        pos[1] -= pos[3] * (kGuestHeight / grid().h) / (steps * viewport[3]);
    }
    if (cell.shift != 0) pos[0] += 2.f * cell.shift * pos[3] / viewport[2];
    if (cell.fill != SpriteCell::Fill::None) {
        const float x = viewport[0] + (.5f + .5f * pos[0] / pos[3]) * viewport[2] - kGuestCentre;
        const float y = viewport[1] + (.5f - .5f * pos[1] / pos[3]) * viewport[3] - kGuestHeight * .5f;
        constexpr float kMore = kGuestWidth / kNarrowWidth - 1.f;
        const bool bar = cell.fill >= SpriteCell::Fill::BarLeft;
        if (cell.fill == SpriteCell::Fill::Apart) pos[0] += (x < 0 ? -2.f : 2.f) * kBoxApart * pos[3] / viewport[2];
        else if (!bar || std::abs(x) > kGuestCentre * .5f) pos[0] += 2.f * x * kMore * pos[3] / viewport[2];
        else inner = true;
        if (cell.fill == SpriteCell::Fill::Picture) pos[1] -= 2.f * y * kMore * pos[3] / viewport[3];
    }
    if (cell.drop != 0) pos[1] -= 2.f * cell.drop * pos[3] / viewport[3];
    std::memcpy(out, pos, 16);
    for (int k = 0; k < 4; k++) out[16 + k] = color_byte(v.col[0][k]);
    for (int k = 0; k < 4; k++) out[20 + k] = color_byte(v.col[1][k]);
    const uint32_t nuv = d.traits.nuv;
    std::memcpy(out + 24, v.uv, 12 * nuv);
    if (inner && nuv) {
        const float u = v.uv[0][0] + cell.uExtend;
        std::memcpy(out + 24, &u, 4);
    }
    if (cell.clampUv && nuv) {
        const float uv[2] = {std::clamp(v.uv[0][0], cell.uvLow[0], cell.uvHigh[0]),
                             std::clamp(v.uv[0][1], cell.uvLow[1], cell.uvHigh[1])};
        std::memcpy(out + 24, uv, 8);
    }
    if (d.buttonStrip) {
        const float uv[2] = {(v.uv[0][0] * 32 - ButtonPictures::kFirst) / (ButtonPictures::kLast - ButtonPictures::kFirst + 1),
                             v.uv[0][1] * 9 - 1};
        std::memcpy(out + 24, uv, 8);
    }
}

void Renderer::upload_sprite_vertices(Slot& s, DrawCall& d) {
    uint8_t* out = s.cpu + kVtxOff + s.vtxUsed;
    s.vtxUsed += (d.vertex_bytes() + 15) & ~15u;
    SpriteBatch batch;
    describe_batch(d, batch);
    find_centred_runs(d, batch);
    const std::vector<GxVertex>& verts = d.ev.verts;
    const auto put = [&](size_t index) {
        write_vertex(d, batch, verts[index], out);
        out += d.stride;
    };
    if (batch.base && scene_.figurePass && d.ev.prim != GxPrim::Quads) {
        batch.cell.shift = figureShift_;
        (figureShift_ < 0 ? batch.shiftLeft : batch.shiftRight) = (int)figureShift_;
        for (size_t i = 0; i < d.vertexCount; i++) put(i);
    } else if (d.ev.prim == GxPrim::Quads) {
        for (size_t quad = 0; quad + 3 < verts.size(); quad += 4) {
            if (batch.any()) prepare_quad(d, batch, quad, 4);
            for (int corner : {0, 1, 2, 0, 2, 3}) put(quad + corner);
        }
    } else {
        const bool strip = d.ev.prim == GxPrim::TriangleStrip || d.ev.prim == GxPrim::TriangleFan;
        const bool twoTriangles = d.ev.prim == GxPrim::Triangles && d.vertexCount == 6 && !d.st.perspective;
        const bool line = batch.base && d.vertexCount == 2;
        if (batch.any() && ((strip && d.vertexCount == 4) || line)) prepare_quad(d, batch, 0, int(d.vertexCount));
        else if (batch.any() && twoTriangles) prepare_quad(d, batch, 0, 6);
        for (size_t i = 0; i < d.vertexCount; i++) put(i);
    }

    d.sharp = batch.anyKnown && batch.allKnown;
    const int setting = (d.text ? menu_state().text : menu_state().ui).load();
    d.areaFilter = d.sharp && !d.portrait && batch.wholeTexels && setting == 0;
    if (batch.photo && d.areaFilter) ++stats_.photoDraws;
    if (d.sharp) scene_.faceTiles += batch.faceTiles;
    // The scissor of a window moves with it. One over the full width stays.
    const int shiftLeft = batch.shiftLeft ? batch.shiftLeft : batch.shiftRight;
    const int shiftRight = batch.shiftRight ? batch.shiftRight : batch.shiftLeft;
    if ((shiftLeft || shiftRight) && (d.left > 0 || d.right < 607)) {
        const NativeGrid grid = this->grid();
        d.pixelLeft = grid.x(std::clamp(d.left + shiftLeft, 0, 607));
        d.pixelRight = grid.x(std::clamp(d.right + 1 + shiftRight, 1, 608)) - 1;
    }
}

}  // namespace fepor_nx
