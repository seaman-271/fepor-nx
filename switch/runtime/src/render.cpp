// SPDX-License-Identifier: GPL-2.0-or-later
// Software renderer for the PC harness (phase P3 first slice): a GX sink that
// keeps a 640x528 RGBA8 EFB and a float depth buffer, rasterises the decoded
// draws (clipping, perspective-correct interpolation, depth test, blending,
// alpha test, scissor), evaluates the TEV stages on the CPU (same formulas as
// reference/fepor-recomp/crates/gx/src/tev.rs), decodes GX textures
// (texture.rs), keeps EFB-to-texture copies and dumps presented XFB frames as
// PPM (`FEPOR_DUMP_FRAMES=dir`, `FEPOR_DUMP_EVERY=n`). This is the reference
// path for the Switch deko3d renderer; it is not used by the Switch build.
#include "fepor/rt.h"
#include "fepor/tex.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace fepor::rt {
namespace {

constexpr int kEfbW = 640;
constexpr int kEfbH = 528;
constexpr size_t kRamLimit = kRamSize + kRamSlack;
constexpr size_t kTexCacheLimit = 96u << 20;

// ---- textures and sampling
int wrap_texel(int i, int n, uint8_t mode) {
    if (n <= 0) return 0;
    if (mode == 1) {  // repeat
        i %= n;
        return i < 0 ? i + n : i;
    }
    if (mode == 2) {  // mirror repeat
        const int m = 2 * n;
        i %= m;
        if (i < 0) i += m;
        return i >= n ? m - 1 - i : i;
    }
    return i < 0 ? 0 : (i >= n ? n - 1 : i);  // clamp to edge
}

struct TexView {
    const uint8_t* rgba = nullptr;
    uint32_t w = 0, h = 0;
};

void sample_tex(const TexView& t, float u, float v, uint8_t wrap_s, uint8_t wrap_t, bool linear,
                float out[4]) {
    if (!t.rgba || t.w == 0 || t.h == 0) {
        out[0] = out[1] = out[2] = out[3] = 1.0f;
        return;
    }
    const int W = (int)t.w, H = (int)t.h;
    auto fetch = [&](int x, int y, float px[4]) {
        const uint8_t* p = t.rgba + ((size_t)y * t.w + (size_t)x) * 4;
        px[0] = p[0] / 255.0f;
        px[1] = p[1] / 255.0f;
        px[2] = p[2] / 255.0f;
        px[3] = p[3] / 255.0f;
    };
    if (!std::isfinite(u) || !std::isfinite(v)) {
        fetch(0, 0, out);
        return;
    }
    // Reduce huge coordinates before the float-to-int cast (q can be near zero).
    auto reduce = [](float c, int n) {
        if (c > 1e6f || c < -1e6f) c = std::fmod(c, (float)n);
        return c;
    };
    if (!linear) {
        const int x = wrap_texel((int)std::floor(reduce(u * (float)W, W)), W, wrap_s);
        const int y = wrap_texel((int)std::floor(reduce(v * (float)H, H)), H, wrap_t);
        fetch(x, y, out);
        return;
    }
    const float cx = reduce(u * (float)W - 0.5f, W), cy = reduce(v * (float)H - 0.5f, H);
    const int x0 = (int)std::floor(cx), y0 = (int)std::floor(cy);
    const float fx = cx - (float)x0, fy = cy - (float)y0;
    const int xa = wrap_texel(x0, W, wrap_s), xb = wrap_texel(x0 + 1, W, wrap_s);
    const int ya = wrap_texel(y0, H, wrap_t), yb = wrap_texel(y0 + 1, H, wrap_t);
    float p00[4], p10[4], p01[4], p11[4];
    fetch(xa, ya, p00);
    fetch(xb, ya, p10);
    fetch(xa, yb, p01);
    fetch(xb, yb, p11);
    for (int k = 0; k < 4; k++) {
        const float top = p00[k] + (p10[k] - p00[k]) * fx;
        const float bot = p01[k] + (p11[k] - p01[k]) * fx;
        out[k] = top + (bot - top) * fy;
    }
}

// ---- TEV combiner (tev.rs formulas)
constexpr float kKonstFractions[8] = {1.0f, 0.875f, 0.75f, 0.625f, 0.5f, 0.375f, 0.25f, 0.125f};

void swizzle4(const float in[4], const uint8_t table[4], float out[4]) {
    for (int k = 0; k < 4; k++) out[k] = in[table[k] & 3];
}

void tev_konst_rgb(uint8_t sel, const uint8_t konst[4][4], float out[3]) {
    if (sel <= 7) {
        out[0] = out[1] = out[2] = kKonstFractions[sel];
    } else if (sel >= 12 && sel <= 15) {
        const uint8_t* c = konst[sel - 12];
        out[0] = c[0] / 255.0f;
        out[1] = c[1] / 255.0f;
        out[2] = c[2] / 255.0f;
    } else if (sel >= 16 && sel <= 31) {
        // 16..19 = K0..K3 red, 20..23 = green, 24..27 = blue, 28..31 = alpha (tev.rs)
        const uint32_t reg = (sel - 16) & 3;
        const uint32_t chan = (sel - 16) >> 2;
        const float v = konst[reg][chan] / 255.0f;
        out[0] = out[1] = out[2] = v;
    } else {
        out[0] = out[1] = out[2] = 1.0f;
    }
}

float tev_konst_a(uint8_t sel, const uint8_t konst[4][4]) {
    if (sel <= 7) return kKonstFractions[sel];
    if (sel >= 16 && sel <= 31) return konst[(sel - 16) & 3][(sel - 16) >> 2] / 255.0f;
    return 1.0f;
}

float tev_bias(uint32_t b) {
    if (b == 1) return 0.5f;
    if (b == 2) return -0.5f;
    return 0.0f;
}
float tev_scale(uint32_t s) {
    if (s == 1) return 2.0f;
    if (s == 2) return 4.0f;
    if (s == 3) return 0.5f;
    return 1.0f;
}

// Returns false when the alpha test discards the pixel.
bool eval_tev(const GxRenderState& s, const float c0[4], const float c1[4], const float uv[8][3],
              const TexView texv[8], float out[4]) {
    float rg[4][4];
    for (int i = 0; i < 4; i++)
        for (int k = 0; k < 4; k++) rg[i][k] = (float)s.tev_regs[i][k] / 255.0f;

    auto color_arg = [&](uint32_t code, const GxTevStage& st, const float tex[4], const float ras[4],
                         float o[3]) {
        switch (code) {
            case 0: o[0] = rg[0][0]; o[1] = rg[0][1]; o[2] = rg[0][2]; break;
            case 1: o[0] = o[1] = o[2] = rg[0][3]; break;
            case 2: o[0] = rg[1][0]; o[1] = rg[1][1]; o[2] = rg[1][2]; break;
            case 3: o[0] = o[1] = o[2] = rg[1][3]; break;
            case 4: o[0] = rg[2][0]; o[1] = rg[2][1]; o[2] = rg[2][2]; break;
            case 5: o[0] = o[1] = o[2] = rg[2][3]; break;
            case 6: o[0] = rg[3][0]; o[1] = rg[3][1]; o[2] = rg[3][2]; break;
            case 7: o[0] = o[1] = o[2] = rg[3][3]; break;
            case 8: o[0] = tex[0]; o[1] = tex[1]; o[2] = tex[2]; break;
            case 9: o[0] = o[1] = o[2] = tex[3]; break;
            case 10: o[0] = ras[0]; o[1] = ras[1]; o[2] = ras[2]; break;
            case 11: o[0] = o[1] = o[2] = ras[3]; break;
            case 12: o[0] = o[1] = o[2] = 1.0f; break;
            case 13: o[0] = o[1] = o[2] = 0.5f; break;
            case 14: tev_konst_rgb(st.konst_color, s.konst, o); break;
            default: o[0] = o[1] = o[2] = 0.0f; break;
        }
    };
    auto alpha_arg = [&](uint32_t code, const GxTevStage& st, const float tex[4], const float ras[4]) {
        switch (code) {
            case 0: return rg[0][3];
            case 1: return rg[1][3];
            case 2: return rg[2][3];
            case 3: return rg[3][3];
            case 4: return tex[3];
            case 5: return ras[3];
            case 6: return tev_konst_a(st.konst_alpha, s.konst);
            default: return 0.0f;
        }
    };

    const uint32_t stages = std::min<uint32_t>(s.num_tev_stages, 16);
    for (uint32_t n = 0; n < stages; n++) {
        const GxTevStage& st = s.tev[n];
        const uint32_t ce = st.color_env, ae = st.alpha_env;
        float tex[4];
        if (st.tex_enable) {
            const int m = st.texmap & 7, c = st.texcoord & 7;
            const float q = uv[c][2];
            const float u = uv[c][0] / q, v = uv[c][1] / q;
            const GxTextureDesc& td = s.textures[m];
            float smp[4];
            sample_tex(texv[m], u, v, td.wrap_s, td.wrap_t, (td.mag_linear | td.min_linear) != 0, smp);
            swizzle4(smp, s.swaps[(ae >> 2) & 3], tex);
        } else {
            tex[0] = tex[1] = tex[2] = tex[3] = 1.0f;
        }
        float ras[4];
        if (st.chan == 0) {
            swizzle4(c0, s.swaps[ae & 3], ras);
        } else if (st.chan == 1) {
            swizzle4(c1, s.swaps[ae & 3], ras);
        } else {
            ras[0] = ras[1] = ras[2] = ras[3] = 0.0f;
        }

        // colour combiner
        const uint32_t d = ce & 15, c = (ce >> 4) & 15, b = (ce >> 8) & 15, a = (ce >> 12) & 15;
        const uint32_t cbias = (ce >> 16) & 3, cop = (ce >> 18) & 1, cclamp = (ce >> 19) & 1;
        const uint32_t cscale = (ce >> 20) & 3, cdest = (ce >> 22) & 3;
        float ia[3], ib[3], ic[3], id[3];
        color_arg(a, st, tex, ras, ia);
        color_arg(b, st, tex, ras, ib);
        color_arg(c, st, tex, ras, ic);
        color_arg(d, st, tex, ras, id);
        float cres[3];
        if (cbias == 3) {
            const bool gt = cop == 0;
            if (cscale == 3) {
                for (int k = 0; k < 3; k++) {
                    const float va = std::floor(ia[k] * 255.0f + 0.5f);
                    const float vb = std::floor(ib[k] * 255.0f + 0.5f);
                    const bool sel = gt ? va > vb : va == vb;
                    cres[k] = id[k] + (sel ? ic[k] : 0.0f);
                }
            } else {
                bool cond;
                const float va0 = std::floor(ia[0] * 255.0f + 0.5f);
                const float vb0 = std::floor(ib[0] * 255.0f + 0.5f);
                if (cscale == 0) {
                    cond = gt ? va0 > vb0 : va0 == vb0;
                } else if (cscale == 1) {
                    const float va = std::floor(ia[1] * 255.0f + 0.5f) * 256.0f + va0;
                    const float vb = std::floor(ib[1] * 255.0f + 0.5f) * 256.0f + vb0;
                    cond = gt ? va > vb : va == vb;
                } else {
                    const float va = std::floor(ia[2] * 255.0f + 0.5f) * 65536.0f +
                                     std::floor(ia[1] * 255.0f + 0.5f) * 256.0f + va0;
                    const float vb = std::floor(ib[2] * 255.0f + 0.5f) * 65536.0f +
                                     std::floor(ib[1] * 255.0f + 0.5f) * 256.0f + vb0;
                    cond = gt ? va > vb : va == vb;
                }
                for (int k = 0; k < 3; k++) cres[k] = id[k] + (cond ? ic[k] : 0.0f);
            }
        } else {
            const float sign = cop == 1 ? -1.0f : 1.0f;
            const float bias = tev_bias(cbias), scale = tev_scale(cscale);
            for (int k = 0; k < 3; k++) {
                const float mix = ia[k] + (ib[k] - ia[k]) * ic[k];
                cres[k] = (id[k] + sign * mix + bias) * scale;
            }
        }
        if (cclamp == 1) {
            for (int k = 0; k < 3; k++) cres[k] = std::clamp(cres[k], 0.0f, 1.0f);
        } else {
            for (int k = 0; k < 3; k++)
                cres[k] = std::clamp(cres[k], -1024.0f / 255.0f, 1023.0f / 255.0f);
        }

        // alpha combiner
        const uint32_t ad = (ae >> 4) & 7, ac = (ae >> 7) & 7, ab = (ae >> 10) & 7, aa = (ae >> 13) & 7;
        const uint32_t abias = (ae >> 16) & 3, aop = (ae >> 18) & 1, aclamp = (ae >> 19) & 1;
        const uint32_t ascale = (ae >> 20) & 3, adest = (ae >> 22) & 3;
        const float xa = alpha_arg(aa, st, tex, ras), xb = alpha_arg(ab, st, tex, ras);
        const float xc = alpha_arg(ac, st, tex, ras), xd = alpha_arg(ad, st, tex, ras);
        float ares;
        if (abias == 3) {
            const float va = std::floor(xa * 255.0f + 0.5f);
            const float vb = std::floor(xb * 255.0f + 0.5f);
            const bool sel = aop == 0 ? va > vb : va == vb;
            ares = xd + (sel ? xc : 0.0f);
        } else {
            const float sign = aop == 1 ? -1.0f : 1.0f;
            ares = (xd + sign * (xa + (xb - xa) * xc) + tev_bias(abias)) * tev_scale(ascale);
        }
        if (aclamp == 1) {
            ares = std::clamp(ares, 0.0f, 1.0f);
        } else {
            ares = std::clamp(ares, -1024.0f / 255.0f, 1023.0f / 255.0f);
        }

        for (int k = 0; k < 3; k++) rg[cdest][k] = cres[k];
        rg[adest][3] = ares;
    }

    // alpha test: comp0/ref0 and comp1/ref1 combined with and/or/xor/xnor
    const uint32_t ac0 = (s.alpha_compare >> 16) & 7, ac1 = (s.alpha_compare >> 19) & 7;
    const uint32_t logic = (s.alpha_compare >> 22) & 3;
    if (!(ac0 == 7 && ac1 == 7 && logic == 0)) {
        const float aq = std::floor(rg[0][3] * 255.0f + 0.5f);
        auto cmp = [&](uint32_t mode, float ref) {
            switch (mode) {
                case 0: return false;
                case 1: return aq < ref;
                case 2: return aq == ref;
                case 3: return aq <= ref;
                case 4: return aq > ref;
                case 5: return aq != ref;
                case 6: return aq >= ref;
                default: return true;
            }
        };
        const bool t0 = cmp(ac0, (float)(s.alpha_compare & 0xFF));
        const bool t1 = cmp(ac1, (float)((s.alpha_compare >> 8) & 0xFF));
        bool pass;
        switch (logic) {
            case 0: pass = t0 && t1; break;
            case 1: pass = t0 || t1; break;
            case 2: pass = t0 != t1; break;
            default: pass = t0 == t1; break;
        }
        if (!pass) return false;
    }
    for (int k = 0; k < 4; k++) out[k] = std::clamp(rg[0][k], 0.0f, 1.0f);
    return true;
}

uint8_t unorm8(float v) {
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return 255;
    return (uint8_t)std::lround(v * 255.0f);
}

struct Vertex {
    float pos[4];
    float col[2][4];
    float uv[8][3];
};

Vertex lerp_vertex(const Vertex& a, const Vertex& b, float t) {
    Vertex r;
    for (int k = 0; k < 4; k++) r.pos[k] = a.pos[k] + (b.pos[k] - a.pos[k]) * t;
    for (int c = 0; c < 2; c++)
        for (int k = 0; k < 4; k++) r.col[c][k] = a.col[c][k] + (b.col[c][k] - a.col[c][k]) * t;
    for (int s = 0; s < 8; s++)
        for (int k = 0; k < 3; k++) r.uv[s][k] = a.uv[s][k] + (b.uv[s][k] - a.uv[s][k]) * t;
    return r;
}

float clip_plane(int pl, const Vertex& v) {
    switch (pl) {
        case 0: return v.pos[3] + v.pos[0];
        case 1: return v.pos[3] - v.pos[0];
        case 2: return v.pos[3] + v.pos[1];
        case 3: return v.pos[3] - v.pos[1];
        case 4: return v.pos[2];
        default: return v.pos[3] - v.pos[2];
    }
}

struct EfbCopyTex {
    uint32_t addr = 0;
    uint32_t width = 0, height = 0;  // texture size the game samples with (half_scale halves these)
    uint32_t img_w = 0, img_h = 0;  // pixels in rgba
    std::vector<uint8_t> rgba;
    size_t ram_len = 0;
    uint64_t ram_fp = 0;
};

class SoftwareRenderer final : public GxSink {
public:
    SoftwareRenderer() {
        color_.assign((size_t)kEfbW * kEfbH * 4, 0);
        depth_.assign((size_t)kEfbW * kEfbH, 1.0f);  // reference pending_clear starts at z=1
        white_.assign(4, 255);
        if (const char* dir = std::getenv("FEPOR_DUMP_FRAMES"); dir && *dir) {
            dump_dir_ = dir;
            dump_enabled_ = true;
            const char* ev = std::getenv("FEPOR_DUMP_EVERY");
            dump_every_ = (ev && std::atoi(ev) > 0) ? std::atoi(ev) : 1;
            std::error_code ec;
            std::filesystem::create_directories(dump_dir_, ec);
        }
    }

    void on_draw(GxDrawCall& d, const uint8_t* ram, const GxTluts& tluts) override;
    void on_copy(const GxCopyEfb& c, const uint8_t* ram, const GxTluts& tluts) override;
    void on_finish() override { hash_memo_.clear(); }  // reference clears it on SET_DRAW_DONE too
    bool peek_efb(uint32_t x, uint32_t y, bool depth, uint32_t& out) override;

private:
    TexView texture_image(const GxTextureDesc& desc, const uint8_t* ram, const GxTluts& tluts);
    void write_dump(const GxCopyEfb& c);
    void raster_pixel(int px, int py, float depth, const float c0[4], const float c1[4],
                      const float uv[8][3], const GxRenderState& s, const TexView tv[8]);
    void draw_triangle(const Vertex& a, const Vertex& b, const Vertex& c, const GxRenderState& s,
                       const TexView tv[8], bool used[8]);
    void draw_line(const Vertex& a, const Vertex& b, const GxRenderState& s, const TexView tv[8],
                   bool used[8]);
    void draw_point(const Vertex& v, const GxRenderState& s, const TexView tv[8], bool used[8]);
    void clear_tex_cache();

    std::vector<uint8_t> color_;
    std::vector<float> depth_;
    std::vector<uint8_t> white_;
    std::vector<EfbCopyTex> efb_textures_;
    std::unordered_map<uint64_t, std::vector<uint8_t>> tex_cache_;
    std::unordered_map<uint64_t, uint64_t> hash_memo_;
    size_t cache_bytes_ = 0;
    std::string dump_dir_;
    bool dump_enabled_ = false;
    int dump_every_ = 1;
    // FEPOR_DUMP_FROM: draw nothing before this frame (reaches a late scene fast).
    uint64_t dump_from_ = std::getenv("FEPOR_DUMP_FROM") ? std::strtoull(std::getenv("FEPOR_DUMP_FROM"), nullptr, 10) : 0;
    bool fog_enabled_ = !std::getenv("FEPOR_NO_FOG");
    uint64_t frame_ = 0;
    bool logged_first_ = false;
};

void SoftwareRenderer::clear_tex_cache() {
    tex_cache_.clear();
    cache_bytes_ = 0;
}

TexView SoftwareRenderer::texture_image(const GxTextureDesc& d, const uint8_t* ram,
                                        const GxTluts& tluts) {
    if (d.width == 0 || d.height == 0 || d.width > 1024 || d.height > 1024)
        return TexView{white_.data(), 1, 1};
    const uint32_t a = d.addr & 0x01FFFFFFu;
    for (size_t i = 0; i < efb_textures_.size(); i++) {
        EfbCopyTex& t = efb_textures_[i];
        if (t.addr == d.addr && t.width == d.width && t.height == d.height) {
            const uint64_t now = (a <= kRamLimit && t.ram_len <= kRamLimit - a)
                                     ? fnv1a(ram + a, t.ram_len)
                                     : 0;
            if (now == t.ram_fp) return TexView{t.rgba.data(), t.img_w, t.img_h};
            efb_textures_.erase(efb_textures_.begin() + (ptrdiff_t)i);
            break;
        }
    }
    const size_t size = image_size(d.format, d.width, d.height);
    if (a > kRamLimit || size > kRamLimit - a) return TexView{white_.data(), 1, 1};

    // palette lookup: exact TMEM offset, else nearest below it, else any loaded table
    const std::vector<uint8_t>* pal = nullptr;
    if (auto it = tluts.find(d.tlut_offset); it != tluts.end()) {
        pal = &it->second;
    } else {
        uint32_t best = 0;
        for (const auto& kv : tluts) {
            if (kv.first <= d.tlut_offset && (!pal || kv.first > best)) {
                pal = &kv.second;
                best = kv.first;
            }
        }
        if (!pal && !tluts.empty()) pal = &tluts.begin()->second;
    }
    const bool indexed = d.format >= 8 && d.format <= 10;
    const uint64_t pal_hash = (indexed && pal) ? fnv1a(pal->data(), pal->size()) : 0;

    const uint64_t memo_key = ((uint64_t)a << 32) | (uint64_t)size;
    uint64_t content;
    if (auto it = hash_memo_.find(memo_key); it != hash_memo_.end()) {
        content = it->second;
    } else {
        content = fnv1a(ram + a, size);
        hash_memo_.emplace(memo_key, content);
    }

    uint64_t key = 0xcbf29ce484222325ull;
    auto mix = [&](uint64_t v) { key = (key ^ v) * 0x100000001b3ull; };
    mix(d.addr);
    mix(d.width);
    mix(d.height);
    mix(d.format);
    mix(d.tlut_offset);
    mix(d.tlut_format);
    mix(content);
    mix(pal_hash);
    auto it = tex_cache_.find(key);
    if (it != tex_cache_.end()) return TexView{it->second.data(), d.width, d.height};
    std::vector<uint8_t> rgba;
    decode_texture(d.format, d.width, d.height, ram + a, size, indexed ? pal : nullptr,
                   d.tlut_format, rgba);
    cache_bytes_ += rgba.size();
    auto ins = tex_cache_.emplace(key, std::move(rgba));
    return TexView{ins.first->second.data(), d.width, d.height};
}

// Same formula as apply_fog() in tools/embed_shaders.py.
static void apply_fog(const GxFog& g, int px, float depth, float out[4]) {
    float ze = g.c[3] > 0.5f ? g.a[0] * depth : g.a[0] / std::max(g.a[1] - depth, 1e-9f);
    const float dx = (float)px + 0.5f - g.c[0];
    ze *= std::sqrt(1.0f + g.b[3] * dx * dx);
    float f = std::clamp(ze - g.a[2], 0.0f, 1.0f);
    const int curve = (int)g.a[3];
    if (curve > 3) {
        if (curve > 5) f = 1.0f - f;
        if (curve & 1) f *= f;
        f = std::exp2(-8.0f * f);
        if (curve < 6) f = 1.0f - f;
    }
    for (int k = 0; k < 3; k++) out[k] += (g.b[k] - out[k]) * f;
}

void SoftwareRenderer::raster_pixel(int px, int py, float depth, const float c0[4], const float c1[4],
                                    const float uv[8][3], const GxRenderState& s, const TexView tv[8]) {
    const size_t idx = (size_t)py * kEfbW + (size_t)px;
    const uint32_t zm = s.z_mode;
    if (zm & 1) {
        const float cur = depth_[idx];
        bool pass;
        switch ((zm >> 1) & 7) {
            case 0: pass = false; break;
            case 1: pass = depth < cur; break;
            case 2: pass = depth == cur; break;
            case 3: pass = depth <= cur; break;
            case 4: pass = depth > cur; break;
            case 5: pass = depth != cur; break;
            case 6: pass = depth >= cur; break;
            default: pass = true; break;
        }
        if (!pass) return;
    }
    float out[4];
    if (!eval_tev(s, c0, c1, uv, tv, out)) return;
    if (s.fog.on() && fog_enabled_) apply_fog(s.fog, px, depth, out);
    uint8_t* dst = &color_[idx * 4];
    uint32_t bm = s.blend_mode;
    if (bm & 0x800u) bm = (bm & ~0x7e0u) | 0x121u;  // V37: subtract ignores enable and factors
    if (bm & 1) {
        const float dcol[4] = {dst[0] / 255.0f, dst[1] / 255.0f, dst[2] / 255.0f, dst[3] / 255.0f};
        const uint32_t sf = (bm >> 8) & 7, df = (bm >> 5) & 7;
        const bool reverse = ((bm >> 11) & 1) != 0;
        auto fac_src = [&](int k) {
            switch (sf) {
                case 0: return 0.0f;
                case 1: return 1.0f;
                case 2: return dcol[k];
                case 3: return 1.0f - dcol[k];
                case 4: return out[3];
                case 5: return 1.0f - out[3];
                case 6: return dcol[3];
                default: return 1.0f - dcol[3];
            }
        };
        auto fac_dst = [&](int k) {
            switch (df) {
                case 0: return 0.0f;
                case 1: return 1.0f;
                case 2: return out[k];
                case 3: return 1.0f - out[k];
                case 4: return out[3];
                case 5: return 1.0f - out[3];
                case 6: return dcol[3];
                default: return 1.0f - dcol[3];
            }
        };
        uint8_t res[4] = {dst[0], dst[1], dst[2], dst[3]};
        for (int k = 0; k < 4; k++) {
            if (k < 3 && !s.color_update) continue;
            if (k == 3 && !s.alpha_update) continue;
            const float sfl = fac_src(k), dfl = fac_dst(k);
            const float r = reverse ? dcol[k] * dfl - out[k] * sfl : out[k] * sfl + dcol[k] * dfl;
            res[k] = unorm8(r);
        }
        std::memcpy(dst, res, 4);
    } else {
        if (s.color_update) {
            dst[0] = unorm8(out[0]);
            dst[1] = unorm8(out[1]);
            dst[2] = unorm8(out[2]);
        }
        if (s.alpha_update) dst[3] = unorm8(out[3]);
    }
    if ((zm >> 4) & 1) depth_[idx] = depth;
}

void SoftwareRenderer::draw_triangle(const Vertex& va, const Vertex& vb, const Vertex& vc,
                                     const GxRenderState& s, const TexView tv[8], bool used[8]) {
    Vertex poly[16], next[16];  // a clipped triangle can grow to 9 vertices
    poly[0] = va;
    poly[1] = vb;
    poly[2] = vc;
    int n = 3;
    for (int pl = 0; pl < 6 && n > 0; pl++) {
        int m = 0;
        for (int i = 0; i < n; i++) {
            const Vertex& A = poly[i];
            const Vertex& B = poly[(i + 1) % n];
            const float da = clip_plane(pl, A), db = clip_plane(pl, B);
            const bool ina = da >= 0.0f, inb = db >= 0.0f;
            if (ina && m < 16) next[m++] = A;
            if (ina != inb && m < 16) {
                const float t = da / (da - db);
                next[m++] = lerp_vertex(A, B, t);
            }
        }
        for (int i = 0; i < m; i++) poly[i] = next[i];
        n = m;
    }
    if (n < 3) return;

    struct SV {
        float x, y, z, iw;
        float col[2][4];
        float uv[8][3];
    };
    auto to_screen = [&](const Vertex& v, SV& o) -> bool {
        const float w = v.pos[3];
        if (!(w > 1e-7f)) return false;
        const float iw = 1.0f / w;
        const float nx = v.pos[0] * iw, ny = v.pos[1] * iw, nz = v.pos[2] * iw;
        o.x = s.viewport[0] + (nx * 0.5f + 0.5f) * s.viewport[2];
        o.y = s.viewport[1] + (0.5f - 0.5f * ny) * s.viewport[3];
        o.z = std::clamp(nz, 0.0f, 1.0f);
        o.iw = iw;
        std::memcpy(o.col, v.col, sizeof o.col);
        std::memcpy(o.uv, v.uv, sizeof o.uv);
        return true;
    };
    SV sv[16];
    for (int i = 0; i < n; i++)
        if (!to_screen(poly[i], sv[i])) return;

    // culling: front face is CCW in NDC (positive cross with y up)
    const float n0x = poly[0].pos[0] / poly[0].pos[3], n0y = poly[0].pos[1] / poly[0].pos[3];
    const float n1x = poly[1].pos[0] / poly[1].pos[3], n1y = poly[1].pos[1] / poly[1].pos[3];
    const float n2x = poly[2].pos[0] / poly[2].pos[3], n2y = poly[2].pos[1] / poly[2].pos[3];
    const float cross = (n1x - n0x) * (n2y - n0y) - (n2x - n0x) * (n1y - n0y);
    // wgpu determines the facing from the signed area in framebuffer coordinates; the GX
    // viewport has a negative height (Y flip), so a GX front face has a negative NDC cross.
    const bool front = cross < 0.0f;
    if (s.cull == 1 && !front) return;
    if (s.cull == 2 && front) return;

    const int sx0 = std::max(0, s.scissor[0]);
    const int sy0 = std::max(0, s.scissor[1]);
    const int sx1 = std::min(kEfbW - 1, s.scissor[0] + s.scissor[2] - 1);
    const int sy1 = std::min(kEfbH - 1, s.scissor[1] + s.scissor[3] - 1);
    if (sx0 > sx1 || sy0 > sy1) return;

    for (int t = 1; t + 1 < n; t++) {
        const SV& A = sv[0];
        const SV& B = sv[t];
        const SV& C = sv[t + 1];
        const float area = (B.x - A.x) * (C.y - A.y) - (C.x - A.x) * (B.y - A.y);
        if (!(std::fabs(area) > 1e-9f)) continue;
        const float minx = std::min({A.x, B.x, C.x}), maxx = std::max({A.x, B.x, C.x});
        const float miny = std::min({A.y, B.y, C.y}), maxy = std::max({A.y, B.y, C.y});
        int x0 = std::max(sx0, (int)std::floor(minx));
        int x1 = std::min(sx1, (int)std::ceil(maxx) - 1);
        int y0 = std::max(sy0, (int)std::floor(miny));
        int y1 = std::min(sy1, (int)std::ceil(maxy) - 1);
        if (x0 > x1 || y0 > y1) continue;
        const float inv_area = 1.0f / area;
        for (int py = y0; py <= y1; py++) {
            const float fy = (float)py + 0.5f;
            for (int px = x0; px <= x1; px++) {
                const float fx = (float)px + 0.5f;
                const float l0 = ((B.x - fx) * (C.y - fy) - (C.x - fx) * (B.y - fy)) * inv_area;
                const float l1 = ((C.x - fx) * (A.y - fy) - (A.x - fx) * (C.y - fy)) * inv_area;
                const float l2 = 1.0f - l0 - l1;
                if (l0 < -1e-6f || l1 < -1e-6f || l2 < -1e-6f) continue;
                const float depth = l0 * A.z + l1 * B.z + l2 * C.z;
                const float ws = l0 * A.iw + l1 * B.iw + l2 * C.iw;
                if (!(std::fabs(ws) > 1e-12f)) continue;
                const float iws = 1.0f / ws;
                float c0[4], c1[4], uv[8][3] = {};
                for (int k = 0; k < 4; k++) {
                    c0[k] = (l0 * A.col[0][k] * A.iw + l1 * B.col[0][k] * B.iw + l2 * C.col[0][k] * C.iw) * iws;
                    c1[k] = (l0 * A.col[1][k] * A.iw + l1 * B.col[1][k] * B.iw + l2 * C.col[1][k] * C.iw) * iws;
                }
                for (int u = 0; u < 8; u++) {
                    if (!used[u]) continue;
                    for (int k = 0; k < 3; k++)
                        uv[u][k] = (l0 * A.uv[u][k] * A.iw + l1 * B.uv[u][k] * B.iw +
                                    l2 * C.uv[u][k] * C.iw) * iws;
                }
                raster_pixel(px, py, depth, c0, c1, uv, s, tv);
            }
        }
    }
}

void SoftwareRenderer::draw_line(const Vertex& a, const Vertex& b, const GxRenderState& s,
                                 const TexView tv[8], bool used[8]) {
    // clip the segment against the six clip planes (Liang-Barsky)
    float t0 = 0.0f, t1 = 1.0f;
    bool keep = true;
    for (int pl = 0; pl < 6; pl++) {
        const float da = clip_plane(pl, a), db = clip_plane(pl, b);
        if (da < 0.0f && db < 0.0f) {
            keep = false;
            break;
        }
        if (da < 0.0f) t0 = std::max(t0, da / (da - db));
        if (db < 0.0f) t1 = std::min(t1, db / (db - da));
    }
    if (!keep || t0 > t1) return;
    const Vertex va = t0 > 0.0f ? lerp_vertex(a, b, t0) : a;
    const Vertex vb = t1 < 1.0f ? lerp_vertex(a, b, t1) : b;
    if (!(va.pos[3] > 1e-7f) || !(vb.pos[3] > 1e-7f)) return;
    const int sx0 = std::max(0, s.scissor[0]);
    const int sy0 = std::max(0, s.scissor[1]);
    const int sx1 = std::min(kEfbW - 1, s.scissor[0] + s.scissor[2] - 1);
    const int sy1 = std::min(kEfbH - 1, s.scissor[1] + s.scissor[3] - 1);
    if (sx0 > sx1 || sy0 > sy1) return;
    auto screen = [&](const Vertex& v, float out[4]) {
        const float iw = 1.0f / v.pos[3];
        const float nx = v.pos[0] * iw, ny = v.pos[1] * iw, nz = v.pos[2] * iw;
        out[0] = s.viewport[0] + (nx * 0.5f + 0.5f) * s.viewport[2];
        out[1] = s.viewport[1] + (0.5f - 0.5f * ny) * s.viewport[3];
        out[2] = std::clamp(nz, 0.0f, 1.0f);
        out[3] = iw;
    };
    float sa[4], sb[4];
    screen(va, sa);
    screen(vb, sb);
    const float dx = sb[0] - sa[0], dy = sb[1] - sa[1];
    const int steps = (int)std::ceil(std::max(std::fabs(dx), std::fabs(dy)));
    if (steps <= 0) return;
    for (int i = 0; i <= steps; i++) {
        const float t = (float)i / (float)steps;
        const int px = (int)std::floor(sa[0] + dx * t);
        const int py = (int)std::floor(sa[1] + dy * t);
        if (px < sx0 || px > sx1 || py < sy0 || py > sy1) continue;
        const float ws = (1.0f - t) * sa[3] + t * sb[3];
        if (!(std::fabs(ws) > 1e-12f)) continue;
        const float iws = 1.0f / ws;
        float c0[4], c1[4], uv[8][3] = {};
        for (int k = 0; k < 4; k++) {
            c0[k] = ((1.0f - t) * va.col[0][k] * sa[3] + t * vb.col[0][k] * sb[3]) * iws;
            c1[k] = ((1.0f - t) * va.col[1][k] * sa[3] + t * vb.col[1][k] * sb[3]) * iws;
        }
        for (int u = 0; u < 8; u++)
            if (used[u])
                for (int k = 0; k < 3; k++)
                    uv[u][k] = ((1.0f - t) * va.uv[u][k] * sa[3] + t * vb.uv[u][k] * sb[3]) * iws;
        const float depth = (1.0f - t) * sa[2] + t * sb[2];
        raster_pixel(px, py, depth, c0, c1, uv, s, tv);
    }
}

void SoftwareRenderer::draw_point(const Vertex& v, const GxRenderState& s, const TexView tv[8],
                                  bool used[8]) {
    for (int pl = 0; pl < 6; pl++)
        if (clip_plane(pl, v) < 0.0f) return;
    if (!(v.pos[3] > 1e-7f)) return;
    const float iw = 1.0f / v.pos[3];
    const float nx = v.pos[0] * iw, ny = v.pos[1] * iw, nz = v.pos[2] * iw;
    const float x = s.viewport[0] + (nx * 0.5f + 0.5f) * s.viewport[2];
    const float y = s.viewport[1] + (0.5f - 0.5f * ny) * s.viewport[3];
    const int px = (int)std::floor(x), py = (int)std::floor(y);
    if (px < 0 || px >= kEfbW || py < 0 || py >= kEfbH) return;
    if (px < s.scissor[0] || px >= s.scissor[0] + s.scissor[2] || py < s.scissor[1] ||
        py >= s.scissor[1] + s.scissor[3])
        return;
    raster_pixel(px, py, std::clamp(nz, 0.0f, 1.0f), v.col[0], v.col[1], v.uv, s, tv);
}

void SoftwareRenderer::on_draw(GxDrawCall& d, const uint8_t* ram, const GxTluts& tluts) {
    if (frame_ < dump_from_) return;
    if (cache_bytes_ > kTexCacheLimit) clear_tex_cache();
    const GxRenderState& s = d.state;
    // Texture images are keyed by texmap; UV interpolation is keyed by texcoord.
    bool used_tex[8] = {}, used_uv[8] = {};
    const uint32_t stages = std::min<uint32_t>(s.num_tev_stages, 16);
    for (uint32_t n = 0; n < stages; n++)
        if (s.tev[n].tex_enable) {
            used_tex[s.tev[n].texmap & 7] = true;
            used_uv[s.tev[n].texcoord & 7] = true;
        }
    TexView tv[8];
    for (int m = 0; m < 8; m++)
        if (used_tex[m]) tv[m] = texture_image(s.textures[m], ram, tluts);

    // the vertex stream is UNORM8 colour: quantise like the GPU's Unorm8x4 vertex format
    std::vector<Vertex> verts(d.vertices.size());
    for (size_t i = 0; i < d.vertices.size(); i++) {
        const GxVertex& src = d.vertices[i];
        Vertex& v = verts[i];
        std::memcpy(v.pos, src.pos, sizeof v.pos);
        std::memcpy(v.uv, src.uv, sizeof v.uv);
        for (int c = 0; c < 2; c++)
            for (int k = 0; k < 4; k++) {
                const float x = std::clamp(src.col[c][k], 0.0f, 1.0f);
                v.col[c][k] = (float)std::lround(x * 255.0f) / 255.0f;
            }
    }
    const size_t n = verts.size();
    switch (d.prim) {
        case GxPrim::Triangles:
            for (size_t i = 0; i + 2 < n; i += 3)
                draw_triangle(verts[i], verts[i + 1], verts[i + 2], s, tv, used_uv);
            break;
        case GxPrim::Quads:
            for (size_t q = 0; q + 3 < n; q += 4) {
                draw_triangle(verts[q], verts[q + 1], verts[q + 2], s, tv, used_uv);
                draw_triangle(verts[q], verts[q + 2], verts[q + 3], s, tv, used_uv);
            }
            break;
        case GxPrim::TriangleStrip:
            for (size_t i = 2; i < n; i++) {
                if (i % 2 == 0) draw_triangle(verts[i - 2], verts[i - 1], verts[i], s, tv, used_uv);
                else draw_triangle(verts[i - 1], verts[i - 2], verts[i], s, tv, used_uv);
            }
            break;
        case GxPrim::TriangleFan:
            for (size_t i = 2; i < n; i++)
                draw_triangle(verts[0], verts[i - 1], verts[i], s, tv, used_uv);
            break;
        case GxPrim::Lines:
            for (size_t i = 0; i + 1 < n; i += 2) draw_line(verts[i], verts[i + 1], s, tv, used_uv);
            break;
        case GxPrim::LineStrip:
            for (size_t i = 1; i < n; i++) draw_line(verts[i - 1], verts[i], s, tv, used_uv);
            break;
        case GxPrim::Points:
            for (size_t i = 0; i < n; i++) draw_point(verts[i], s, tv, used_uv);
            break;
    }
}

void SoftwareRenderer::on_copy(const GxCopyEfb& c, const uint8_t* ram, const GxTluts& tluts) {
    (void)tluts;
    if (c.to_xfb) {
        frame_ += 1;
        g_stats.game_frames += 1;
        hash_memo_.clear();
        if (!logged_first_) {
            logged_first_ = true;
            log_printf("render: first frame presented (%ux%u at %u,%u)\n", c.width, c.height, c.x,
                         c.y);
        }
        if (dump_enabled_ && frame_ % (uint64_t)dump_every_ == 0) write_dump(c);
    } else {
        const uint32_t w0 = std::min<uint32_t>(std::max<uint32_t>(c.width, 1), (uint32_t)kEfbW);
        const uint32_t h0 = std::min<uint32_t>(std::max<uint32_t>(c.height, 1), (uint32_t)kEfbH);
        const uint32_t x = std::min<uint32_t>(c.x, (uint32_t)kEfbW - 1);
        const uint32_t y = std::min<uint32_t>(c.y, (uint32_t)kEfbH - 1);
        const uint32_t w = std::min<uint32_t>(w0, (uint32_t)kEfbW - x);
        const uint32_t h = std::min<uint32_t>(h0, (uint32_t)kEfbH - y);
        EfbCopyTex t;
        t.addr = c.dest;
        t.width = c.half_scale ? w / 2 : w;
        t.height = c.half_scale ? h / 2 : h;
        t.img_w = w;
        t.img_h = h;
        t.rgba.resize((size_t)w * h * 4);
        for (uint32_t row = 0; row < h; row++) {
            const uint8_t* src = &color_[((size_t)(y + row) * kEfbW + x) * 4];
            uint8_t* dst = &t.rgba[(size_t)row * w * 4];
            std::memcpy(dst, src, (size_t)w * 4);
            if (c.format == 4) {  // RGB565 has no alpha: what the game reads back is opaque
                for (uint32_t i = 0; i < w; i++) dst[i * 4 + 3] = 255;
            }
        }
        t.ram_len = copy_image_size(c.format, t.width, t.height);
        const uint32_t a = c.dest & 0x01FFFFFFu;
        t.ram_fp = (a <= kRamLimit && t.ram_len <= kRamLimit - a) ? fnv1a(ram + a, t.ram_len) : 0;
        efb_textures_.erase(
            std::remove_if(efb_textures_.begin(), efb_textures_.end(),
                           [&](const EfbCopyTex& e) { return e.addr == c.dest; }),
            efb_textures_.end());
        efb_textures_.push_back(std::move(t));
        if (efb_textures_.size() > 64) efb_textures_.erase(efb_textures_.begin());
    }
    if (c.clear) {
        if (c.color_update || c.alpha_update) {
            const uint8_t r = c.clear_color[0], g = c.clear_color[1], b = c.clear_color[2],
                          a = c.clear_color[3];
            for (size_t i = 0; i < (size_t)kEfbW * kEfbH; i++) {
                color_[i * 4 + 0] = r;
                color_[i * 4 + 1] = g;
                color_[i * 4 + 2] = b;
                color_[i * 4 + 3] = a;
            }
        }
        if (c.z_update) {
            const float z = (float)c.clear_z / 16777215.0f;
            std::fill(depth_.begin(), depth_.end(), z);
        }
    }
}

void SoftwareRenderer::write_dump(const GxCopyEfb& c) {
    const uint32_t x = std::min<uint32_t>(c.x, (uint32_t)kEfbW - 1);
    const uint32_t y = std::min<uint32_t>(c.y, (uint32_t)kEfbH - 1);
    const uint32_t w = std::min<uint32_t>(std::clamp<uint32_t>(c.width, 1, (uint32_t)kEfbW),
                                          (uint32_t)kEfbW - x);
    const uint32_t h = std::min<uint32_t>(std::clamp<uint32_t>(c.height, 1, (uint32_t)kEfbH),
                                          (uint32_t)kEfbH - y);
    char name[64];
    std::snprintf(name, sizeof name, "frame_%05llu.ppm", (unsigned long long)frame_);
    const std::string path = dump_dir_ + "/" + name;
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        log_printf("render: cannot write %s\n", path.c_str());
        return;
    }
    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    std::vector<uint8_t> row((size_t)w * 3);
    for (uint32_t ry = 0; ry < h; ry++) {
        const uint8_t* src = &color_[((size_t)(y + ry) * kEfbW + x) * 4];
        for (uint32_t rx = 0; rx < w; rx++) {
            row[rx * 3 + 0] = src[rx * 4 + 0];
            row[rx * 3 + 1] = src[rx * 4 + 1];
            row[rx * 3 + 2] = src[rx * 4 + 2];
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
}

bool SoftwareRenderer::peek_efb(uint32_t x, uint32_t y, bool depth, uint32_t& out) {
    if (x >= (uint32_t)kEfbW || y >= (uint32_t)kEfbH) return false;
    const size_t idx = (size_t)y * kEfbW + x;
    if (depth) {
        const float d = std::clamp(depth_[idx], 0.0f, 1.0f);
        out = (uint32_t)std::lround((double)d * 16777215.0);
    } else {
        const uint8_t* p = &color_[idx * 4];
        out = (uint32_t)p[3] << 24 | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
    }
    return true;
}

}  // namespace

std::unique_ptr<GxSink> make_software_renderer() { return std::make_unique<SoftwareRenderer>(); }

}  // namespace fepor::rt
