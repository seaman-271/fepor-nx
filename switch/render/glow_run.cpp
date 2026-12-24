// SPDX-License-Identifier: GPL-2.0-or-later
#include "glow_run.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <utility>

#include "sprite_layout.h"

namespace fepor_nx {

using fepor::rt::GxPrim;
using fepor::rt::GxRenderState;
using fepor::rt::GxTextureDesc;
using fepor::rt::TexSnap;

namespace {

// BP register 0x41: source times its alpha is added to the picture, alpha stays.
constexpr uint32_t kBlendMask = 0xff3, kAddLight = 0x421;
constexpr uint32_t kColorTexRas = 0x08f8af, kAlphaTexRas = 0x08f2f0;
// BP register 0xf3: no alpha test, or alpha above zero (or never)
constexpr uint32_t kAlways = 0x3f0000, kAboveZero = 0x440000;
constexpr size_t kMostSprites = 1500;  // in one draw
constexpr size_t kManyCorners = 40000;  // no finer pieces from here on
constexpr int kBlocks[] = {3, 4, 5, 6, 8, 11, 16, 24};  // sizes in texels
constexpr size_t kWorthTiles = 24;     // sprites from which on it pays to look at tiles

template <class T>
using Four = T __attribute__((vector_size(4 * sizeof(T))));
// The fourth is not a colour.
Four<uint16_t> times_alpha(const uint8_t (&texel)[4]) {
    const auto light = [&](int k) { return uint16_t(texel[k] * texel[3]); };
    return {light(0), light(1), light(2), 0};
}

// Narrows from..to down to the whole numbers x with low <= start + step * x <= high.
void narrow(float start, float step, float low, float high, int& from, int& to) {
    if (std::abs(step) < 1e-6f) {
        if (start < low || start > high) to = from - 1;
        return;
    }
    float a = (low - start) / step, b = (high - start) / step;
    if (a > b) std::swap(a, b);
    from = std::max(from, int(std::ceil(std::clamp(a, -100.f, 100.f))));
    to = std::min(to, int(std::floor(std::clamp(b, -100.f, 100.f))));
}

bool plain_swaps(const GxRenderState& st, const fepor::rt::GxTevStage& stage) {
    for (const uint32_t table : {stage.alpha_env & 3, (stage.alpha_env >> 2) & 3})
        for (int k = 0; k < 4; k++)
            if (st.swaps[table][k] != k) return false;
    return true;
}

// The texture times the vertex colour, added to the picture, in front of everything or by
// depth but without leaving any.
bool adds_light(const fepor::rt::Event& ev) {
    if (ev.map || !ev.state || ev.prim != GxPrim::Quads || ev.verts.size() < 4 || ev.verts.size() % 4) return false;
    const GxRenderState& st = *ev.state;
    if (!st.perspective || st.num_tev_stages != 1 || (st.blend_mode & kBlendMask) != kAddLight) return false;
    if (st.fog.on() || (st.z_mode & 0x10) || !st.color_update) return false;
    const auto& stage = st.tev[0];
    if (!stage.tex_enable || stage.chan != 0 || (stage.color_env & 0xffffff) != kColorTexRas) return false;
    if ((stage.alpha_env & 0xfffff0) != kAlphaTexRas || !plain_swaps(st, stage)) return false;
    const uint32_t test = st.alpha_compare;
    if ((test & 0x3f0000) != kAlways && (test & 0xff00ff) != kAboveZero) return false;
    const unsigned map = stage.texmap & 7;
    const GxTextureDesc& tex = st.textures[map];
    const TexSnap* picture = ev.snap[map].get();
    return picture && ev.efb_tex[map] < 0 && !picture->tiled_i8 && picture->w >= 8 && picture->h >= 8 &&
           picture->w <= 256 && picture->h <= 256 && picture->rgba.size() >= size_t(picture->w) * picture->h * 4 &&
           tex.uv_s == 1.f && tex.uv_t == 1.f;
}

bool same_state(const GxRenderState& a, const GxRenderState& b) {
    if (a.serial == b.serial) return true;
    constexpr size_t after = sizeof a.serial;
    return !std::memcmp(reinterpret_cast<const char*>(&a) + after, reinterpret_cast<const char*>(&b) + after,
                        sizeof a - after);
}

}  // namespace

// One parallelogram that faces the camera, in guest pixels.
struct GlowRun::Sprite {
    const GxVertex* v;
    float x, y, sx, sy, tx, ty;  // first corner, and the two sides from it
    float uvFrom[2], uvS[2], uvT[2];  // in texels
    float light[3];                   // what the vertices leave of a texel, per channel
    int coord;                        // set of texture coordinates
};

void GlowRun::Polygon::clip(float a, float b, float c) {
    float value[kMost];
    bool all = true;
    for (int i = 0; i < count; i++) {
        value[i] = a * at[i].s + b * at[i].t + c;
        all &= value[i] >= 0;
    }
    if (all) return;
    Point from[kMost];
    std::copy(at, at + count, from);
    const int before = std::exchange(count, 0);
    for (int i = 0; i < before && count < kMost - 1; i++) {
        const int next = i + 1 < before ? i + 1 : 0;
        if (value[i] >= 0) at[count++] = from[i];
        if ((value[i] >= 0) == (value[next] >= 0)) continue;
        const float part = value[i] / (value[i] - value[next]);
        at[count++] = {from[i].s + (from[next].s - from[i].s) * part, from[i].t + (from[next].t - from[i].t) * part};
    }
    if (count < 3) count = 0;
}

bool GlowRun::take(const Event& ev) {
    if (!adds_light(ev)) return false;
    const unsigned map = ev.state->tev[0].texmap & 7;
    if (!corners_.empty()) {
        if (corners_.size() + ev.verts.size() > kMostSprites * 4 || ev.snap[map] != out_.snap[map] ||
            !same_state(*ev.state, *out_.state))
            return false;
    } else {
        out_.kind = ev.kind;
        out_.prim = GxPrim::Triangles;
        out_.state = ev.state;
        out_.used_tex = ev.used_tex;
        for (int m = 0; m < 8; m++) out_.snap[m] = ev.snap[m], out_.efb_tex[m] = ev.efb_tex[m];
    }
    const size_t first = corners_.size();
    corners_.insert(corners_.end(), ev.verts.begin(), ev.verts.end());
    // The coordinates as write_vertex() would leave them: half a texel away from the edges.
    for (size_t i = first; i < corners_.size() && !(ev.state->tev[0].texcoord & 7); i += 4) {
        SpriteCell cell;
        cell.fit(&corners_[i], *ev.state, &ev.state->textures[map], false, 4);
        if (!cell.clampUv) continue;
        for (size_t corner = i; corner < i + 4; corner++)
            for (int k = 0; k < 2; k++) {
                float& uv = corners_[corner].uv[0][k];
                uv = std::clamp(uv, cell.uvLow[k], cell.uvHigh[k]);
            }
    }
    return true;
}

GlowRun::Glow& GlowRun::glow_of(const std::shared_ptr<const TexSnap>& picture) {
    if (glows_.size() > 32 && !glows_.count(picture->uid)) glows_.clear();
    Glow& glow = glows_[picture->uid];
    if (!glow.picture) {
        uint8_t most[4] = {};
        for (size_t i = 0; i < size_t(picture->w) * picture->h * 4; i++) most[i & 3] = std::max(most[i & 3], picture->rgba[i]);
        glow.most = times_alpha(most);
    }
    glow.picture = picture;
    return glow;
}

// The sampler mixes the colours of four texels, and their alphas. Those four are looked at together.
const GlowRun::Glow::Hull& GlowRun::hull_of(Glow& glow, const float (&from)[2], const float (&to)[2], int least) {
    uint64_t key = uint64_t(std::countr_zero(unsigned(least)));
    for (const float f : {from[0], from[1], to[0], to[1]}) key = key << 14 | (uint64_t(int(f * 16.f) + 64) & 0x3fff);
    const auto [entry, fresh] = glow.hulls.try_emplace(key);
    Glow::Hull& hull = entry->second;
    if (!fresh) return hull;
    const int w = int(glow.picture->w), h = int(glow.picture->h);
    const uint8_t* rgba = glow.picture->rgba.data();
    // Beyond the edge comes the edge again or the other side: take the stronger one.
    const auto texel = [&](int x, int y, int k) {
        const int xs[2] = {std::clamp(x, 0, w - 1), (x + w) % w}, ys[2] = {std::clamp(y, 0, h - 1), (y + h) % h};
        int most = 0;
        for (const int i : xs)
            for (const int j : ys) most = std::max<int>(most, rgba[(size_t(j) * w + i) * 4 + k]);
        return most;
    };
    constexpr float kRoom = .02f;  // for rounding
    std::fill(hull.side, hull.side + 8, 0.f);
    const int x0 = std::max(-1, int(std::floor(from[0] - .5f))), x1 = std::min(w - 1, int(std::floor(to[0] - .5f)));
    const int y0 = std::max(-1, int(std::floor(from[1] - .5f))), y1 = std::min(h - 1, int(std::floor(to[1] - .5f)));
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++) {
            int most[4];
            for (int k = 0; k < 4; k++)
                most[k] = std::max(std::max(texel(x, y, k), texel(x + 1, y, k)), std::max(texel(x, y + 1, k), texel(x + 1, y + 1, k)));
            if (std::max({most[0], most[1], most[2]}) * most[3] < least) continue;
            const float a = x + .5f - kRoom, b = x + 1.5f + kRoom, c = y + .5f - kRoom, d = y + 1.5f + kRoom;
            const float low[4] = {a, c, a + c, a - d}, high[4] = {b, d, b + d, b - c};
            for (int k = 0; k < 4; k++) {
                hull.side[2 * k] = hull.nothing ? low[k] : std::min(hull.side[2 * k], low[k]);
                hull.side[2 * k + 1] = hull.nothing ? high[k] : std::max(hull.side[2 * k + 1], high[k]);
            }
            hull.nothing = false;
        }
    return hull;
}

// First along the rows, then along the columns.
const GlowRun::Glow::Block* GlowRun::blocks_of(Glow& glow, size_t number) {
    auto& table = glow.blocks[number];
    if (!table.empty()) return table.data();
    const int w = int(glow.picture->w), h = int(glow.picture->h), size = kBlocks[number];
    struct Range {
        uint8_t least[4] = {255, 255, 255, 255}, most[4] = {};
        void add(const uint8_t* low, const uint8_t* high) {
            for (int k = 0; k < 4; k++) least[k] = std::min(least[k], low[k]), most[k] = std::max(most[k], high[k]);
        }
    };
    // At the edges the sampler may mix in the other side. A block that reaches beyond has no least.
    const auto window = [size](int at, int length, const auto& take) {
        for (int i = at; i < std::min(length, at + size); i++) take(i);
        if (at == 0) take(length - 1);
        if (at + size >= length) take(0);
        return at + size <= length;
    };
    constexpr uint8_t kNone[4] = {};
    const uint8_t* rgba = glow.picture->rgba.data();
    std::vector<Range> rows(size_t(w) * h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            Range& range = rows[size_t(y) * w + x];
            const auto add = [&](int i) { range.add(rgba + (size_t(y) * w + i) * 4, rgba + (size_t(y) * w + i) * 4); };
            if (!window(x, w, add)) range.add(kNone, kNone);
        }
    table.resize(size_t(w) * h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            Range range;
            const auto add = [&](int j) { range.add(rows[size_t(j) * w + x].least, rows[size_t(j) * w + x].most); };
            if (!window(y, h, add)) range.add(kNone, kNone);
            table[size_t(y) * w + x] = {times_alpha(range.least), times_alpha(range.most)};
        }
    return table.data();
}

// False for anything but an evenly coloured parallelogram at one depth that shows an upright part of its texture.
bool GlowRun::measure(const GxVertex* v, Sprite& sprite) const {
    const GxRenderState& st = *out_.state;
    const TexSnap& picture = *out_.snap[st.tev[0].texmap & 7];
    const float w = v[0].pos[3];
    if (!(w > 1e-3f)) return false;
    const float slack = 1e-4f * w;
    for (int i = 1; i < 4; i++) {
        if (std::abs(v[i].pos[3] - w) > slack || std::abs(v[i].pos[2] - v[0].pos[2]) > slack) return false;
        if (std::memcmp(v[i].col[0], v[0].col[0], sizeof v->col[0])) return false;
    }
    sprite.v = v;
    sprite.coord = st.tev[0].texcoord & 7;
    float x[4], y[4], uv[4][2];
    const float size[2] = {float(picture.w), float(picture.h)};
    for (int i = 0; i < 4; i++) {
        x[i] = st.viewport[0] + (.5f + .5f * v[i].pos[0] / w) * st.viewport[2];
        y[i] = st.viewport[1] + (.5f - .5f * v[i].pos[1] / w) * st.viewport[3];
        const float* c = v[i].uv[sprite.coord];
        if (!(c[2] > 1e-5f) || !(std::abs(x[i]) < 1e5f && std::abs(y[i]) < 1e5f)) return false;
        for (int k = 0; k < 2; k++) {
            uv[i][k] = c[k] / c[2] * size[k];
            if (!(uv[i][k] > -.01f && uv[i][k] < size[k] + .01f)) return false;
        }
    }
    const float extent = std::abs(x[1] - x[0]) + std::abs(x[3] - x[0]) + std::abs(y[1] - y[0]) + std::abs(y[3] - y[0]);
    if (std::abs(x[0] + x[2] - x[1] - x[3]) + std::abs(y[0] + y[2] - y[1] - y[3]) > .01f + 1e-4f * extent) return false;
    sprite.x = x[0], sprite.sx = x[1] - x[0], sprite.tx = x[3] - x[0];
    sprite.y = y[0], sprite.sy = y[1] - y[0], sprite.ty = y[3] - y[0];
    for (int k = 0; k < 2; k++) {
        sprite.uvFrom[k] = uv[0][k], sprite.uvS[k] = uv[1][k] - uv[0][k], sprite.uvT[k] = uv[3][k] - uv[0][k];
        if (std::abs(uv[0][k] + uv[2][k] - uv[1][k] - uv[3][k]) > .01f) return false;
        // Every side runs along the texture's columns or rows.
        if (std::min(std::abs(sprite.uvS[k]), std::abs(sprite.uvT[k])) > .01f) return false;
    }
    if ((std::abs(sprite.uvS[0]) > .01f) == (std::abs(sprite.uvS[1]) > .01f)) return false;
    if ((std::abs(sprite.uvT[0]) > .01f) == (std::abs(sprite.uvT[1]) > .01f)) return false;
    // A smaller version of the texture may be shown where texels are smaller than pixels.
    const float texelS = std::hypot(sprite.sx, sprite.sy) / std::max(std::abs(sprite.uvS[0]), std::abs(sprite.uvS[1]));
    const float texelT = std::hypot(sprite.tx, sprite.ty) / std::max(std::abs(sprite.uvT[0]), std::abs(sprite.uvT[1]));
    if (!(texelS > 1.1f && texelT > 1.1f)) return false;
    const float* color = v->col[0];
    for (int k = 0; k < 3; k++)
        sprite.light[k] = std::clamp(color[k], 0.f, 1.f) * std::clamp(color[3], 0.f, 1.f) / 255.f;
    return true;
}

// Looks for the tiles where a sprite still makes a difference: a colour that is not at its
// brightest yet gets at least half a step more. Then notes the light it is certain to bring
// to the tiles it covers completely. Every layer is rounded to a whole step.
void GlowRun::find_useful(const Sprite& sprite, Glow& glow) {
    constexpr float kFull = 255.5f, kVisible = .49f, kLost = .55f;
    const int w = int(glow.picture->w), h = int(glow.picture->h);
    std::fill(useful_, useful_ + kRows, Row{});
    const float left = sprite.x + std::min(sprite.sx, 0.f) + std::min(sprite.tx, 0.f);
    const float right = sprite.x + std::max(sprite.sx, 0.f) + std::max(sprite.tx, 0.f);
    const float top = sprite.y + std::min(sprite.sy, 0.f) + std::min(sprite.ty, 0.f);
    const float bottom = sprite.y + std::max(sprite.sy, 0.f) + std::max(sprite.ty, 0.f);
    if (right < 0 || bottom < 0 || left > kColumns * kTile || top > kRows * kTile) return;
    const int firstColumn = std::max(0, int(left / kTile)), lastColumn = std::min(kColumns - 1, int(right / kTile));
    const int firstRow = std::max(0, int(top / kTile)), lastRow = std::min(kRows - 1, int(bottom / kTile));

    // From guest pixels to texels. A tile covers this much of the texture around its middle.
    const float area = sprite.sx * sprite.ty - sprite.sy * sprite.tx;
    const bool flat = std::abs(area) < 1.f;
    const float each = flat ? 0.f : 1.f / area;
    const float sx = sprite.ty * each, sy = -sprite.tx * each, tx = -sprite.sy * each, ty = sprite.sx * each;
    const float ux = sprite.uvS[0] * sx + sprite.uvT[0] * tx, uy = sprite.uvS[0] * sy + sprite.uvT[0] * ty;
    const float vx = sprite.uvS[1] * sx + sprite.uvT[1] * tx, vy = sprite.uvS[1] * sy + sprite.uvT[1] * ty;
    const float reachU = (std::abs(ux) + std::abs(uy)) * (.5f * kTile + .5f) + .02f;
    const float reachV = (std::abs(vx) + std::abs(vy)) * (.5f * kTile + .5f) + .02f;
    // The sampler mixes the texels on both sides, so a stretch of n texels touches up to n + 2.
    const int size = int(std::ceil(std::min(2.f * std::max(reachU, reachV), 99.f))) + 2;
    const size_t number = size_t(std::lower_bound(std::begin(kBlocks), std::end(kBlocks), size) - kBlocks);
    const bool fine = !flat && number < std::size(kBlocks) && size <= std::min(w, h);
    const Glow::Block* blocks = fine ? blocks_of(glow, number) : nullptr;
    const float startU = sprite.uvFrom[0] - ux * sprite.x - uy * sprite.y;
    const float startV = sprite.uvFrom[1] - vx * sprite.x - vy * sprite.y;
    // The part of the texture the sprite shows
    const float endU = sprite.uvFrom[0] + sprite.uvS[0] + sprite.uvT[0];
    const float endV = sprite.uvFrom[1] + sprite.uvS[1] + sprite.uvT[1];
    const float lowU = std::min(sprite.uvFrom[0], endU), highU = std::max(sprite.uvFrom[0], endU);
    const float lowV = std::min(sprite.uvFrom[1], endV), highV = std::max(sprite.uvFrom[1], endV);
    const float insideLowU = std::max(lowU, .5f) + reachU, insideHighU = std::min(highU, w - .5f) - reachU;
    const float insideLowV = std::max(lowV, .5f) + reachV, insideHighV = std::min(highV, h - .5f) - reachV;

    const Colour scale{sprite.light[0], sprite.light[1], sprite.light[2], 0.f};
    const auto times = [&](const Glow::Light& light) { return __builtin_convertvector(light, Colour) * scale; };
    const Colour full{kFull, kFull, kFull, 0.f}, lost{kLost, kLost, kLost, 0.f}, none{};
    const Colour mostAnywhere = times(glow.most);
    for (int row = firstRow; row <= lastRow; row++) {
        Row& useful = useful_[row];
        const float y = (row + .5f) * kTile;
        const float rowU = startU + uy * y + ux * .5f * kTile, rowV = startV + vy * y + vx * .5f * kTile;
        int from = firstColumn, to = lastColumn, insideFrom = 0, insideTo = -1;
        if (fine) {
            narrow(rowU, ux * kTile, lowU - reachU, highU + reachU, from, to);
            narrow(rowV, vx * kTile, lowV - reachV, highV + reachV, from, to);
            insideFrom = from, insideTo = to;
            narrow(rowU, ux * kTile, insideLowU, insideHighU, insideFrom, insideTo);
            narrow(rowV, vx * kTile, insideLowV, insideHighV, insideFrom, insideTo);
        }
        int last = from - 1;  // useful tile
        for (int column = from; column <= to; column++) {
            Colour& light = light_[row][column];
            Colour most = mostAnywhere;
            const Colour before = light;
            if (fine) {
                const float u = rowU + ux * float(column * kTile), v = rowV + vx * float(column * kTile);
                const Glow::Block& block = blocks[size_t(std::clamp(int(v - reachV - .5f), 0, h - 1)) * w +
                                                  size_t(std::clamp(int(u - reachU - .5f), 0, w - 1))];
                most = times(block.most);
                if (column >= insideFrom && column <= insideTo) {
                    const Colour more = times(block.least) - lost;
                    light += more > none ? more : none;
                }
            }
            const auto shows = (before < full) & (most >= kVisible);
            if (!(shows[0] | shows[1] | shows[2])) continue;
            if (useful.none()) useful.left = column;
            else if (column - last - 1 > std::max(1, useful.gapEnd - useful.gap + 1)) useful.gap = last + 1, useful.gapEnd = column - 1;
            useful.right = last = column;
        }
    }
}

// Rows that go together become one piece. A few tiles too many cost less than more corners.
bool GlowRun::Row::join(const Row& other) {
    if (none() || other.none()) return none() && other.none();
    Row both{std::min(left, other.left), std::max(right, other.right), std::max(gap, other.gap),
             std::min(gapEnd, other.gapEnd)};
    if (gap > gapEnd || other.gap > other.gapEnd || both.gap > both.gapEnd) both.gap = 0, both.gapEnd = -1;
    if (both.tiles() > std::min(tiles(), other.tiles()) + 3) return false;
    *this = both;
    return true;
}

void GlowRun::put_useful(const Sprite& sprite, const Polygon& shape) {
    const auto below = [&](Polygon& part, int row) { part.clip(sprite.sy, sprite.ty, sprite.y - float(row * kTile)); };
    const auto above = [&](Polygon& part, int row) { part.clip(-sprite.sy, -sprite.ty, float(row * kTile) - sprite.y); };
    const auto after = [&](Polygon& part, int column) { part.clip(sprite.sx, sprite.tx, sprite.x - float(column * kTile)); };
    const auto before = [&](Polygon& part, int column) { part.clip(-sprite.sx, -sprite.tx, float(column * kTile) - sprite.x); };
    for (int first = 0; first < kRows;) {
        Row row = useful_[first];
        int end = first + 1;
        while (end < kRows && row.join(useful_[end])) ++end;
        if (!row.none()) {
            Polygon part = shape;
            if (first > 0) below(part, first);
            if (end < kRows) above(part, end);
            if (row.left > 0) after(part, row.left);
            if (row.right < kColumns - 1) before(part, row.right + 1);
            if (row.gap <= row.gapEnd) {
                Polygon rest = part;
                before(part, row.gap);
                after(rest, row.gapEnd + 1);
                put(sprite, rest);
            }
            put(sprite, part);
        }
        first = end;
    }
}

void GlowRun::put(const Sprite& sprite, const Polygon& shape) {
    const auto corner = [&](const Point& p) {
        const GxVertex* v = sprite.v;
        out_.verts.push_back(v[0]);
        GxVertex& to = out_.verts.back();
        for (int k = 0; k < 2; k++) {
            to.pos[k] += (v[1].pos[k] - v[0].pos[k]) * p.s + (v[3].pos[k] - v[0].pos[k]) * p.t;
            float& uv = to.uv[sprite.coord][k];
            const float q = v[0].uv[sprite.coord][2];
            uv += (v[1].uv[sprite.coord][k] / v[1].uv[sprite.coord][2] * q - v[0].uv[sprite.coord][k]) * p.s +
                  (v[3].uv[sprite.coord][k] / v[3].uv[sprite.coord][2] * q - v[0].uv[sprite.coord][k]) * p.t;
        }
    };
    for (int i = 2; i < shape.count; i++) {
        corner(shape.at[0]);
        corner(shape.at[i - 1]);
        corner(shape.at[i]);
    }
}

void GlowRun::put_quad(const GxVertex* v) {
    for (const int i : {0, 1, 2, 0, 2, 3}) out_.verts.push_back(v[i]);
}

GlowRun::Event& GlowRun::build() {
    const GxRenderState& st = *out_.state;
    const size_t count = corners_.size() / 4;
    Glow& glow = glow_of(out_.snap[st.tev[0].texmap & 7]);
    out_.verts.clear();
    report_.sprites += uint32_t(count);

    // Adding does not care about the order. The strongest first: the colours are full sooner.
    // With a depth test the nearest go first, because what hides one hides all behind it.
    order_.resize(count);
    for (uint32_t i = 0; i < count; i++) order_[i] = i;
    const bool depth = st.z_mode & 1;
    const uint32_t compare = (st.z_mode >> 1) & 7;
    const bool tiles = count >= kWorthTiles && (!depth || compare == 1 || compare == 3);
    if (tiles) {
        const auto rank = [&](uint32_t i) {
            const GxVertex& v = corners_[size_t(i) * 4];
            return depth ? v.pos[2] / v.pos[3] : -v.col[0][3];
        };
        std::stable_sort(order_.begin(), order_.end(), [&](uint32_t a, uint32_t b) { return rank(a) < rank(b); });
        std::memset(light_, 0, sizeof light_);
    }

    for (const uint32_t index : order_) {
        const GxVertex* v = &corners_[size_t(index) * 4];
        Sprite sprite;
        if (!measure(v, sprite)) {
            put_quad(v);
            continue;
        }
        // Less than half a step of light does not show.
        const float strongest = std::max({sprite.light[0], sprite.light[1], sprite.light[2]});
        if (strongest * 65025.f < .49f) {
            ++report_.dropped;
            continue;
        }
        int least = 1;
        while (float(2 * least) * strongest < .49f) least *= 2;
        float from[2], to[2];
        for (int k = 0; k < 2; k++) {
            const float end = sprite.uvFrom[k] + sprite.uvS[k] + sprite.uvT[k];
            from[k] = std::min(sprite.uvFrom[k], end), to[k] = std::max(sprite.uvFrom[k], end);
        }
        const Glow::Hull& hull = hull_of(glow, from, to, least);
        Polygon shape;
        shape.count = 4;
        shape.at[0] = {0, 0}, shape.at[1] = {1, 0}, shape.at[2] = {1, 1}, shape.at[3] = {0, 1};
        if (hull.nothing) shape.count = 0;
        constexpr float kAxes[4][2] = {{1, 0}, {0, 1}, {1, 1}, {1, -1}};
        for (int k = 0; k < 4 && shape.count; k++) {
            const float s = kAxes[k][0] * sprite.uvS[0] + kAxes[k][1] * sprite.uvS[1];
            const float t = kAxes[k][0] * sprite.uvT[0] + kAxes[k][1] * sprite.uvT[1];
            const float at = kAxes[k][0] * sprite.uvFrom[0] + kAxes[k][1] * sprite.uvFrom[1];
            shape.clip(s, t, at - hull.side[2 * k]);
            shape.clip(-s, -t, hull.side[2 * k + 1] - at);
        }
        if (!shape.count) {
            ++report_.dropped;
            continue;
        }
        if (!tiles || out_.verts.size() > kManyCorners) {
            put(sprite, shape);
            continue;
        }
        const size_t before = out_.verts.size();
        find_useful(sprite, glow);
        put_useful(sprite, shape);
        if (out_.verts.size() == before) ++report_.dropped;
    }
    corners_.clear();
    return out_;
}

}  // namespace fepor_nx
