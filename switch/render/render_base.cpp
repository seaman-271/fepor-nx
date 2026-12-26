// SPDX-License-Identifier: GPL-2.0-or-later
// The base between chapters and its menus. They are 4:3: a picture of the room with
// panels over it. Here the picture is enlarged until it fills the screen (top and
// bottom are cut off) and the panels move to the side they are on. The preparations
// before a battle use the same menus, with the darkened map behind them.
#include <algorithm>
#include <cmath>

#include "draw_call.h"
#include "renderer.h"

namespace fepor_nx {

namespace {
constexpr float kFill = kGuestWidth / kNarrowWidth;  // 4:3 to 16:9
constexpr float kSide = kNarrowLeft;                 // from the edge of the 4:3 picture to the screen's
constexpr float kVisible = 0.004f;

bool spans(const GuestBox& box, float left, float right) { return near(box.left, left, 2) && near(box.right, right, 2); }
bool contains(const GuestBox& area, const GuestBox& box) {
    return box.left >= area.left && box.right <= area.right && box.top >= area.top && box.bottom <= area.bottom;
}
}  // namespace

// Called for every draw, also for those that turn out to be invisible.
void Renderer::watch_flat_quad(const DrawCall& d) {
    if (!wide_) return;
    constexpr uint32_t kDepthTested = 0x17;
    if (d.map || d.st.z_mode != kDepthTested) scene_.figurePass = false;
    if (!d.flat() || d.input_vertices() != 4 || !(d.st.viewport[2] > 1)) return;
    const GxVertex* v = d.ev.verts.data();
    const float* color = v->col[0];
    GuestBox box;
    if (!guest_box(v, d.st, 4, box)) return;
    if (!d.traits.usedMaps) {
        // The bar at the bottom with the names of the buttons.
        if (spans(box, kNarrowLeft, kNarrowRight) && near(box.top, 416, 1) && near(box.bottom, kGuestHeight, 1))
            scene_.buttonBar = true;
        // The preparations: first the map is darkened, then come the menus, then a bar in strips.
        if (scene_.mapDraws >= 32 && box.right > 630.f && box.left < 1.f) {
            if (near(box.bottom, 448, 1) && near(box.top, 0, 1) && near(color[3], .5f, .02f) && !color[0]) scene_.shade = true;
            if (near(box.bottom, 448, 1) && near(box.top, 432, 1)) scene_.mapBar = true;
        }
        if (box.left > 4.f || box.right < 600.f || box.top > 4.f || box.bottom < 440.f) return;
        // An invisible one clears the alpha channel for the figure of a unit, drawn next. Its outline is made from it.
        if (color[3] <= kVisible) scene_.figurePass = true;
        else if (color[0] + color[1] + color[2] < 0.02f)
            scene_.black = 1.f - (1.f - scene_.black) * (1.f - std::min(color[3], 1.f));
        return;
    }
    const uint32_t map = __builtin_ctz(d.traits.usedMaps);
    const GxTextureDesc& tex = d.st.textures[map];
    // The status screen and the settings have the same layout wherever they are opened.
    if (tex.width == 608 && tex.height == 512) {
        scene_.wideBackdrop = true;
        scene_.base = false;
    }
    // The room: one opaque picture over the whole 4:3 screen. Conversations have such
    // pictures too. It is a room when the bar with the buttons is there as well (see
    // note_room), and then also on the few screens without the bar.
    if (d.ev.efb_tex[map] >= 0 || !is_texture(tex, kGxCmpr, 608, 448) || color[3] < .99f || !d.ev.snap[map]) return;
    if (!spans(box, kNarrowLeft, kNarrowRight) || box.top > 1.f || box.bottom < 447.f) return;
    scene_.picture = d.ev.snap[map]->uid;
    if (scene_.picture == room_ && !scene_.wideBackdrop) scene_.base = true;
}

// The game frame is complete.
void Renderer::note_room() {
    if (scene_.base || !scene_.picture || !scene_.buttonBar || scene_.wideBackdrop) return;
    room_ = scene_.picture;
    scene_.base = true;  // too late for this frame's layout, but not for its sides
}

const Renderer::SideWindow* Renderer::base_window(const DrawCall& d, const GuestBox& box, bool hand,
                                                  bool before) const {
    // Panels overlap. What lies completely inside belongs to the smallest one; the margins,
    // where frames and arrows are, come second, and there the last one. A few parts are drawn
    // before their panel, some even before the room, nearer to the viewer: use the frame before.
    // A hand belongs to what its finger points at.
    const float finger = box.top + box.height() * .4f;
    const GuestBox inside = hand ? GuestBox{box.right - 3.f, box.right - 2.f, finger, finger + 1.f} : box;
    const SideWindow *smallest = nullptr, *margin = nullptr;
    const auto search = [&](const SideWindow* windows, uint32_t count) {
        for (uint32_t i = count; i-- > 0;) {
            const SideWindow& w = windows[i];
            // Lists cut their rows off at their sides.
            const bool cut = d.left > 0 || d.right < 607;
            if (cut && (d.left < w.area.left - 4.f || d.right > w.area.right + 4.f)) continue;
            const auto size = [](const GuestBox& b) { return b.width() * b.height(); };
            if (contains(w.panel, inside) && (!smallest || size(w.panel) < size(smallest->panel))) smallest = &w;
            // The pointing hand hangs over the left edge of its panel.
            const bool pointing = hand && box.right > w.left - 12.f && box.left < w.left + 12.f &&
                                  box.top >= w.area.top - 20.f && box.bottom <= w.area.bottom + 24.f;
            if (!margin && (pointing || contains(w.area, box))) margin = &w;
        }
    };
    search(scene_.windows, scene_.windowCount);
    if (before) search(baseWindows_, baseWindowCount_);
    return smallest ? smallest : margin;
}

void Renderer::place_base_quad(DrawCall& d, SpriteBatch& batch, const GxVertex* v) {
    SpriteCell& cell = batch.cell;
    const GuestBox& box = cell.box;
    const GxTextureDesc* tex = batch.tex;
    const auto is = [&](GxFormat format, uint32_t w, uint32_t h) { return tex && is_texture(*tex, format, w, h); };
    const auto add = [&](GuestBox area, float left, float shift, GuestBox panel = {}) {
        if (scene_.windowCount < kMaxWindows)
            scene_.windows[scene_.windowCount++] = SideWindow{area, WindowKind::Plain, left, shift, panel};
    };
    const bool full = box.top < 1.f && box.bottom > 447.f;
    if (spans(box, kNarrowLeft, kNarrowRight)) {
        if (is(kGxCmpr, 608, 448) && full) cell.fill = SpriteCell::Fill::Picture;
        else if (!d.traits.usedMaps) cell.fill = SpriteCell::Fill::Width;  // behind the buttons' names
        return;
    }
    // The bar at the top: two mirrored halves. Their pattern goes on to the middle.
    if (is(kGxCmpr, 304, 56) || is(kGxCmpr, 304, 64)) {
        const bool left = near(box.left, kNarrowLeft, 2);
        float outer = 0, inner = 0;
        for (int i = 0; i < 4; i++) {
            const float x = d.st.viewport[0] + (.5f + .5f * v[i].pos[0] / v[i].pos[3]) * d.st.viewport[2];
            (std::abs(x - kGuestCentre) < box.width() * .5f ? inner : outer) = v[i].uv[0][0];
        }
        cell.fill = left ? SpriteCell::Fill::BarLeft : SpriteCell::Fill::BarRight;
        cell.uExtend = (inner - outer) * kSide / box.width();
        cell.clampUv = false;
        d.mirrorS = true;
        // A shop: the keeper stands at the left, the goods are listed at the right.
        if (tex->height == 64) add({70, 278, 104, 417}, 70, -kSide);
        return;
    }
    // The title on it.
    if (is(kGxCmpr, 192, 88)) {
        cell.shift = -kSide;
        return;
    }
    if (is(kGxCmpr, 80, 448) && box.right < kGuestCentre) {  // the column with the commands
        add({88, 214, -1, 449}, 88, -kSide);
        cell.shift = -kSide;
        cell.drop = -32.f;  // its top is black, for a screen with a dark edge
        return;
    }
    // Lists made of narrow strips.
    if (is(kGxCmpr, 152, 16) || is(kGxCmpr, 560, 32)) {
        const bool goods = tex->width == 152;
        const float left = goods ? 275.f : 317.f;
        const bool known = std::any_of(scene_.windows, scene_.windows + scene_.windowCount,
                                       [&](const SideWindow& w) { return w.left == left && w.shift > 0; });
        if (!known && box.right > kGuestCentre) {
            if (goods) add({262, 522, 96, 334}, left, kSide);
            else add({308, 490, 98, 384}, left, kSide);
        }
        cell.shift = kSide;
        return;
    }
    // Messages and help come last. They stay next to the pointing hand.
    if ((is(kGxCmpr, 32, 32) || is(kGxCmpr, 64, 32)) && box.width() >= 23.f && box.height() >= 23.f)
        scene_.message = true;
    if (scene_.message) {
        cell.shift = scene_.handShift;
        return;
    }
    // The names of the buttons at the bottom, and the people.
    if (box.top > 407.f && box.bottom < 449.f) return;
    // Large portraits come in many widths and are often wider than the window they are in,
    // which cuts them off. They are never a window themselves.
    if (is(kGxC8, 192, 128) || (tex && tex->format == kGxC8 && tex->height >= 200 && tex->width < 700 && tex->height != 216)) {
        const float x = box.middle(), y = .5f * (box.top + box.bottom);
        const SideWindow* window = base_window(d, GuestBox{x, x + 1.f, y, y + 1.f}, false, true);
        cell.shift = window ? window->shift : x < kGuestCentre ? -kSide : kSide;
        return;
    }
    // Things of some size are panels, and what is drawn inside them moves along. The rest is content.
    const bool panel = within(box.width(), 88, 420) && box.height() >= 24.f && v->col[0][3] > kVisible &&
                       !is(kGxI4, 8, 24) && !is(kGxI4, 40, 24);
    const bool hand = is(kGxCmpr, 40, 40);
    const SideWindow* window = base_window(d, box, hand, !panel);
    if (window) cell.shift = window->shift;
    if (hand) scene_.handShift = cell.shift;
    if (!panel) return;
    // On the map behind "Begin now?": the terrain, at the edge already, and a unit's window beside the unit.
    if (is(kGxRgb5a3, 144, 48) || is(kGxCmpr, 240, 88)) {
        cell.shift = 0;
    } else if (!window) {
        const float middle = box.middle();
        cell.shift = near(middle, kGuestCentre, 36) ? 0.f : middle < kGuestCentre ? -kSide : kSide;
    }
    GuestBox area{box.left - 12.f, box.right + 12.f, box.top - 14.f, box.bottom + 14.f};
    if (is(kGxCmpr, 264, 96)) {  // unit card, portrait above it
        area = {box.left - 8.f, box.right + 20.f, box.top - 40.f, box.bottom + 6.f};
        if (box.top > 200.f) figureShift_ = cell.shift;  // the one at the top shows a face
    } else if (!tex && box.width() > 380.f) {  // the units to choose from
        figureShift_ = cell.shift;
    } else if (!tex) {  // the convoy: tabs above the list
        area.top = box.top - 32.f;
        area.left = box.left - 16.f;
        area.right = box.right + 16.f;
    } else if (is(kGxCmpr, 112, 8) && box.top < 120.f && near(box.left, 100, 3)) {
        figureShift_ = cell.shift;  // the units on the list of supports
    }
    add(area, box.left, cell.shift, box);
}

}  // namespace fepor_nx
