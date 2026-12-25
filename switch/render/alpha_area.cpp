// SPDX-License-Identifier: GPL-2.0-or-later
// The game keeps marks in the alpha channel of the picture: where the characters are, for
// their outline, and where shadows fall. It fills the channel, draws the outline and darkens
// the shadows with quads over the whole screen, although nearly all of it has no mark. Here
// it is known which part can have any, and these quads only touch that part.
#include <algorithm>
#include <cmath>

#include "draw_call.h"
#include "render_dk.h"
#include "renderer.h"

namespace fepor_nx {

namespace {

// BP register 0x41
constexpr uint32_t kBlend = 0x001, kLogic = 0x002, kColor = 0x008, kAlpha = 0x010, kSubtract = 0x800;
uint32_t factor_dst(uint32_t mode) { return (mode >> 5) & 7; }
uint32_t factor_src(uint32_t mode) { return (mode >> 8) & 7; }

bool writes_alpha(const GxRenderState& st) { return st.alpha_update && (st.blend_mode & kAlpha); }
bool reads_alpha(const GxRenderState& st) {
    return (st.blend_mode & kBlend) && !(st.blend_mode & kSubtract) &&
           (factor_dst(st.blend_mode) >= 6 || factor_src(st.blend_mode) >= 6);
}

bool compare(uint32_t kind, int value, int reference) {
    switch (kind & 7) {
        case 0: return false;
        case 1: return value < reference;
        case 2: return value == reference;
        case 3: return value <= reference;
        case 4: return value > reference;
        case 5: return value != reference;
        case 6: return value >= reference;
        default: return true;
    }
}
bool alpha_passes(uint32_t test, int value) {
    const bool a = compare(test >> 16, value, int(test & 255)), b = compare(test >> 19, value, int(test >> 8 & 255));
    switch (test >> 22 & 3) {
        case 0: return a && b;
        case 1: return a || b;
        case 2: return a != b;
        default: return a == b;
    }
}

bool covers_screen(const Event& ev) {
    const GxRenderState& st = *ev.state;
    if (ev.map || st.perspective || ev.verts.size() != 4 || (ev.prim != GxPrim::Quads && ev.prim != GxPrim::TriangleStrip))
        return false;
    if (st.scissor[0] > 0 || st.scissor[1] > 0 || st.scissor[0] + st.scissor[2] < 608 || st.scissor[1] + st.scissor[3] < 448)
        return false;
    GuestBox box;
    return guest_box(ev.verts.data(), st, 4, box) && box.left < .5f && box.top < .5f && box.right > 607.5f &&
           box.bottom > 447.5f;
}

constexpr GuestBox kNothing{1e6f, -1e6f, 1e6f, -1e6f}, kEverything{-1e6f, 1e6f, -1e6f, 1e6f};
void include(GuestBox& box, const GuestBox& more) {
    box.left = std::min(box.left, more.left), box.right = std::max(box.right, more.right);
    box.top = std::min(box.top, more.top), box.bottom = std::max(box.bottom, more.bottom);
}

}  // namespace

// One alpha for the whole screen, and nothing else.
bool Renderer::fills_alpha(const Event& ev, int& value) const {
    const GxRenderState& st = *ev.state;
    if (!writes_alpha(st) || (st.blend_mode & (kBlend | kLogic | kColor | kSubtract)) || (st.z_mode & 0x11)) return false;
    const auto& stage = st.tev[0];
    if (st.num_tev_stages != 1 || (stage.alpha_env & 0xfffff0) != 0x08ffd0 || stage.chan != 0) return false;
    if (st.swaps[stage.alpha_env & 3][3] != 3 || !covers_screen(ev)) return false;
    const float alpha = ev.verts[0].col[0][3];
    for (const GxVertex& v : ev.verts)
        if (v.col[0][3] != alpha) return false;
    value = int(std::lround(std::clamp(alpha, 0.f, 1.f) * 255.f));
    return alpha_passes(st.alpha_compare, value);
}

// The outline of the characters is the difference between two samples of a copy of the marks,
// a pixel apart: there is none away from the marks.
bool Renderer::outline_area(const Event& ev, GuestBox& box) const {
    const GxRenderState& st = *ev.state;
    if (st.num_tev_stages != 2 || writes_alpha(st) || !fepor_spec::is_shadow_2stage(st) || !covers_screen(ev)) return false;
    if (ev.efb_tex[0] < 0 || ev.efb_tex[0] != ev.efb_tex[1] || alpha_passes(st.alpha_compare, 0)) return false;
    const CopyImage& copy = copyImages_[unsigned(ev.efb_tex[0]) % kCopySlots];
    if (copy.id != ev.efb_tex[0] || !copy.marksKnown) return false;
    constexpr float kFar = 4.f;
    for (const GxVertex& v : ev.verts) {
        const float x = st.viewport[0] + (.5f + .5f * v.pos[0] / v.pos[3]) * st.viewport[2];
        const float y = st.viewport[1] + (.5f - .5f * v.pos[1] / v.pos[3]) * st.viewport[3];
        for (const auto& uv : {v.uv[0], v.uv[1]}) {
            if (!(uv[2] > 1e-5f)) return false;
            if (!near(copy.guestX + uv[0] / uv[2] * copy.guestW, x, kFar) || !near(copy.guestY + uv[1] / uv[2] * copy.guestH, y, kFar))
                return false;
        }
    }
    box = copy.marks;
    if (box.left <= box.right) box = {box.left - 2 * kFar, box.right + 2 * kFar, box.top - 2 * kFar, box.bottom + 2 * kFar};
    return true;
}

// A fill waits until something looks at the alpha channel. Often that is only an outline,
// and then comes the next fill.
void Renderer::settle_marks(const Event& ev) {
    if (!marks_.waiting) return;
    int value;
    if (fills_alpha(ev, value)) {
        marks_.waiting = false;
        return;
    }
    if (!writes_alpha(*ev.state) && !reads_alpha(*ev.state)) return;
    GuestBox box;
    if (!outline_area(ev, box)) {
        settle_marks();
        return;
    }
    draw_fill(&box);
    include(marks_.box, box);
}

void Renderer::settle_marks() {
    if (!marks_.waiting) return;
    marks_.waiting = false;
    draw_fill(nullptr);
    marks_.box = kNothing;
    marks_.base = marks_.next;
}

void Renderer::draw_fill(const GuestBox* box) {
    DrawCall d(marks_.fill, traits(*marks_.fill.state));
    if (box) d.limit = *box, d.limited = true;
    if (set_topology(d) && clip_scissor(d)) emit(d);
}

// Before a draw: whether it can be limited to the part with marks. False when it has to wait.
bool Renderer::use_marks(DrawCall& d) {
    const GxRenderState& st = d.st;
    int value;
    if (fills_alpha(d.ev, value)) {
        if (!marks_.known) {
            marks_ = {.known = true, .base = value, .box = kNothing};
        } else if (value == marks_.base) {
            d.limit = std::exchange(marks_.box, kNothing);
            d.limited = true;
        } else {
            marks_.fill = d.ev;
            marks_.next = value;
            marks_.waiting = true;
            return false;
        }
        return true;
    }
    // Darker where there are marks, unchanged where alpha is 0.
    const bool darkens = (st.blend_mode & kBlend) && !(st.blend_mode & (kSubtract | kAlpha)) &&
                         factor_src(st.blend_mode) == 0 && factor_dst(st.blend_mode) == 7;
    if (darkens && !(st.z_mode & 0x10) && marks_.known && marks_.base == 0) {
        d.limit = marks_.box;
        d.limited = true;
    } else if (d.traits.shadow) {
        d.limited = outline_area(d.ev, d.limit);
    }
    return true;
}

void Renderer::add_marks(const DrawCall& d, const MeshInfo* mesh) {
    if (!marks_.known || !writes_alpha(d.st)) return;
    GuestBox box = kEverything;
    if (d.map) {
        MeshInfo small;
        if (!mesh) {
            uint16_t indices[fepor::rt::MapMesh::limit];
            small.build(d.map->bytes[0], d.map->count, indices, d.setup->u.nm[0][3] == 0.f);
            mesh = &small;
        }
        if (!mesh->bounds(d.setup->u, d.st.viewport, box)) box = kEverything;
    } else if (!d.st.perspective || !guest_box(d.ev.verts.data(), d.st, int(d.ev.verts.size()), box)) {
        box = kEverything;  // flat ones may have been moved
    }
    box.left = std::max(box.left, float(d.left)), box.right = std::min(box.right, float(d.right + 1));
    box.top = std::max(box.top, float(d.top)), box.bottom = std::min(box.bottom, float(d.bottom + 1));
    if (box.left <= box.right && box.top <= box.bottom) include(marks_.box, box);
}

// Whole pixels, with one more on every side. False when nothing is left.
bool Renderer::apply_limit(DrawCall& d) const {
    if (!d.limited) return true;
    if (d.limit.left > d.limit.right || d.limit.top > d.limit.bottom) return false;
    const auto pixel = [](float at, int size, int guest) { return std::clamp(at, 0.f, float(guest)) * float(size) / float(guest); };
    const NativeGrid grid = this->grid();
    d.pixelLeft = std::max(d.pixelLeft, int(pixel(d.limit.left, grid.w, 608)) - 1);
    d.pixelRight = std::min(d.pixelRight, int(pixel(d.limit.right, grid.w, 608)) + 1);
    d.pixelTop = std::max(d.pixelTop, int(pixel(d.limit.top, grid.h, 448)) - 1);
    d.pixelBottom = std::min(d.pixelBottom, int(pixel(d.limit.bottom, grid.h, 448)) + 1);
    return d.pixelLeft <= d.pixelRight && d.pixelTop <= d.pixelBottom;
}

}  // namespace fepor_nx
