// SPDX-License-Identifier: GPL-2.0-or-later
// Host check for the Switch renderer's producer side (switch/render/frame_queue.cpp):
// boots the game with the frame sink, drains the event queue on a consumer
// thread and validates every event (texture snapshots, EFB copy lookup, present
// rectangles) and the final counts. No deko3d and no GPU are involved.
// Usage: fepor-queue-test [--iso PATH] [--card PATH] [--seconds N]
#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "fepor/dispatch.h"
#include "fepor/rt.h"
#include "frame_queue.h"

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
    auto mix = [&](uint64_t v) { sig ^= v; sig *= 1099511628211ull; };
    mix((uint64_t)ev.prim); mix((uint64_t)ev.verts.size()); mix((uint64_t)stages); mix(ev.used_tex);
    mix((uint64_t)(uint32_t)w | ((uint64_t)(uint32_t)h << 32));
    mix((uint64_t)st.blend_mode | ((uint64_t)st.z_mode << 32));
    const GxTextureDesc& t0 = st.textures[0];
    if (t0.format == 0 && (t0.height == 32 || t0.height == 256 || t0.height == 24 || t0.height == 48 || t0.height == 96 || t0.height == 448)) return;
    if (t0.format == 3 && (t0.width == 376 || t0.width == 232)) return;  // boot logos
    if (t0.format == 4 && t0.width == 512 && t0.height == 320) return;  // title logo
    if (t0.format == 14 && (t0.width == 448 || t0.width == 608)) return;  // title fade / scroll bg
    if (t0.format == 5 && t0.width == 184 && t0.height == 40) return;  // Press START
    if (t0.format == 0 && t0.width == 312 && t0.height == 24) return;  // title strip
    if (t0.format == 14 && t0.width <= 40 && t0.height <= 40) return;  // window border tiles
    int m0 = -1;
    for (int m = 0; m < 8; m++) {
        if (((ev.used_tex >> m) & 1) == 0) continue;
        if (m0 < 0) m0 = m;
        const GxTextureDesc& td = st.textures[m];
        mix(td.width | ((uint64_t)td.height << 16) | ((uint64_t)td.format << 32) |
            ((uint64_t)td.wrap_s << 40) | ((uint64_t)td.wrap_t << 44));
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
        bx0 = std::min(bx0, v.pos[0]); bx1 = std::max(bx1, v.pos[0]);
        by0 = std::min(by0, v.pos[1]); by1 = std::max(by1, v.pos[1]);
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
    for (int i = 0; i < nseen; i++) if (seen[i] == sig) return;
    if (nseen < 1024) seen[nseen++] = sig;
    g_ui_logs++;
    std::fprintf(stderr, "ui draw #%d: prim %d n %zu stages %d used %02x scissor %d,%d %dx%d blend %04x zmode %04x acomp %08x cupd %d aupd %d\n",
                 g_ui_logs, (int)ev.prim, ev.verts.size(), stages, (unsigned)ev.used_tex,
                 st.scissor[0], st.scissor[1], w, h, (unsigned)st.blend_mode, (unsigned)st.z_mode,
                 (unsigned)st.alpha_compare, (int)st.color_update, (int)st.alpha_update);
    std::fprintf(stderr, "  regs0 %u %u %u %u regs1 %u %u %u %u\n", st.tev_regs[0][0], st.tev_regs[0][1], st.tev_regs[0][2], st.tev_regs[0][3], st.tev_regs[1][0], st.tev_regs[1][1], st.tev_regs[1][2], st.tev_regs[1][3]);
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
        std::fprintf(stderr, "  v%zu pos %.2f %.2f %.2f %.2f c0 %.2f %.2f %.2f %.2f uv0 %.5f %.5f/%.3f\n", k,
                     v.pos[0], v.pos[1], v.pos[2], v.pos[3], v.col[0][0], v.col[0][1], v.col[0][2],
                     v.col[0][3], v.uv[0][0], v.uv[0][1], v.uv[0][2]);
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
    for (size_t i = 0; i < sizeof g_fb; i += 3) { g_fb[i] = r; g_fb[i + 1] = g; g_fb[i + 2] = b; }
}

void fb_flush_ppm() {
    char name[80];
    std::snprintf(name, sizeof name, "/tmp/fepor_fb_%04d.ppm", g_fb_present);
    g_fb_present++;
    if (g_fb_present % 20 != 0) { g_fb_draws = 0; return; }
    std::fprintf(stderr, "fb frame %d draws %d px %d,%d,%d\n", g_fb_present, g_fb_draws, g_fb[(224*608+304)*3], g_fb[(224*608+304)*3+1], g_fb[(224*608+304)*3+2]);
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

void fb_draw(const Event& ev) {
    g_fb_draws++;
    if (ev.verts.size() < 3) return;
    const GxRenderState& st = *ev.state;
    int m = -1;
    for (int k = 0; k < 16 && k < (int)st.num_tev_stages; k++) if (st.tev[k].tex_enable) { m = st.tev[k].texmap & 7; break; }
    TexSnap white;
    const TexSnap* snp = (m >= 0 && ev.snap[m] && ev.snap[m]->w) ? ev.snap[m].get() : nullptr;
    if (!snp) { white.w = white.h = 1; white.rgba = {255,255,255,255}; snp = &white; }
    const TexSnap& sn = *snp;
    float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f;
    float uvl = 1e9f, uvr = -1e9f, uvt = 1e9f, uvb = -1e9f;
    for (const GxVertex& v : ev.verts) {
        minx = std::min(minx, v.pos[0]); maxx = std::max(maxx, v.pos[0]);
        miny = std::min(miny, v.pos[1]); maxy = std::max(maxy, v.pos[1]);
    }
    for (const GxVertex& v : ev.verts) {
        if (v.pos[0] <= (minx + maxx) * 0.5f) uvl = std::min(uvl, v.uv[0][0]); else uvr = std::max(uvr, v.uv[0][0]);
        if (v.pos[1] >= (miny + maxy) * 0.5f) uvt = std::min(uvt, v.uv[0][1]); else uvb = std::max(uvb, v.uv[0][1]);
    }
    if (uvl > 1e8f || uvr < -1e8f || uvt > 1e8f || uvb < -1e8f) return;
    const GxVertex& c0 = ev.verts[0];
    float vr = c0.col[0][0], vg = c0.col[0][1], vb = c0.col[0][2], va = c0.col[0][3];
    int x0 = (int)((minx * 0.5f + 0.5f) * g_fb_w), x1 = (int)((maxx * 0.5f + 0.5f) * g_fb_w) + 1;
    int y0 = (int)((0.5f - maxy * 0.5f) * g_fb_h), y1 = (int)((0.5f - miny * 0.5f) * g_fb_h) + 1;
    x0 = std::max(x0, 0); y0 = std::max(y0, 0); x1 = std::min(x1, (int)g_fb_w); y1 = std::min(y1, (int)g_fb_h);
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
                orr = sr * f1 + dr * f2; og = sg * f1 + dg * f2; ob = sb * f1 + db * f2;
            } else { orr = sr; og = sg; ob = sb; }
            if (!color_upd && blend && sf == 0) { continue; }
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
    uint64_t events = 0, draws = 0, verts = 0, copies = 0, clears = 0, presents = 0, finishes = 0;
    uint64_t snap_refs = 0, efb_refs = 0, snap_bytes = 0;
    uint64_t bad = 0;
    int max_stages = 0, max_nuv = 0;
};

void bad(Counts& c, const char* what, uint64_t a = 0, uint64_t b = 0) {
    if (c.bad < 10) std::fprintf(stderr, "queue: BAD %s (%llu, %llu)\n", what, (unsigned long long)a, (unsigned long long)b);
    c.bad++;
}

void* guest_thread(void* arg) {
    const uint32_t entry = *(const uint32_t*)arg;
    fepor::HostFn start = abi_find_function(entry);
    auto ctx = std::make_unique<fepor::Context>();
    *ctx = {};
    ctx->ram = machine().ram_ptr();
    ctx->spr[287] = 0x00083214u;
    fepor::Context* raw = ctx.get();
    sched_init(raw);
    hle_run(start, raw);
    if (sched_unwinding()) sched_serve_boot();
    std::fprintf(stderr, "queue: guest entry returned\n");
    return nullptr;
}

}  // namespace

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
        if (mc.open(card, 16, &err)) m.hw.insert_card(0, std::move(mc));
        else std::fprintf(stderr, "queue: card %s: %s\n", card.c_str(), err.c_str());
    }
    g_fb_on = std::getenv("FEPOR_UI_FB") != nullptr;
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

    std::atomic<bool> done{false};
    Counts c;
    const bool tev_hist_on = std::getenv("FEPOR_TEV_HIST") != nullptr;
    std::unordered_map<uint64_t, TevEntry> tev_hist;
    uint64_t tev_multi = 0;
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
                c.events++;
                if (g_fb_on) {
                    if (ev.kind == EventKind::Clear && ev.clear_color) fb_clear(ev.rgba[0], ev.rgba[1], ev.rgba[2]);
                    else if (ev.kind == EventKind::Draw) fb_draw(ev);
                    else if (ev.kind == EventKind::Present) fb_flush_ppm();
                }
                if (ev.kind == EventKind::Draw) {
                    c.draws++;
                    c.verts += ev.verts.size();
                    if (std::getenv("FEPOR_UI_LOG")) dump_ui(ev);
                    const GxRenderState& st = *ev.state;
                    const int stages = (int)(st.num_tev_stages > 16 ? 16 : st.num_tev_stages);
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
                            if (ev.snap[k]) bad(c, "EFB copy with CPU snapshot", (uint64_t)k);
                            continue;
                        }
                        c.snap_refs++;
                        const auto& s = ev.snap[k];
                        if (!s || s->w == 0 || s->h == 0 || s->rgba.size() != (size_t)s->w * s->h * 4)
                            bad(c, "bad texture snapshot", (uint64_t)k);
                        else
                            c.snap_bytes += s->rgba.size();
                    }
                    if (ev.verts.empty()) bad(c, "empty draw");
                } else if (ev.kind == EventKind::Copy) {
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
                             (unsigned long long)gx0.draws, (unsigned long long)gx0.copies, (unsigned long long)fp_misses);
            }
        }
        usleep(50000);
    }
    q->stop();
    consumer.join();
    if (tev_hist_on) {
        std::vector<std::pair<uint64_t, TevEntry>> v(tev_hist.begin(), tev_hist.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.count > b.second.count; });
        std::fprintf(stderr, "queue: TEV histogram: %llu multi-stage draws, %zu states (top 12)\n",
                     (unsigned long long)tev_multi, v.size());
        for (size_t k = 0; k < v.size() && k < 12; k++) {
            const TevSig& g = v[k].second.sig;
            std::fprintf(stderr, "queue: TEV #%zu count=%llu stages=%u ac=%08x swaps=%u%u%u%u/%u%u%u%u/%u%u%u%u/%u%u%u%u\n", k,
                         (unsigned long long)v[k].second.count, (unsigned)g.stages, (unsigned)g.alpha_compare,
                         g.swaps[0][0], g.swaps[0][1], g.swaps[0][2], g.swaps[0][3], g.swaps[1][0], g.swaps[1][1],
                         g.swaps[1][2], g.swaps[1][3], g.swaps[2][0], g.swaps[2][1], g.swaps[2][2], g.swaps[2][3],
                         g.swaps[3][0], g.swaps[3][1], g.swaps[3][2], g.swaps[3][3]);
            for (uint32_t n = 0; n < g.stages && n < 8; n++) {
                const TevSig::St& t = g.s[n];
                std::fprintf(stderr, "queue:   st%u ce=%08x ae=%08x tex=%u map=%u tc=%u chan=%u kc=%u ka=%u fmt=%u\n", n,
                             (unsigned)t.ce, (unsigned)t.ae, (unsigned)t.tex_enable, (unsigned)t.texmap,
                             (unsigned)t.texcoord, (unsigned)t.chan, (unsigned)t.kc, (unsigned)t.ka, (unsigned)t.fmt);
            }
        }
    }
    const uint64_t frames = g_stats.game_frames;
    const GxStats gx = m.hw.gx_stats();
    fp_misses += fepor::rt::frame_queue_copy_fp_misses_and_reset();
    std::fprintf(stderr, "queue: copy fp misses=%llu\n", (unsigned long long)fp_misses);
    std::fprintf(stderr, "queue: audio: pushes=%llu samples=%llu rate=%u peak=%llu\n",
                 (unsigned long long)audio.pushes.load(), (unsigned long long)audio.samples.load(),
                 (unsigned)audio.rate.load(), (unsigned long long)audio.peak.load());
    std::fprintf(stderr,
                 "queue: %ds: events=%llu draws=%llu (%llu verts) copies=%llu clears=%llu presents=%llu finishes=%llu\n",
                 seconds, (unsigned long long)c.events, (unsigned long long)c.draws, (unsigned long long)c.verts,
                 (unsigned long long)c.copies, (unsigned long long)c.clears, (unsigned long long)c.presents,
                 (unsigned long long)c.finishes);
    std::fprintf(stderr,
                 "queue: snapshots=%llu (%llu MB) efb_refs=%llu max_stages=%d max_nuv=%d; g_stats frames=%llu gx "
                 "draws=%llu copies=%llu\n",
                 (unsigned long long)c.snap_refs, (unsigned long long)(c.snap_bytes >> 20),
                 (unsigned long long)c.efb_refs, c.max_stages, c.max_nuv, (unsigned long long)frames,
                 (unsigned long long)gx.draws, (unsigned long long)gx.copies);
    std::fprintf(stderr, "queue: guest time: gx feed %llu ms, vertex decode %llu ms, sink %llu ms (snap %llu ms)\n",
                 (unsigned long long)(g_guest_perf.gx_feed_ns.load() / 1000000ull),
                 (unsigned long long)(g_guest_perf.decode_ns.load() / 1000000ull),
                 (unsigned long long)(g_guest_perf.sink_ns.load() / 1000000ull),
                 (unsigned long long)(g_guest_perf.snap_ns.load() / 1000000ull));
    bool ok = c.bad == 0 && c.draws > 0 && c.presents > 0 && c.presents == frames && c.draws == gx.draws &&
              c.copies + c.presents == gx.copies;
    if (c.bad) std::fprintf(stderr, "queue: %llu BAD events\n", (unsigned long long)c.bad);
    std::fprintf(stderr, "queue: %s\n", ok ? "ok" : "FAIL");
    // _Exit skips atexit handlers, so a PGO training build must flush the
    // Clang profile counters here (the runtime writes at exit otherwise).
    if (__llvm_profile_write_file) __llvm_profile_write_file();
    std::fflush(nullptr);
    std::_Exit(ok ? 0 : 1);
}
