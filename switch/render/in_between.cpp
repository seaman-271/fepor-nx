// SPDX-License-Identifier: GPL-2.0-or-later
#include "in_between.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace fepor_nx {

using fepor::rt::Event;
using fepor::rt::EventKind;
using fepor::rt::GxRenderState;
using fepor::rt::GxVertex;
using fepor::rt::MapMesh;
using fepor::rt::MapSetup;
using fepor::rt::MapUniform;

namespace {
// Something that moves further than this in one step (part of half the screen) did not move, it was put there.
constexpr float kJump = 0.35f;
// A texture that shifts further than this in one step turns to its next animation picture, or starts over.
constexpr float kCell = 0.06f;

float half(float a, float b) { return a + (b - a) * 0.5f; }
template <size_t n>
void half_all(float (&to)[n], const float (&a)[n]) {
    for (size_t i = 0; i < n; i++) to[i] = half(a[i], to[i]);
}
template <size_t rows, size_t n>
void half_all(float (&to)[rows][n], const float (&a)[rows][n]) {
    for (size_t i = 0; i < rows; i++) half_all(to[i], a[i]);
}

uint64_t mix(uint64_t h, uint64_t v) {
    h = (h ^ v) * 0x9E3779B97F4A7C15ull;
    return h ^ (h >> 29);
}

// Equal for the draws of one object in both steps. Meshes that only move keep their vertices too.
uint64_t draw_key(const Event& ev, bool vertices) {
    const GxRenderState& st = *ev.state;
    uint64_t h = mix(ev.map ? 1 : 2, uint64_t(ev.prim) << 32 | (ev.map ? ev.map->count : ev.verts.size()));
    h = mix(h, uint64_t(st.blend_mode) << 32 | st.z_mode);
    h = mix(h, uint64_t(st.num_tev_stages) << 32 | uint64_t(st.cull) << 16 | st.perspective);
    for (int m = 0; m < 8; m++)
        if (ev.used_tex & (1u << m)) h = mix(h, ev.efb_tex[m] >= 0 ? 7 : ev.snap[m] ? ev.snap[m]->uid : 0);
    if (vertices && ev.map) {
        const uint8_t* p = ev.map->bytes[0];
        for (size_t i = 0; i < size_t(ev.map->count) * 3; i++) {
            uint64_t v;
            std::memcpy(&v, p + 8 * i, 8);
            h = mix(h, v);
        }
    }
    return h;
}

int16_t s16(const uint8_t* p) { return int16_t(p[0] << 8 | p[1]); }
void put16(uint8_t* p, int v) { p[0] = uint8_t(v >> 8), p[1] = uint8_t(v); }

// Where a vertex is on the screen, -1..1. False behind the camera.
bool project(const Event& ev, uint32_t i, float (&at)[2]) {
    const MapUniform& u = ev.setup->u;
    const uint8_t* b = ev.map->bytes[i];
    const float p[4] = {s16(b) * u.nm[0][3], s16(b + 2) * u.nm[0][3], s16(b + 4) * u.nm[0][3], 1.f};
    const float (*rows)[4] = u.pm;
    if (u.nm[2][3] >= 0.f && b[9]) rows = &u.tex[0][0] + (b[9] * 6 - 3);  // as in map.vert
    float view[3];
    for (int k = 0; k < 3; k++) view[k] = rows[k][0] * p[0] + rows[k][1] * p[1] + rows[k][2] * p[2] + rows[k][3];
    const float w = -view[2];
    if (!(w > 1e-4f)) return false;
    at[0] = (u.proj[0][0] * view[0] + u.proj[0][2] * view[2]) / w;
    at[1] = (u.proj[1][1] * view[1] + u.proj[1][2] * view[2]) / w;
    return true;
}
// Far outside the picture the same turn of the camera covers more distance.
bool jumps(const float (&a)[2], const float (&b)[2]) {
    const float reach = std::max({1.f, std::abs(a[0]), std::abs(a[1]), std::abs(b[0]), std::abs(b[1])});
    return std::abs(a[0] - b[0]) > kJump * reach || std::abs(a[1] - b[1]) > kJump * reach;
}
}  // namespace

size_t InBetween::collect(std::vector<Event>& batch, size_t from) {
    size_t i = from;
    while (i < batch.size() && !ready_) {
        ready_ = batch[i].kind == EventKind::Present;
        next_.push_back(std::move(batch[i++]));
    }
    return i - from;
}

bool InBetween::blend_map(const Event& a, const Event& b, Event& out) {
    const MapSetup &from = *a.setup, &to = *b.setup;
    const auto &before = a.map->bytes, &after = b.map->bytes;
    const uint32_t count = b.map->count;
    if (from.u.nm[0][3] == 0.f || to.u.nm[0][3] == 0.f) return false;  // float positions
    float p[2], q[2];
    for (const uint32_t i : {0u, count / 2, count - 1})
        if (project(a, i, p) && project(b, i, q) && jumps(p, q)) return false;
    if (modelsUsed_ == models_.size())
        models_.push_back({std::make_shared<MapMesh>(MapMesh::limit), std::make_shared<MapSetup>()});
    MapMesh& mid = *models_[modelsUsed_].mesh;  // keeps the id 0: nobody may take it for another
    MapSetup& setup = *models_[modelsUsed_].setup;
    mid.count = count;
    std::memcpy(mid.bytes.get(), after.get(), size_t(count) * 24);
    setup.u = to.u;
    setup.id = kOwnSetups | ++setups_;
    MapUniform& u = setup.u;
    // The scale of the coordinates and the number of coordinate sets sit in the fourth column
    // of nm. Setups are reused: entries past that number hold leftovers.
    if (from.u.nm[0][3] != to.u.nm[0][3] || from.u.nm[1][3] != to.u.nm[1][3] || from.u.nm[2][3] != to.u.nm[2][3] ||
        std::memcmp(from.u.info, to.u.info, std::min<size_t>(5, size_t(to.u.nm[1][3])) * sizeof u.info[0]) || std::memcmp(from.u.flags, to.u.flags, sizeof u.flags))
        return false;
    half_all(u.pm, from.u.pm);
    half_all(u.nm, from.u.nm);
    half_all(u.proj, from.u.proj);
    half_all(u.mat, from.u.mat);
    half_all(u.amb, from.u.amb);
    half_all(u.second, from.u.second);
    if (from.u.depth[3] == to.u.depth[3]) {  // the number of lights
        half_all(u.lp, from.u.lp);
        half_all(u.lc, from.u.lc);
        if (to.u.nm[1][3] == 6.f)  // the sixth coordinate set, see MapUniform
            for (int r = 4; r < 7; r++)
                if (std::abs(from.u.lp[r][3] - to.u.lp[r][3]) >= kCell) std::memcpy(u.lp[4], to.u.lp[4], sizeof u.lp[4] * 3);
    }
    for (int i = 0; i < 5; i++) {
        float most = 0.f;
        for (int r = 0; r < 3; r++) most = std::max(most, std::abs(from.u.tex[i][r][3] - to.u.tex[i][r][3]));
        const bool bones = from.u.nm[2][3] >= 0.f && before[0][9];
        if (bones || most < kCell) half_all(u.tex[i], from.u.tex[i]);
    }
    if (std::memcmp(before.get(), after.get(), size_t(count) * 24)) {
        const bool wide = to.u.nm[2][3] < 0.f;  // 16-bit normals
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t *x = before[i], *y = after[i];
            uint8_t* o = mid.bytes[i];
            if (!wide && x[9] != y[9]) return false;  // other bones
            for (int k = 0; k < (wide ? 6 : 3); k++) put16(o + 2 * k, (s16(x + 2 * k) + s16(y + 2 * k)) >> 1);
            if (!wide)
                for (int k = 6; k < 9; k++) o[k] = uint8_t((int8_t(x[k]) + int8_t(y[k])) >> 1);
            for (int k = 12; k < 16; k++) o[k] = uint8_t((x[k] + y[k] + 1) >> 1);
        }
    }
    out.map = models_[modelsUsed_].mesh;
    out.setup = models_[modelsUsed_++].setup;
    return true;
}

bool InBetween::blend_vertices(const Event& a, const Event& b, Event& out) {
    const size_t n = b.verts.size();
    const uint32_t nuv = std::max<uint32_t>(b.state->nuv, 1);
    out.verts.assign(b.verts.begin(), b.verts.end());
    // Particles share one draw. Every quad or, in other shapes, the whole draw moves or stays.
    const size_t part = b.prim == fepor::rt::GxPrim::Quads ? 4 : n;
    bool any = false;
    for (size_t first = 0; first + part <= n; first += part) {
        bool moves = true;
        for (size_t i = first; i < first + part && moves; i++) {
            const float *p = a.verts[i].pos, *q = b.verts[i].pos;
            if (!(p[3] > 1e-5f) || !(q[3] > 1e-5f)) {
                moves = false;
                break;
            }
            const float x[2] = {p[0] / p[3], p[1] / p[3]}, y[2] = {q[0] / q[3], q[1] / q[3]};
            moves = !jumps(x, y);
        }
        if (!moves) continue;
        any = true;
        bool sameCell = true;  // of a sheet with animation pictures
        for (size_t i = first; i < first + part; i++)
            for (uint32_t k = 0; k < nuv; k++)
                for (int j = 0; j < 3; j++) sameCell &= std::abs(a.verts[i].uv[k][j] - b.verts[i].uv[k][j]) < kCell;
        for (size_t i = first; i < first + part; i++) {
            GxVertex& v = out.verts[i];
            half_all(v.pos, a.verts[i].pos);
            half_all(v.col, a.verts[i].col);
            if (sameCell)
                for (uint32_t k = 0; k < nuv; k++) half_all(v.uv[k], a.verts[i].uv[k]);
        }
    }
    return any;
}

bool InBetween::blend_state(const Event& a, const Event& b, Event& out) {
    const GxRenderState &from = *a.state, &to = *b.state;
    if (!std::memcmp(from.tev_regs, to.tev_regs, sizeof to.tev_regs) &&
        !std::memcmp(from.konst, to.konst, sizeof to.konst))
        return false;
    if (statesUsed_ == states_.size()) states_.push_back(std::make_shared<GxRenderState>());
    GxRenderState& st = *states_[statesUsed_];
    st = to;
    st.serial = 0x80000000u | (++serial_ & 0x7FFFFFFFu);
    for (int i = 0; i < 4; i++)
        for (int k = 0; k < 4; k++) {
            st.tev_regs[i][k] = (from.tev_regs[i][k] + to.tev_regs[i][k]) >> 1;
            st.konst[i][k] = uint8_t((from.konst[i][k] + to.konst[i][k] + 1) >> 1);
        }
    out.state = states_[statesUsed_++];
    return true;
}

// Returns whether `out` differs from b.
bool InBetween::blend(const Event& a, const Event& b, Event& out, bool& jumped) {
    out.map.reset();
    out.setup.reset();
    const bool still =
        b.map ? !std::memcmp(&a.setup->u, &b.setup->u, sizeof(MapUniform)) &&
                    ((a.map->id && a.map->id == b.map->id) ||
                     !std::memcmp(a.map->bytes.get(), b.map->bytes.get(), size_t(b.map->count) * 24))
              : !std::memcmp(a.verts.data(), b.verts.data(), b.verts.size() * sizeof(GxVertex));
    bool moved = false;
    if (!still) {
        moved = b.map ? blend_map(a, b, out) : blend_vertices(a, b, out);
        jumped = !moved;
        if (!moved) return false;
    }
    const bool recoloured = blend_state(a, b, out);
    if (!moved && !recoloured) return false;
    if (!recoloured) out.state = b.state;
    if (!moved) {
        out.map = b.map;
        out.setup = b.setup;
        if (!b.map) out.verts.assign(b.verts.begin(), b.verts.end());
    }
    out.kind = b.kind;
    out.prim = b.prim;
    out.used_tex = b.used_tex;
    for (int m = 0; m < 8; m++) out.snap[m] = b.snap[m], out.efb_tex[m] = b.efb_tex[m];
    return true;
}

const std::vector<const InBetween::Event*>* InBetween::build() {
    if (previous_.empty()) return nullptr;
    list_.clear();
    for (const Event& ev : next_) list_.push_back(&ev);
    if (made_.size() < next_.size()) made_.resize(next_.size());
    modelsUsed_ = statesUsed_ = 0;
    std::vector<uint8_t> done(next_.size()), taken(previous_.size());
    uint32_t moving = 0, jumped = 0, paired = 0, draws = 0;
    // First the draws that have equal vertices, then by shape, texture and state. The n-th
    // of a kind belongs to the n-th before, as long as there are equally many.
    for (const bool vertices : {true, false}) {
        const auto keys = [&](const std::vector<Event>& frame, const std::vector<uint8_t>& skip, std::vector<Key>& to) {
            to.clear();
            for (uint32_t i = 0; i < frame.size(); i++)
                if (frame[i].kind == EventKind::Draw && frame[i].state && !skip[i] && (frame[i].map || !vertices))
                    to.push_back({draw_key(frame[i], vertices), i});
            std::stable_sort(to.begin(), to.end(), [](const Key& a, const Key& b) { return a.hash < b.hash; });
        };
        keys(previous_, taken, before_);
        keys(next_, done, after_);
        size_t i = 0;
        for (size_t j = 0; j < after_.size();) {
            const uint64_t hash = after_[j].hash;
            size_t jEnd = j;
            while (jEnd < after_.size() && after_[jEnd].hash == hash) jEnd++;
            while (i < before_.size() && before_[i].hash < hash) i++;
            size_t iEnd = i;
            while (iEnd < before_.size() && before_[iEnd].hash == hash) iEnd++;
            if (iEnd - i == jEnd - j)
                for (size_t k = 0; k < jEnd - j; k++) {
                    const uint32_t from = before_[i + k].index, to = after_[j + k].index;
                    taken[from] = done[to] = 1;
                    bool jump = false;
                    if (blend(previous_[from], next_[to], made_[to], jump)) list_[to] = &made_[to];
                    ++paired;
                    if (next_[to].map) ++moving, jumped += jump;
                }
            j = jEnd;
            i = iEnd;
        }
    }
    for (const Event& ev : next_) {
        draws += ev.kind == EventKind::Draw;
        for (const auto& snap : ev.snap)
            if (snap && snap->tiled_i8) return nullptr;  // a movie
    }
    // Another camera, or another scene.
    if (paired * 3 < draws || (moving > 8 && jumped * 3 > moving)) {
        ++report_.jumps;
        report_.paired += paired;
        report_.single += draws - paired;
        report_.moving += moving;
        report_.far += jumped;
        return nullptr;
    }
    ++report_.pictures;
    report_.paired += paired;
    report_.single += draws - paired;
    return &list_;
}

void InBetween::advance(std::vector<Event>& old) {
    for (Event& ev : previous_) old.push_back(std::move(ev));
    previous_.clear();
    previous_.swap(next_);
    ready_ = false;
}

void InBetween::reset(std::vector<Event>& old) {
    advance(old);
    advance(old);
}

}  // namespace fepor_nx
