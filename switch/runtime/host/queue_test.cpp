// SPDX-License-Identifier: GPL-2.0-or-later
// Host check for the Switch renderer's producer side (switch/render/frame_queue.cpp):
// boots the game with the frame sink, drains the event queue on a consumer
// thread and validates every event (texture snapshots, EFB copy lookup, present
// rectangles) and the final counts. No deko3d and no GPU are involved.
// Usage: fepor-queue-test [--iso PATH] [--card PATH] [--seconds N]
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <atomic>
#include <chrono>
#include <array>
#include <cstdio>
#include <filesystem>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "fepor/dispatch.h"
#include "fepor/rt.h"
#include "frame_queue.h"
#include "state_env.h"
#include "tev_spec.h"

// Provided by the Clang profile runtime in PGO training builds only
// (tools/pgo_train.sh); null in normal builds.
extern "C" int __llvm_profile_write_file(void) __attribute__((weak));

namespace {

using namespace fepor::rt;

// FEPOR_TEV_HIST: multi-stage TEV state histogram of a run (for choosing which
// TEV formulas to specialise in the renderer shaders).
struct TevSig {
    uint32_t stages = 0, alpha_compare = 0;
    uint8_t swaps[4][4] = {};
    struct St {
        uint32_t ce = 0, ae = 0;
        uint8_t tex_enable = 0, texmap = 0, texcoord = 0, chan = 0, kc = 0, ka = 0, fmt = 0;
    } s[8];
};
struct TevEntry {
    uint64_t count = 0;
    TevSig sig;
};

uint64_t tev_hash(const TevSig& g) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](uint64_t v) {
        h ^= v;
        h *= 1099511628211ull;
    };
    mix(g.stages);
    mix(g.alpha_compare);
    for (int a = 0; a < 4; a++)
        for (int b = 0; b < 4; b++) mix(g.swaps[a][b]);
    for (uint32_t n = 0; n < g.stages && n < 8; n++) {
        const TevSig::St& t = g.s[n];
        mix(t.ce);
        mix(t.ae);
        mix(t.tex_enable | ((uint32_t)t.texmap << 8) | ((uint32_t)t.texcoord << 16) | ((uint32_t)t.chan << 24));
        mix(t.kc | ((uint32_t)t.ka << 8) | ((uint32_t)t.fmt << 16));
    }
    return h;
}

Disc g_disc;
int g_ui_logs = 0;
FILE* g_ui_ppm = nullptr;

void dump_ui(const Event& ev) {
    if (!ev.state) return;
    const GxRenderState& st = *ev.state;
    const int stages = (int)(st.num_tev_stages > 16 ? 16 : st.num_tev_stages);
    const int w = st.scissor[2], h = st.scissor[3];
    if (g_ui_logs >= 260 || stages > 8 || ev.verts.size() > 8 || ev.used_tex == 0) return;
    uint64_t sig = 1469598103934665603ull;
    auto mix = [&](uint64_t v) {
        sig ^= v;
        sig *= 1099511628211ull;
    };
    mix((uint64_t)ev.prim);
    mix((uint64_t)ev.verts.size());
    mix((uint64_t)stages);
    mix(ev.used_tex);
    mix((uint64_t)(uint32_t)w | ((uint64_t)(uint32_t)h << 32));
    mix((uint64_t)st.blend_mode | ((uint64_t)st.z_mode << 32));
    const GxTextureDesc& t0 = st.textures[0];
    if (t0.format == 0 && (t0.height == 32 || t0.height == 256 || t0.height == 24 || t0.height == 48 ||
                           t0.height == 96 || t0.height == 448))
        return;
    if (t0.format == 3 && (t0.width == 376 || t0.width == 232)) return;   // boot logos
    if (t0.format == 4 && t0.width == 512 && t0.height == 320) return;    // title logo
    if (t0.format == 14 && (t0.width == 448 || t0.width == 608)) return;  // title fade / scroll bg
    if (t0.format == 5 && t0.width == 184 && t0.height == 40) return;     // Press START
    if (t0.format == 0 && t0.width == 312 && t0.height == 24) return;     // title strip
    if (t0.format == 14 && t0.width <= 40 && t0.height <= 40) return;     // window border tiles
    int m0 = -1;
    for (int m = 0; m < 8; m++) {
        if (((ev.used_tex >> m) & 1) == 0) continue;
        if (m0 < 0) m0 = m;
        const GxTextureDesc& td = st.textures[m];
        mix(td.width | ((uint64_t)td.height << 16) | ((uint64_t)td.format << 32) | ((uint64_t)td.wrap_s << 40) |
            ((uint64_t)td.wrap_t << 44));
        if (ev.snap[m]) {
            const auto& sn = *ev.snap[m];
            mix(sn.w | ((uint64_t)sn.h << 16));
            if (sn.rgba.size() >= 64) {
                for (size_t i = 0; i < sn.rgba.size(); i += sn.rgba.size() / 32) mix(sn.rgba[i]);
            }
        }
    }
    float bx0 = 1e9f, bx1 = -1e9f, by0 = 1e9f, by1 = -1e9f;
    for (const GxVertex& v : ev.verts) {
        bx0 = std::min(bx0, v.pos[0]);
        bx1 = std::max(bx1, v.pos[0]);
        by0 = std::min(by0, v.pos[1]);
        by1 = std::max(by1, v.pos[1]);
    }
    mix((uint64_t)(int64_t)((bx1 - bx0) * 200.0f) | ((uint64_t)(int64_t)((by1 - by0) * 200.0f) << 32));
    if (t0.width == 112 && t0.height == 8)
        mix((uint64_t)(int64_t)(bx0 * 1000.0f) | ((uint64_t)(int64_t)(by0 * 1000.0f) << 32));
    if (!ev.verts.empty()) {
        const GxVertex& v = ev.verts[0];
        for (int k = 0; k < 4; k++) mix((uint64_t)(int)(v.col[0][k] * 255.0f + 0.5f));
    }
    static uint64_t seen[1024];
    static int nseen = 0;
    for (int i = 0; i < nseen; i++)
        if (seen[i] == sig) return;
    if (nseen < 1024) seen[nseen++] = sig;
    g_ui_logs++;
    std::fprintf(stderr,
                 "ui draw #%d: prim %d n %zu stages %d used %02x scissor %d,%d %dx%d blend %04x zmode %04x acomp %08x "
                 "cupd %d aupd %d\n",
                 g_ui_logs, (int)ev.prim, ev.verts.size(), stages, (unsigned)ev.used_tex, st.scissor[0], st.scissor[1],
                 w, h, (unsigned)st.blend_mode, (unsigned)st.z_mode, (unsigned)st.alpha_compare, (int)st.color_update,
                 (int)st.alpha_update);
    std::fprintf(stderr, "  regs0 %u %u %u %u regs1 %u %u %u %u\n", st.tev_regs[0][0], st.tev_regs[0][1],
                 st.tev_regs[0][2], st.tev_regs[0][3], st.tev_regs[1][0], st.tev_regs[1][1], st.tev_regs[1][2],
                 st.tev_regs[1][3]);
    for (int k = 0; k < stages; k++)
        std::fprintf(stderr, "  st%d cen %08x aen %08x tex %u map %u coord %u chan %u kc %u ka %u\n", k,
                     st.tev[k].color_env, st.tev[k].alpha_env, st.tev[k].tex_enable, st.tev[k].texmap,
                     st.tev[k].texcoord, st.tev[k].chan, st.tev[k].konst_color, st.tev[k].konst_alpha);
    for (int m = 0; m < 8; m++) {
        if (((ev.used_tex >> m) & 1) == 0) continue;
        const GxTextureDesc& td = st.textures[m];
        std::fprintf(stderr, "  map%d %ux%u fmt %u wrap %u/%u lin %u/%u uvscale %.3f/%.3f efb %d\n", m,
                     (unsigned)td.width, (unsigned)td.height, (unsigned)td.format, (unsigned)td.wrap_s,
                     (unsigned)td.wrap_t, (unsigned)td.mag_linear, (unsigned)td.min_linear, td.uv_s, td.uv_t,
                     (int)ev.efb_tex[m]);
    }
    for (size_t k = 0; k < ev.verts.size() && k < 4; k++) {
        const GxVertex& v = ev.verts[k];
        std::fprintf(stderr, "  v%zu pos %.2f %.2f %.2f %.2f c0 %.2f %.2f %.2f %.2f uv0 %.5f %.5f/%.3f\n", k, v.pos[0],
                     v.pos[1], v.pos[2], v.pos[3], v.col[0][0], v.col[0][1], v.col[0][2], v.col[0][3], v.uv[0][0],
                     v.uv[0][1], v.uv[0][2]);
    }
    if (m0 < 0) return;
    const auto& sn = ev.snap[m0];
    if (sn && sn->w && sn->h && sn->rgba.size() >= (size_t)sn->w * sn->h * 4) {
        std::fprintf(stderr, "  px:");
        const uint32_t yy = sn->h / 2;
        for (int k = 0; k < 16; k++) {
            const uint32_t xx = (uint32_t)((uint64_t)k * (sn->w - 1) / 15);
            const uint8_t* px = &sn->rgba[((size_t)yy * sn->w + xx) * 4];
            std::fprintf(stderr, " %02x%02x%02x%02x", px[0], px[1], px[2], px[3]);
        }
        std::fprintf(stderr, "\n");
        char name[80];
        std::snprintf(name, sizeof name, "/tmp/fepor_ui_%d.ppm", g_ui_logs);
        if (FILE* f = std::fopen(name, "wb")) {
            std::fprintf(f, "P6\n%u %u\n255\n", (unsigned)sn->w, (unsigned)sn->h);
            for (size_t i = 0; i < (size_t)sn->w * sn->h; i++) std::fwrite(&sn->rgba[i * 4], 1, 3, f);
            std::fclose(f);
            std::fprintf(stderr, "  wrote %s\n", name);
        }
    }
}

uint8_t g_fb[448 * 608 * 3];
int g_fb_present = 0;
bool g_fb_on = false;
int g_fb_draws = 0;
uint32_t g_fb_w = 608, g_fb_h = 448;

void fb_clear(uint8_t r, uint8_t g, uint8_t b) {
    for (size_t i = 0; i < sizeof g_fb; i += 3) {
        g_fb[i] = r;
        g_fb[i + 1] = g;
        g_fb[i + 2] = b;
    }
}

void fb_flush_ppm() {
    char name[80];
    std::snprintf(name, sizeof name, "/tmp/fepor_fb_%04d.ppm", g_fb_present);
    g_fb_present++;
    if (g_fb_present % 20 != 0) {
        g_fb_draws = 0;
        return;
    }
    std::fprintf(stderr, "fb frame %d draws %d px %d,%d,%d\n", g_fb_present, g_fb_draws, g_fb[(224 * 608 + 304) * 3],
                 g_fb[(224 * 608 + 304) * 3 + 1], g_fb[(224 * 608 + 304) * 3 + 2]);
    g_fb_draws = 0;
    if (FILE* f = std::fopen(name, "wb")) {
        std::fprintf(f, "P6\n%u %u\n255\n", g_fb_w, g_fb_h);
        std::fwrite(g_fb, 1, sizeof g_fb, f);
        std::fclose(f);
        std::fprintf(stderr, "fb wrote %s\n", name);
    }
}

float fb_factor(uint32_t f, float sr, float sg, float sb, float sa, float dr, float dg, float db, float da) {
    switch (f & 7) {
        case 0: return 0.0f;
        case 1: return 1.0f;
        case 2: return 0.0f;
        case 3: return 0.0f;
        case 4: return sa;
        case 5: return 1.0f - sa;
        case 6: return da;
        case 7: return 1.0f - da;
    }
    return 1.0f;
}

// FEPOR_DLG=lo:hi (FB present index): log every 2D draw's guest box and texture,
// and write each distinct CI texture snapshot to /tmp/fepor_tex_<w>x<h>_<n>.ppm.
int g_dlg_lo = -1, g_dlg_hi = -1;
// Every local clip rectangle of 2D draws once, with the frame it first appears in.
void clip_draw(const Event& ev) {
    if (!ev.state || ev.state->perspective) return;
    const GxRenderState& st = *ev.state;
    if (st.scissor[0] <= 0 && st.scissor[0] + st.scissor[2] >= 608) return;
    static std::set<std::array<int, 5>> clips;
    if (clips.insert({st.wide2d, st.scissor[0], st.scissor[1], st.scissor[2], st.scissor[3]}).second)
        std::fprintf(stderr, "clip p%d wide %d: %d %d %d %d\n", g_fb_present, st.wide2d, st.scissor[0], st.scissor[1],
                     st.scissor[2], st.scissor[3]);
}

void dlg_draw(const Event& ev) {
    if (g_fb_present < g_dlg_lo || g_fb_present > g_dlg_hi || !ev.state || ev.verts.empty()) return;
    const GxRenderState& st = *ev.state;
    if (st.perspective) return;
    float l = 1e9f, r = -1e9f, t = 1e9f, b = -1e9f;
    for (const GxVertex& v : ev.verts) {
        if (!(v.pos[3] > 0)) return;
        const float x = st.viewport[0] + (0.5f + 0.5f * v.pos[0] / v.pos[3]) * st.viewport[2];
        const float y = st.viewport[1] + (0.5f - 0.5f * v.pos[1] / v.pos[3]) * st.viewport[3];
        l = std::min(l, x);
        r = std::max(r, x);
        t = std::min(t, y);
        b = std::max(b, y);
    }
    int m = -1;
    for (int k = 0; k < 8; k++)
        if ((ev.used_tex >> k) & 1) {
            m = k;
            break;
        }
    const GxTextureDesc* td = m >= 0 ? &st.textures[m] : nullptr;
    std::fprintf(stderr,
                 "dlg p%d prim %d n %zu stg %u box %.4f %.4f %.4f %.4f tex %d fmt %d %ux%u uv %.3f,%.3f-%.3f,%.3f col "
                 "%.2f %.2f %.2f %.2f sc %d %d %d %d vp %.1f %.1f %.1f %.1f\n",
                 g_fb_present, (int)ev.prim, ev.verts.size(), st.num_tev_stages, l, r, t, b, m,
                 td ? (int)td->format : -1, td ? td->width : 0, td ? td->height : 0, ev.verts[0].uv[0][0],
                 ev.verts[0].uv[0][1], ev.verts[ev.verts.size() > 2 ? 2 : 0].uv[0][0],
                 ev.verts[ev.verts.size() > 2 ? 2 : 0].uv[0][1], ev.verts[0].col[0][0], ev.verts[0].col[0][1],
                 ev.verts[0].col[0][2], ev.verts[0].col[0][3], st.scissor[0], st.scissor[1], st.scissor[2],
                 st.scissor[3], st.viewport[0], st.viewport[1], st.viewport[2], st.viewport[3]);
    if (std::getenv("FEPOR_DLG_STATE")) {
        uint32_t sum = 0, n = 0;
        if (m >= 0 && ev.snap[m])
            for (size_t i = 0; i < ev.snap[m]->rgba.size(); i += 4) {
                sum += ev.snap[m]->rgba[i];
                n++;
            }
        std::fprintf(stderr,
                     "    blend %06x alpha %06x z %06x const %06x tex addr %08x efb %d mean %.1f konst %d %d %d %d\n",
                     st.blend_mode, st.alpha_compare, st.z_mode, st.constant_alpha, td ? td->addr : 0,
                     m >= 0 ? (int)ev.efb_tex[m] : -1, n ? sum / (double)n : -1.0, (int)st.konst[0][0],
                     (int)st.konst[0][1], (int)st.konst[0][2], (int)st.konst[0][3]);
        const auto& s0 = st.tev[0];
        std::fprintf(stderr, "    stage0 color %06x alpha %06x\n", s0.color_env, s0.alpha_env);
    }
    if (td && m >= 0 && ev.snap[m] && !ev.snap[m]->tiled_i8 && td->format >= 8 && td->format <= 10) {
        static std::set<uint64_t> seen;
        const auto& sn = *ev.snap[m];
        if (sn.w && sn.h && sn.rgba.size() >= (size_t)sn.w * sn.h * 4 && seen.insert(sn.uid).second &&
            seen.size() < 400) {
            char name[96];
            std::snprintf(name, sizeof name, "/tmp/fepor_tex_%ux%u_%03zu.ppm", sn.w, sn.h, seen.size());
            if (FILE* f = std::fopen(name, "wb")) {
                std::fprintf(f, "P6\n%u %u\n255\n", sn.w * 2, sn.h);
                for (uint32_t y = 0; y < sn.h; y++) {
                    for (uint32_t x = 0; x < sn.w; x++) std::fwrite(&sn.rgba[(y * sn.w + x) * 4], 1, 3, f);
                    for (uint32_t x = 0; x < sn.w; x++) {
                        const uint8_t a = sn.rgba[(y * sn.w + x) * 4 + 3];
                        const uint8_t px[3] = {a, a, a};
                        std::fwrite(px, 1, 3, f);
                    }
                }
                std::fclose(f);
                std::fprintf(stderr, "dlg tex %s uid %llu\n", name, (unsigned long long)sn.uid);
            }
        }
    }
}

void fb_draw(const Event& ev) {
    g_fb_draws++;
    if (ev.verts.size() < 3) return;
    const GxRenderState& st = *ev.state;
    int m = -1;
    for (int k = 0; k < 16 && k < (int)st.num_tev_stages; k++)
        if (st.tev[k].tex_enable) {
            m = st.tev[k].texmap & 7;
            break;
        }
    TexSnap white;
    const TexSnap* snp = (m >= 0 && ev.snap[m] && ev.snap[m]->w) ? ev.snap[m].get() : nullptr;
    if (!snp) {
        white.w = white.h = 1;
        white.rgba = {255, 255, 255, 255};
        snp = &white;
    }
    const TexSnap& sn = *snp;
    float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f;
    float uvl = 1e9f, uvr = -1e9f, uvt = 1e9f, uvb = -1e9f;
    for (const GxVertex& v : ev.verts) {
        minx = std::min(minx, v.pos[0]);
        maxx = std::max(maxx, v.pos[0]);
        miny = std::min(miny, v.pos[1]);
        maxy = std::max(maxy, v.pos[1]);
    }
    for (const GxVertex& v : ev.verts) {
        if (v.pos[0] <= (minx + maxx) * 0.5f) uvl = std::min(uvl, v.uv[0][0]);
        else uvr = std::max(uvr, v.uv[0][0]);
        if (v.pos[1] >= (miny + maxy) * 0.5f) uvt = std::min(uvt, v.uv[0][1]);
        else uvb = std::max(uvb, v.uv[0][1]);
    }
    if (uvl > 1e8f || uvr < -1e8f || uvt > 1e8f || uvb < -1e8f) return;
    const GxVertex& c0 = ev.verts[0];
    float vr = c0.col[0][0], vg = c0.col[0][1], vb = c0.col[0][2], va = c0.col[0][3];
    int x0 = (int)((minx * 0.5f + 0.5f) * g_fb_w), x1 = (int)((maxx * 0.5f + 0.5f) * g_fb_w) + 1;
    int y0 = (int)((0.5f - maxy * 0.5f) * g_fb_h), y1 = (int)((0.5f - miny * 0.5f) * g_fb_h) + 1;
    x0 = std::max(x0, 0);
    y0 = std::max(y0, 0);
    x1 = std::min(x1, (int)g_fb_w);
    y1 = std::min(y1, (int)g_fb_h);
    if (x1 <= x0 || y1 <= y0) return;
    const uint32_t bm = st.blend_mode;
    const bool blend = (bm & 1) != 0;
    const uint32_t sf = (bm >> 8) & 7, df = (bm >> 5) & 7;
    const bool color_upd = ((bm >> 3) & 1) != 0;
    for (int y = y0; y < y1; y++) {
        float ty = (y + 0.5f) / g_fb_h;
        float ndcy = 1.0f - 2.0f * ty;
        float fy = (maxy - ndcy) / std::max(1e-6f, maxy - miny);
        for (int x = x0; x < x1; x++) {
            float tx = (x + 0.5f) / g_fb_w;
            float ndcx = 2.0f * tx - 1.0f;
            float fx = (ndcx - minx) / std::max(1e-6f, maxx - minx);
            float u = uvl + (uvr - uvl) * fx, v = uvt + (uvb - uvt) * fy;
            int iu = (int)(u * sn.w), iv = (int)(v * sn.h);
            if (iu < 0 || iv < 0 || iu >= (int)sn.w || iv >= (int)sn.h) continue;
            const uint8_t* p = &sn.rgba[((size_t)iv * sn.w + iu) * 4];
            float sr = p[0] / 255.0f * vr, sg = p[1] / 255.0f * vg, sb = p[2] / 255.0f * vb, sa = p[3] / 255.0f * va;
            uint8_t* d = &g_fb[(y * g_fb_w + x) * 3];
            float dr = d[0] / 255.0f, dg = d[1] / 255.0f, db = d[2] / 255.0f;
            float orr, og, ob;
            if (blend) {
                float f1 = fb_factor(sf, sr, sg, sb, sa, dr, dg, db, 1.0f);
                float f2 = fb_factor(df, sr, sg, sb, sa, dr, dg, db, 1.0f);
                orr = sr * f1 + dr * f2;
                og = sg * f1 + dg * f2;
                ob = sb * f1 + db * f2;
            } else {
                orr = sr;
                og = sg;
                ob = sb;
            }
            if (!color_upd && blend && sf == 0) {
                continue;
            }
            d[0] = (uint8_t)std::min(255.0f, std::max(0.0f, orr * 255.0f));
            d[1] = (uint8_t)std::min(255.0f, std::max(0.0f, og * 255.0f));
            d[2] = (uint8_t)std::min(255.0f, std::max(0.0f, ob * 255.0f));
        }
    }
}

struct AudioCount final : AudioSink {
    std::atomic<uint64_t> pushes{0}, samples{0}, peak{0};
    std::atomic<uint32_t> rate{0};
    void push(uint32_t r, const int16_t* p, size_t n) override {
        rate.store(r);
        uint64_t pk = peak.load();
        for (size_t i = 0; i < n; i++) {
            const int32_t v = p[i] < 0 ? -(int32_t)p[i] : (int32_t)p[i];
            if ((uint64_t)v > pk) pk = (uint64_t)v;
        }
        peak.store(pk);
        pushes++;
        samples += n;
    }
};

struct Counts {
    uint64_t same_state = 0;
    uint64_t events = 0, draws = 0, verts = 0, copies = 0, clears = 0, presents = 0, finishes = 0;
    uint64_t snap_refs = 0, efb_refs = 0, snap_bytes = 0;
    uint64_t bad = 0;
    int max_stages = 0, max_nuv = 0;
};

void bad(Counts& c, const char* what, uint64_t a = 0, uint64_t b = 0) {
    if (c.bad < 10)
        std::fprintf(stderr, "queue: BAD %s (%llu, %llu)\n", what, (unsigned long long)a, (unsigned long long)b);
    c.bad++;
}

// FEPOR_PROF=first:last game frames, FEPOR_PROF_OUT=file: time-based PC
// samples of the guest host thread (SIGPROF every 0.5 ms), offsets from the
// image start, one per line. PC only; replaces perf where it is missing.
extern "C" char __executable_start;
constexpr uint32_t kProfDepth = 8;  // PC + return addresses from the frame-pointer chain
std::atomic<uint32_t> g_prof_n{0};
uintptr_t g_prof_pc[(1u << 20) * kProfDepth];
void prof_handler(int, siginfo_t*, void* uc) {
    const uint32_t i = g_prof_n.fetch_add(1, std::memory_order_relaxed);
#if defined(__x86_64__)
    if (i >= (1u << 20)) return;
    const auto& g = ((ucontext_t*)uc)->uc_mcontext.gregs;
    uintptr_t* out = g_prof_pc + (size_t)i * kProfDepth;
    out[0] = (uintptr_t)g[REG_RIP];
    uintptr_t fp = (uintptr_t)g[REG_RBP];
    const uintptr_t sp = (uintptr_t)g[REG_RSP];
    for (uint32_t d = 1; d < kProfDepth; d++) {
        if (fp < sp || fp > sp + (1u << 20) || (fp & 7)) {
            out[d] = 0;
            continue;
        }
        const uintptr_t* frame = (const uintptr_t*)fp;
        out[d] = frame[1];
        const uintptr_t next = frame[0];
        if (next <= fp) {
            for (uint32_t e = d + 1; e < kProfDepth; e++) out[e] = 0;
            break;
        }
        fp = next;
    }
#endif
}

uint32_t reboot() {
    uint32_t entry = 0;
    std::string err;
    return reboot_machine(machine(), g_disc, &entry, &err) ? entry : 0;
}

void* guest_thread(void* arg) {
    guest_run(*(const uint32_t*)arg, reboot);
    return nullptr;
}

}  // namespace

int64_t image_of[32];  // as the renderer keeps them: the copy in each image

int main(int argc, char** argv) {
    std::string iso = "out/game.iso";
    std::string card = "out/cards/work.raw";
    int seconds = 20;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "--iso" && i + 1 < argc) iso = argv[++i];
        else if (a == "--card" && i + 1 < argc) card = argv[++i];
        else if (a == "--seconds" && i + 1 < argc) seconds = std::atoi(argv[++i]);
    }
    Machine& m = machine();
    std::string err;
    if (!g_disc.open(iso, &err)) {
        std::fprintf(stderr, "queue: %s\n", err.c_str());
        return 2;
    }
    if (card != "none") {
        MemCard mc;
        const bool folder = std::filesystem::is_directory(card);
        if (folder ? mc.open_folder(card, "GFEE", &err) : mc.open(card, 16, &err)) m.hw.insert_card(0, std::move(mc));
        else std::fprintf(stderr, "queue: card %s: %s\n", card.c_str(), err.c_str());
    }
    g_fb_on = std::getenv("FEPOR_UI_FB") != nullptr;
    if (const char* d = std::getenv("FEPOR_DLG")) std::sscanf(d, "%d:%d", &g_dlg_lo, &g_dlg_hi);
    // FEPOR_GPU_MAP=1: take the Switch renderer's GPU map/batching path in the decoder (profiling parity).
    if (std::getenv("FEPOR_GPU_MAP")) fepor::rt::gpuMapEnabled.store(true);
    auto q = std::make_shared<FrameQueue>();
    m.hw.set_sink(make_frame_sink(q));
    AudioCount audio;
    m.hw.set_audio_sink(&audio);
    uint32_t entry = 0;
    if (!boot_machine(m, g_disc, &entry, &err)) {
        std::fprintf(stderr, "queue: boot: %s\n", err.c_str());
        return 2;
    }
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, (size_t)256 << 20);
    pthread_t th;
    if (pthread_create(&th, &attr, guest_thread, &entry) != 0) {
        std::fprintf(stderr, "queue: cannot start guest thread\n");
        return 2;
    }
    pthread_detach(th);
    state_env_start();
    if (const char* pr = std::getenv("FEPOR_PROF")) {
        unsigned a = 0, b = 0;
        std::sscanf(pr, "%u:%u", &a, &b);
        struct sigaction sa{};
        sa.sa_sigaction = prof_handler;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigaction(SIGPROF, &sa, nullptr);
        std::thread([th, a, b] {
            // FEPOR_PROF_TID: sample another thread of this process (Linux tid) instead of the guest.
            const char* want = std::getenv("FEPOR_PROF_THREAD");  // thread name, e.g. "gx worker"
            pid_t tid = 0;
            for (;;) {
                std::this_thread::sleep_for(std::chrono::microseconds(500));
                const uint64_t f = g_stats.game_frames;
                if (f >= b) break;
                if (f < a) continue;
                if (want && !tid) {
                    for (int t = getpid(); t < getpid() + 4096 && !tid; t++) {
                        char path[64], comm[32] = {};
                        std::snprintf(path, sizeof path, "/proc/self/task/%d/comm", t);
                        if (FILE* fc = std::fopen(path, "r")) {
                            if (std::fgets(comm, sizeof comm, fc) && std::strncmp(comm, want, std::strlen(want)) == 0)
                                tid = t;
                            std::fclose(fc);
                        }
                    }
                    if (!tid) continue;
                    std::fprintf(stderr, "queue: prof thread %s = %d\n", want, (int)tid);
                }
                if (tid) syscall(SYS_tgkill, getpid(), tid, SIGPROF);
                else pthread_kill(th, SIGPROF);
            }
            const char* out = std::getenv("FEPOR_PROF_OUT");
            if (FILE* fo = std::fopen(out ? out : "prof.txt", "w")) {
                const uint32_t n = std::min<uint32_t>(g_prof_n.load(), 1u << 20);
                const uintptr_t base = (uintptr_t)&__executable_start;
                for (uint32_t i = 0; i < n; i++) {
                    for (uint32_t d = 0; d < kProfDepth; d++) {
                        const uintptr_t pc = g_prof_pc[(size_t)i * kProfDepth + d];
                        std::fprintf(fo, d ? " %lx" : "%lx", (unsigned long)(pc > base ? pc - base : 0));
                    }
                    std::fputc('\n', fo);
                }
                std::fclose(fo);
                std::fprintf(stderr, "queue: prof wrote %u samples\n", n);
            }
        }).detach();
    }

    std::atomic<bool> done{false};
    Counts c;
    const bool tev_hist_on = std::getenv("FEPOR_TEV_HIST") != nullptr;
    std::unordered_map<uint64_t, TevEntry> tev_hist;
    uint64_t tev_multi = 0;
    // EFB pixel format / write mask / dst-alpha histogram (FEPOR_PE_HIST).
    const bool pe_hist_on = std::getenv("FEPOR_PE_HIST") != nullptr;
    std::map<std::string, uint64_t> pe_hist;
    // TEV specialisation keys of the draws the renderer sends to a generic
    // shader (FEPOR_SPEC_OUT=file; merged with the file's existing lines).
    const char* spec_out = std::getenv("FEPOR_SPEC_OUT");
    std::map<std::string, uint64_t> spec_keys;
    // Texture footprint of battle-like frames (many draws, no multi-stage):
    // screen pixels per (format, game mips, minification) (FEPOR_TEX_HIST).
    const bool tex_hist_on = std::getenv("FEPOR_TEX_HIST") != nullptr;
    std::map<std::string, double> tex_frame, tex_battle;
    double tex_frame_px = 0, tex_battle_px = 0;
    uint64_t tex_frame_draws = 0, tex_frame_multi = 0, tex_battle_frames = 0;
    std::thread consumer([&] {
        std::vector<Event> batch;
        batch.reserve(512);
        while (!done.load()) {
            if (q->stopped()) break;
            batch.clear();
            if (!q->take(batch)) {
                q->wait(1);
                continue;
            }
            for (const Event& ev : batch) {
                if (ev.shot) ev.shot->finish();  // no pictures here
                c.events++;
                if (g_fb_on) {
                    if (ev.kind == EventKind::Clear && ev.clear_color) fb_clear(ev.rgba[0], ev.rgba[1], ev.rgba[2]);
                    else if (ev.kind == EventKind::Draw) {
                        dlg_draw(ev);
                        fb_draw(ev);
                    } else if (ev.kind == EventKind::Present) fb_flush_ppm();
                } else if (g_dlg_lo >= 0) {  // the draw list alone, at full speed
                    if (ev.kind == EventKind::Draw) {
                        clip_draw(ev);
                        dlg_draw(ev);
                    } else if (ev.kind == EventKind::Present) g_fb_present++;
                }
                if (tex_hist_on && ev.kind == EventKind::Present) {
                    {
                        static std::map<std::string, uint64_t> fr;
                        static uint64_t nfr = 0;
                        char kk[64];
                        std::snprintf(kk, sizeof kk, "draws %5llu multi %3llu",
                                      (unsigned long long)(tex_frame_draws / 500 * 500),
                                      (unsigned long long)(tex_frame_multi > 20 ? 21 : tex_frame_multi));
                        fr[kk]++;
                        if (++nfr % 5000 == 0)
                            for (const auto& [k, n] : fr)
                                std::fprintf(stderr, "tex-frames: %8llu %s\n", (unsigned long long)n, k.c_str());
                    }
                    if (tex_frame_draws > 800 && tex_frame_multi == 0) {
                        tex_battle_frames++;
                        tex_battle_px += tex_frame_px;
                        for (const auto& [k, a] : tex_frame) tex_battle[k] += a;
                    }
                    tex_frame.clear();
                    tex_frame_px = 0;
                    tex_frame_draws = tex_frame_multi = 0;
                }
                if (ev.kind == EventKind::Draw) {
                    c.draws++;
                    c.verts += ev.map ? ev.map->count : ev.verts.size();
                    if (std::getenv("FEPOR_UI_LOG")) dump_ui(ev);
                    const GxRenderState& st = *ev.state;
                    // The renderer derives per-state work once per serial.
                    {
                        static GxRenderState prev;
                        static bool has = false;
                        if (has && prev.serial == st.serial) {
                            c.same_state++;
                            if (std::memcmp(&prev, &st, sizeof st) != 0) bad(c, "state serial reused", st.serial, 0);
                        } else {
                            std::memcpy((void*)&prev, &st, sizeof st);
                            has = true;
                        }
                    }
                    const int stages = (int)(st.num_tev_stages > 16 ? 16 : st.num_tev_stages);
                    if (pe_hist_on) {
                        const uint32_t bm = st.blend_mode;
                        const uint32_t sf = (bm >> 8) & 7, df = (bm >> 5) & 7;
                        const bool dsta = (bm & 1) && (sf >= 6 || df >= 6);
                        char k[96];
                        std::snprintf(k, sizeof k, "draw fmt %u zfmt %u cu %d au %d blend %d dstalpha %d",
                                      st.pe_control & 7, (st.pe_control >> 3) & 7, st.color_update, st.alpha_update,
                                      (int)(bm & 1), (int)dsta);
                        pe_hist[k]++;
                    }
                    if (spec_out && fepor_spec::spec_candidate(st)) {
                        fepor_spec::Key key;
                        fepor_spec::make_key(st, ev.used_tex, ev.efb_tex, key);
                        std::string t;
                        char w[16];
                        for (uint32_t i = 0; i < key.n; i++) {
                            std::snprintf(w, sizeof w, i ? ".%x" : "%x", key.w[i]);
                            t += w;
                        }
                        spec_keys[t]++;
                    }
                    if (tex_hist_on) {
                        tex_frame_draws++;
                        if (stages >= 2 && !fepor_spec::is_shadow_2stage(st)) tex_frame_multi++;
                        const auto& t0 = st.tev[0];
                        const uint32_t m = t0.texmap & 7, tc = t0.texcoord & 7;
                        const fepor::rt::GxTextureDesc& td = st.textures[m];
                        const bool tex = stages >= 1 && t0.tex_enable && ((ev.used_tex >> m) & 1) && td.width;
                        auto tri = [&](const GxVertex& a, const GxVertex& b, const GxVertex& cc) {
                            auto sx = [&](const GxVertex& v) {
                                return st.viewport[0] + (v.pos[0] / v.pos[3] * 0.5f + 0.5f) * st.viewport[2];
                            };
                            auto sy = [&](const GxVertex& v) {
                                return st.viewport[1] + (0.5f - 0.5f * v.pos[1] / v.pos[3]) * st.viewport[3];
                            };
                            if (a.pos[3] <= 0 || b.pos[3] <= 0 || cc.pos[3] <= 0) return;
                            const double area = 0.5 * std::fabs((sx(b) - sx(a)) * (sy(cc) - sy(a)) -
                                                                (sx(cc) - sx(a)) * (sy(b) - sy(a)));
                            if (!(area > 0) || area > 1e6) return;
                            std::string k;
                            double ratio = 0;
                            if (tex) {
                                auto u = [&](const GxVertex& v) {
                                    return v.uv[tc][0] / v.uv[tc][2] * td.uv_s * td.width;
                                };
                                auto w = [&](const GxVertex& v) {
                                    return v.uv[tc][1] / v.uv[tc][2] * td.uv_t * td.height;
                                };
                                const double ta =
                                    0.5 * std::fabs((u(b) - u(a)) * (w(cc) - w(a)) - (u(cc) - u(a)) * (w(b) - w(a)));
                                ratio = ta / area;  // texels per guest pixel (area)
                            }
                            // guest pixels -> 720p EFB pixels: x2.04 area
                            const char* band = !tex ? "none" : ratio < 2.5 ? "<=1.6x" : ratio < 16 ? "1.6-4x" : ">4x";
                            char kb[96];
                            std::snprintf(kb, sizeof kb, "fmt %2u mips %u %4ux%-4u %s", tex ? td.format : 99u,
                                          tex ? (unsigned)(td.mip_mode != 0 && td.max_lod >= 16) : 0u,
                                          tex ? td.width : 0u, tex ? td.height : 0u, band);
                            k = kb;
                            tex_frame[k] += area;
                            tex_frame_px += area;
                        };
                        const auto& v = ev.verts;
                        const size_t n = v.size();
                        using fepor::rt::GxPrim;
                        if (ev.prim == GxPrim::Triangles)
                            for (size_t i = 0; i + 2 < n; i += 3) tri(v[i], v[i + 1], v[i + 2]);
                        else if (ev.prim == GxPrim::TriangleStrip)
                            for (size_t i = 0; i + 2 < n; i++) tri(v[i], v[i + 1], v[i + 2]);
                        else if (ev.prim == GxPrim::TriangleFan)
                            for (size_t i = 1; i + 1 < n; i++) tri(v[0], v[i], v[i + 1]);
                        else if (ev.prim == GxPrim::Quads)
                            for (size_t i = 0; i + 3 < n; i += 4) {
                                tri(v[i], v[i + 1], v[i + 2]);
                                tri(v[i], v[i + 2], v[i + 3]);
                            }
                    }
                    if (stages > c.max_stages) c.max_stages = stages;
                    if (tev_hist_on && stages >= 2) {
                        tev_multi++;
                        TevSig g;
                        g.stages = (uint32_t)stages;
                        g.alpha_compare = st.alpha_compare;
                        std::memcpy(g.swaps, st.swaps, sizeof g.swaps);
                        for (int n = 0; n < stages && n < 8; n++) {
                            const GxTevStage& ts = st.tev[n];
                            TevSig::St& t = g.s[n];
                            t.ce = ts.color_env;
                            t.ae = ts.alpha_env;
                            t.tex_enable = ts.tex_enable;
                            t.texmap = ts.texmap;
                            t.texcoord = ts.texcoord;
                            t.chan = ts.chan;
                            t.kc = ts.konst_color;
                            t.ka = ts.konst_alpha;
                            if (ts.tex_enable) t.fmt = st.textures[ts.texmap & 7].format;
                        }
                        TevEntry& e = tev_hist[tev_hash(g)];
                        if (e.count == 0) e.sig = g;
                        e.count++;
                    }
                    uint32_t used = 0;
                    int nuv = 0;
                    for (int n = 0; n < stages; n++) {
                        if (st.tev[n].tex_enable) {
                            used |= 1u << (st.tev[n].texmap & 7);
                            const int t = (st.tev[n].texcoord & 7) + 1;
                            if (t > nuv) nuv = t;
                        }
                    }
                    if (nuv > c.max_nuv) c.max_nuv = nuv;
                    if (ev.used_tex != used) bad(c, "used_tex mask", ev.used_tex, used);
                    for (int k = 0; k < 8; k++) {
                        const bool need = (used & (1u << k)) != 0;
                        if (!need) {
                            if (ev.snap[k] || ev.efb_tex[k] >= 0) bad(c, "unused texture slot set", (uint64_t)k);
                            continue;
                        }
                        if (ev.efb_tex[k] >= 0) {
                            c.efb_refs++;
                            if (image_of[ev.efb_tex[k] % 32] != ev.efb_tex[k]) bad(c, "copy overwritten", (uint64_t)ev.efb_tex[k]);
                            if (ev.snap[k]) bad(c, "EFB copy with CPU snapshot", (uint64_t)k);
                            continue;
                        }
                        c.snap_refs++;
                        const auto& s = ev.snap[k];
                        if (!s || s->w == 0 || s->h == 0 || s->rgba.size() != (size_t)s->w * s->h * 4)
                            bad(c, "bad texture snapshot", (uint64_t)k);
                        else c.snap_bytes += s->rgba.size();
                    }
                    if (ev.verts.empty() && !ev.map) bad(c, "empty draw");
                } else if (ev.kind == EventKind::Copy) {
                    image_of[ev.copy_id % 32] = ev.copy_id;
                    if (pe_hist_on) {
                        char k[96];
                        std::snprintf(k, sizeof k, "copy fmt %u copyfmt %u xfb %d", ev.pe_control & 7,
                                      (unsigned)ev.format, 0);
                        pe_hist[k]++;
                    }
                    c.copies++;
                    if (ev.copy_id <= 0 || ev.w == 0 || ev.h == 0 || ev.x + ev.w > 640 || ev.y + ev.h > 528)
                        bad(c, "bad copy", ev.copy_id, ev.w);
                } else if (ev.kind == EventKind::Clear) {
                    c.clears++;
                    if (!ev.clear_color && !ev.clear_depth) bad(c, "empty clear");
                } else if (ev.kind == EventKind::Present) {
                    c.presents++;
                    if (ev.x >= 640 || ev.y >= 528 || ev.w == 0 || ev.h == 0) bad(c, "bad present", ev.w, ev.h);
                } else {
                    c.finishes++;
                }
            }
            q->recycle(batch);  // same as the Switch renderer: return the vertex buffers
        }
    });

    const uint64_t t0 = now_ns();
    uint64_t fp_misses = 0;
    const bool live = std::getenv("FEPOR_LIVEPAD") != nullptr;
    while (now_ns() - t0 < (uint64_t)seconds * 1000000000ull) {
        if (live) {
            const uint64_t ms = (now_ns() - t0) / 1000000ull;
            fepor::rt::PadState ps;
            if (ms % 1000 >= 200 && ms % 1000 < 450) ps.buttons = 0x1000;  // START
            machine().hw.set_pad(ps);
        }
        {
            static uint64_t last_print = 0;
            const uint64_t ms = (now_ns() - t0) / 1000000ull;
            if (ms / 2000 != last_print) {
                last_print = ms / 2000;
                const GxStats gx0 = m.hw.gx_stats();
                fp_misses += fepor::rt::frame_queue_copy_fp_misses_and_reset();
                std::fprintf(stderr, "queue: t=%llus frames=%llu gx draws=%llu copies=%llu copy fp miss=%llu\n",
                             (unsigned long long)(ms / 1000), (unsigned long long)g_stats.game_frames,
                             (unsigned long long)gx0.draws, (unsigned long long)gx0.copies,
                             (unsigned long long)fp_misses);
                static const char* peek = std::getenv("FEPOR_PEEK");  // hex address:length, printed every 2 s
                unsigned at = 0, len = 0;
                if (peek && std::sscanf(peek, "%x:%u", &at, &len) == 2) {
                    std::fprintf(stderr, "peek");
                    for (unsigned i = 0; i < len; i++) std::fprintf(stderr, " %02x", m.ram[(at & 0x3FFFFFFF) + i]);
                    std::fprintf(stderr, "\n");
                }
            }
        }
        usleep(50000);
    }
    q->stop();
    consumer.join();
    if (tex_hist_on && tex_battle_frames) {
        std::vector<std::pair<std::string, double>> v(tex_battle.begin(), tex_battle.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        std::fprintf(stderr, "tex-hist: %llu battle frames, %.0f guest px/frame (incl. overdraw)\n",
                     (unsigned long long)tex_battle_frames, tex_battle_px / tex_battle_frames);
        for (size_t i = 0; i < v.size() && i < 40; i++)
            std::fprintf(stderr, "tex-hist: %9.0f px/frame %5.1f%%  %s\n", v[i].second / tex_battle_frames,
                         100.0 * v[i].second / tex_battle_px, v[i].first.c_str());
        std::map<std::string, double> agg;
        for (const auto& [k, a] : tex_battle) {
            char f[8];
            unsigned fm, mp;
            char band[16];
            unsigned w, h;
            if (std::sscanf(k.c_str(), "fmt %u mips %u %ux%u %15s", &fm, &mp, &w, &h, band) == 5) {
                std::snprintf(f, sizeof f, "%u", fm);
                agg[std::string("fmt ") + f + " mips " + std::to_string(mp) + " " + band] += a;
            }
        }
        std::vector<std::pair<std::string, double>> g(agg.begin(), agg.end());
        std::sort(g.begin(), g.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        for (const auto& [k, a] : g)
            std::fprintf(stderr, "tex-agg: %9.0f px/frame %5.1f%%  %s\n", a / tex_battle_frames,
                         100.0 * a / tex_battle_px, k.c_str());
    }
    if (spec_out) {
        if (FILE* in = std::fopen(spec_out, "r")) {
            char line[1024];
            while (std::fgets(line, sizeof line, in)) {
                char key[1000];
                unsigned long long n = 0;
                if (line[0] != '#' && std::sscanf(line, "%999s %llu", key, &n) >= 1) spec_keys[key] += n;
            }
            std::fclose(in);
        }
        std::vector<std::pair<std::string, uint64_t>> v(spec_keys.begin(), spec_keys.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        if (FILE* out = std::fopen(spec_out, "w")) {
            std::fprintf(out, "# V19 TEV specialisation keys (render/tev_spec.h), draws seen\n");
            for (const auto& [k, n] : v) std::fprintf(out, "%s %llu\n", k.c_str(), (unsigned long long)n);
            std::fclose(out);
        }
        std::fprintf(stderr, "queue: %zu specialisation keys written to %s\n", v.size(), spec_out);
    }
    if (pe_hist_on)
        for (const auto& [k, n] : pe_hist)
            std::fprintf(stderr, "pe-hist: %8llu %s\n", (unsigned long long)n, k.c_str());
    if (tev_hist_on) {
        std::vector<std::pair<uint64_t, TevEntry>> v(tev_hist.begin(), tev_hist.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.count > b.second.count; });
        std::fprintf(stderr, "queue: TEV histogram: %llu multi-stage draws, %zu states (top 12)\n",
                     (unsigned long long)tev_multi, v.size());
        for (size_t k = 0; k < v.size() && k < 12; k++) {
            const TevSig& g = v[k].second.sig;
            std::fprintf(stderr,
                         "queue: TEV #%zu count=%llu stages=%u ac=%08x swaps=%u%u%u%u/%u%u%u%u/%u%u%u%u/%u%u%u%u\n", k,
                         (unsigned long long)v[k].second.count, (unsigned)g.stages, (unsigned)g.alpha_compare,
                         g.swaps[0][0], g.swaps[0][1], g.swaps[0][2], g.swaps[0][3], g.swaps[1][0], g.swaps[1][1],
                         g.swaps[1][2], g.swaps[1][3], g.swaps[2][0], g.swaps[2][1], g.swaps[2][2], g.swaps[2][3],
                         g.swaps[3][0], g.swaps[3][1], g.swaps[3][2], g.swaps[3][3]);
            for (uint32_t n = 0; n < g.stages && n < 8; n++) {
                const TevSig::St& t = g.s[n];
                std::fprintf(stderr, "queue:   st%u ce=%08x ae=%08x tex=%u map=%u tc=%u chan=%u kc=%u ka=%u fmt=%u\n",
                             n, (unsigned)t.ce, (unsigned)t.ae, (unsigned)t.tex_enable, (unsigned)t.texmap,
                             (unsigned)t.texcoord, (unsigned)t.chan, (unsigned)t.kc, (unsigned)t.ka, (unsigned)t.fmt);
            }
        }
    }
    const uint64_t frames = g_stats.game_frames;
    const GxStats gx = m.hw.gx_stats();
    fp_misses += fepor::rt::frame_queue_copy_fp_misses_and_reset();
    uint64_t looked[3];
    fepor::rt::frame_queue_hash_stats_and_reset(looked);
    std::fprintf(stderr, "queue: textures: %llu MB unchanged, %llu MB looked at, %llu changed without a word\n",
                 (unsigned long long)(looked[0] >> 20), (unsigned long long)(looked[1] >> 20),
                 (unsigned long long)looked[2]);
    std::fprintf(stderr, "queue: copy fp misses=%llu\n", (unsigned long long)fp_misses);
    std::fprintf(stderr, "queue: audio: pushes=%llu samples=%llu rate=%u peak=%llu\n",
                 (unsigned long long)audio.pushes.load(), (unsigned long long)audio.samples.load(),
                 (unsigned)audio.rate.load(), (unsigned long long)audio.peak.load());
    std::fprintf(
        stderr, "queue: %ds: events=%llu draws=%llu (%llu verts) copies=%llu clears=%llu presents=%llu finishes=%llu\n",
        seconds, (unsigned long long)c.events, (unsigned long long)c.draws, (unsigned long long)c.verts,
        (unsigned long long)c.copies, (unsigned long long)c.clears, (unsigned long long)c.presents,
        (unsigned long long)c.finishes);
    std::fprintf(stderr,
                 "queue: snapshots=%llu (%llu MB) efb_refs=%llu max_stages=%d max_nuv=%d; g_stats frames=%llu gx "
                 "draws=%llu copies=%llu\n",
                 (unsigned long long)c.snap_refs, (unsigned long long)(c.snap_bytes >> 20),
                 (unsigned long long)c.efb_refs, c.max_stages, c.max_nuv, (unsigned long long)frames,
                 (unsigned long long)gx.draws, (unsigned long long)gx.copies);
    std::fprintf(stderr, "queue: draws with the previous state %llu, gx feed %llu ms\n",
                 (unsigned long long)c.same_state, (unsigned long long)(g_guest_perf.gx_feed_ns.load() / 1000000ull));
    bool ok = c.bad == 0 && c.draws > 0 && c.presents > 0 && c.presents == frames &&
              // Batching joins several game draws into one event.
              (gpuMapEnabled.load() ? c.draws <= gx.draws : c.draws == gx.draws) && c.copies + c.presents == gx.copies;
    if (c.bad) std::fprintf(stderr, "queue: %llu BAD events\n", (unsigned long long)c.bad);
    std::fprintf(stderr, "queue: %s\n", ok ? "ok" : "FAIL");
    // _Exit skips atexit handlers, so a PGO training build must flush the
    // Clang profile counters here (the runtime writes at exit otherwise).
    if (__llvm_profile_write_file) __llvm_profile_write_file();
    std::fflush(nullptr);
    std::_Exit(ok ? 0 : 1);
}
