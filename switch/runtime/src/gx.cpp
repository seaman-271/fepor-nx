// SPDX-License-Identifier: GPL-2.0-or-later
// GX write-gather-pipe decoder (phase P3): full port of
// reference/fepor-recomp/crates/gx/src/{parser,cp,bp,state,xf,vertex}.rs.
// Handles CP/XF/BP registers, display lists, TLUT loads, CPU vertex transform
// (matrices, lighting, texgen) and raises draw/copy/token/finish events with a
// render-state snapshot. Texture decode and TEV evaluation are in render.cpp
// (the software renderer sink used by the PC harness).
#include "fepor/rt.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <vector>

namespace fepor::rt {
namespace {

// BP register numbers (bp.rs).
constexpr uint32_t kGenMode = 0x00;
constexpr uint32_t kScissorTl = 0x20;
constexpr uint32_t kScissorBr = 0x21;
constexpr uint32_t kTref = 0x28;
constexpr uint32_t kZMode = 0x40;
constexpr uint32_t kBlendMode = 0x41;
constexpr uint32_t kConstantAlpha = 0x42;
constexpr uint32_t kSetDrawDone = 0x45;
constexpr uint32_t kPeToken = 0x47;
constexpr uint32_t kPeTokenInt = 0x48;
constexpr uint32_t kEfbTl = 0x49;
constexpr uint32_t kEfbWh = 0x4A;
constexpr uint32_t kEfbAddr = 0x4B;
constexpr uint32_t kEfbStride = 0x4D;
constexpr uint32_t kClearAr = 0x4F;
constexpr uint32_t kClearGb = 0x50;
constexpr uint32_t kClearZ = 0x51;
constexpr uint32_t kTriggerCopy = 0x52;
constexpr uint32_t kScissorOffset = 0x59;
constexpr uint32_t kLoadTlut0 = 0x64;
constexpr uint32_t kLoadTlut1 = 0x65;
constexpr uint32_t kTevColorEnv = 0xC0;
constexpr uint32_t kTevReg = 0xE0;
constexpr uint32_t kAlphaCompare = 0xF3;
constexpr uint32_t kTevKsel = 0xF6;

// Main memory the parser may read (MEM1 plus slack; bounds-checked like Rust's slice get()).
constexpr size_t kRamLimit = kRamSize + kRamSlack;
constexpr int kMaxListDepth = 8;
constexpr ptrdiff_t kNeedMore = -1;

uint16_t be16(const uint8_t* b) {
    return (uint16_t)((uint16_t)b[0] << 8 | (uint16_t)b[1]);
}
uint32_t be32(const uint8_t* b) {
    return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | (uint32_t)b[3];
}
float bits_float(uint32_t v) {
    float f;
    std::memcpy(&f, &v, sizeof f);
    return f;
}
// Fast big-endian scalar loads for the little-endian target.
inline uint16_t load_be16(const uint8_t* p) {
    uint16_t v;
    std::memcpy(&v, p, 2);
    return __builtin_bswap16(v);
}
inline uint32_t load_be32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}

// ---- CP registers (cp.rs)
struct Cp {
    uint32_t vcd_lo = 0, vcd_hi = 0;
    uint32_t vat_a[8] = {}, vat_b[8] = {}, vat_c[8] = {};
    uint32_t array_base[16] = {}, array_stride[16] = {};
    uint32_t mat_idx_a = 0, mat_idx_b = 0;

    void load(uint8_t reg, uint32_t value) {
        const size_t n = reg & 0x0F;
        switch (reg & 0xF0) {
            case 0x30: mat_idx_a = value; break;
            case 0x40: mat_idx_b = value; break;
            case 0x50: vcd_lo = value; break;
            case 0x60: vcd_hi = value; break;
            case 0x70: vat_a[n & 7] = value; break;
            case 0x80: vat_b[n & 7] = value; break;
            case 0x90: vat_c[n & 7] = value; break;
            case 0xA0: array_base[n] = value & 0x01FFFFFFu; break;
            case 0xB0: array_stride[n] = value & 0xFFu; break;
            default: break;
        }
    }
};

enum class Form { None, Direct, Index8, Index16 };

Form form_from_bits(uint32_t b) {
    switch (b & 3) {
        case 0: return Form::None;
        case 1: return Form::Direct;
        case 2: return Form::Index8;
        default: return Form::Index16;
    }
}

enum class Comp { U8, I8, U16, I16, F32 };

Comp comp_from_bits(uint32_t b) {
    switch (b & 7) {
        case 0: return Comp::U8;
        case 1: return Comp::I8;
        case 2: return Comp::U16;
        case 3: return Comp::I16;
        default: return Comp::F32;
    }
}

size_t comp_size(Comp c) {
    switch (c) {
        case Comp::U8:
        case Comp::I8: return 1;
        case Comp::U16:
        case Comp::I16: return 2;
        default: return 4;
    }
}

enum class ColorFmt { Rgb565, Rgb888, Rgb888x, Rgba4444, Rgba6666, Rgba8888 };

ColorFmt color_from_bits(uint32_t b) {
    switch (b & 7) {
        case 0: return ColorFmt::Rgb565;
        case 1: return ColorFmt::Rgb888;
        case 2: return ColorFmt::Rgb888x;
        case 3: return ColorFmt::Rgba4444;
        case 4: return ColorFmt::Rgba6666;
        default: return ColorFmt::Rgba8888;
    }
}

size_t color_size(ColorFmt f) {
    switch (f) {
        case ColorFmt::Rgb565:
        case ColorFmt::Rgba4444: return 2;
        case ColorFmt::Rgb888:
        case ColorFmt::Rgba6666: return 3;
        default: return 4;
    }
}

struct VertexFormat {
    bool pos_mtx_idx = false;
    bool tex_mtx_idx[8] = {};
    Form pos = Form::None;
    bool pos_xyz = false;
    Comp pos_fmt = Comp::F32;
    uint32_t pos_shift = 0;
    Form normal = Form::None;
    bool normal_nbt = false;
    Comp normal_fmt = Comp::F32;
    Form color[2] = {Form::None, Form::None};
    bool color_alpha[2] = {false, false};
    ColorFmt color_fmt[2] = {ColorFmt::Rgb565, ColorFmt::Rgb565};
    Form tex[8] = {};
    bool tex_st[8] = {};
    Comp tex_fmt[8] = {};
    uint32_t tex_shift[8] = {};
};

VertexFormat make_vertex_format(const Cp& cp, size_t vat) {
    VertexFormat f;
    const uint32_t lo = cp.vcd_lo, hi = cp.vcd_hi;
    const uint32_t a = cp.vat_a[vat & 7], b = cp.vat_b[vat & 7], c = cp.vat_c[vat & 7];
    f.pos_mtx_idx = (lo & 1) != 0;
    for (int i = 0; i < 8; i++) f.tex_mtx_idx[i] = ((lo >> (1 + i)) & 1) != 0;
    f.pos = form_from_bits(lo >> 9);
    f.pos_xyz = (a & 1) != 0;
    f.pos_fmt = comp_from_bits(a >> 1);
    f.pos_shift = (a >> 4) & 31;
    f.normal = form_from_bits(lo >> 11);
    f.normal_nbt = ((a >> 9) & 1) != 0;
    f.normal_fmt = comp_from_bits(a >> 10);
    f.color[0] = form_from_bits(lo >> 13);
    f.color[1] = form_from_bits(lo >> 15);
    f.color_alpha[0] = ((a >> 13) & 1) != 0;
    f.color_alpha[1] = ((a >> 17) & 1) != 0;
    f.color_fmt[0] = color_from_bits(a >> 14);
    f.color_fmt[1] = color_from_bits(a >> 18);
    for (int i = 0; i < 8; i++) f.tex[i] = form_from_bits(hi >> (2 * i));
    f.tex_st[0] = ((a >> 21) & 1) != 0;
    f.tex_fmt[0] = comp_from_bits(a >> 22);
    f.tex_shift[0] = (a >> 25) & 31;
    static constexpr int kBFields[3][3] = {{0, 1, 4}, {9, 10, 13}, {18, 19, 22}};
    for (int i = 0; i < 3; i++) {
        f.tex_st[1 + i] = ((b >> kBFields[i][0]) & 1) != 0;
        f.tex_fmt[1 + i] = comp_from_bits(b >> kBFields[i][1]);
        f.tex_shift[1 + i] = (b >> kBFields[i][2]) & 31;
    }
    f.tex_st[4] = ((b >> 27) & 1) != 0;
    f.tex_fmt[4] = comp_from_bits(b >> 28);
    f.tex_shift[4] = c & 31;
    static constexpr int kCFields[3][3] = {{5, 6, 9}, {14, 15, 18}, {23, 24, 27}};
    for (int i = 0; i < 3; i++) {
        f.tex_st[5 + i] = ((c >> kCFields[i][0]) & 1) != 0;
        f.tex_fmt[5 + i] = comp_from_bits(c >> kCFields[i][1]);
        f.tex_shift[5 + i] = (c >> kCFields[i][2]) & 31;
    }
    return f;
}

size_t index_size(Form f) {
    return f == Form::Index8 ? 1 : f == Form::Index16 ? 2 : 0;
}

// vertex.rs vertex_size().
size_t vertex_size(const VertexFormat& f) {
    size_t n = (f.pos_mtx_idx ? 1 : 0);
    for (int i = 0; i < 8; i++)
        if (f.tex_mtx_idx[i]) n++;
    n += f.pos == Form::Direct ? (size_t)(2 + (f.pos_xyz ? 1 : 0)) * comp_size(f.pos_fmt) : index_size(f.pos);
    n += f.normal == Form::Direct ? (size_t)(3 + 6 * (f.normal_nbt ? 1 : 0)) * comp_size(f.normal_fmt)
                                  : index_size(f.normal);
    for (int c = 0; c < 2; c++)
        n += f.color[c] == Form::Direct ? color_size(f.color_fmt[c]) : index_size(f.color[c]);
    for (int t = 0; t < 8; t++)
        n += f.tex[t] == Form::Direct ? (size_t)(1 + (f.tex_st[t] ? 1 : 0)) * comp_size(f.tex_fmt[t])
                                      : index_size(f.tex[t]);
    return n;
}

// ---- XF (xf.rs): matrix memory and registers
struct Xf {
    std::vector<uint32_t> mem = std::vector<uint32_t>(0x1000, 0);
    uint32_t regs[0x60] = {};
    uint32_t version = 1;      // bumps on every XF write; keys cached vertex decode setup
    uint32_t mat_version = 1;  // bumps on matrix memory writes; keys the matrix caches

    void write(size_t addr, uint32_t value) {
        if (addr < 0x500) mat_version++;
        // Vertex decode setup only reads XF control registers (0x1000+), projection
        // regs there, and light data at 0x600..0x6FF. Matrix writes (the common
        // per-object XF update) do not invalidate it.
        if (addr >= 0x1000 || (addr >= 0x600 && addr < 0x700)) version++;
        if (addr < 0x1000) {
            mem[addr] = value;
        } else if (addr >= 0x1000 && addr < 0x1000 + 0x60) {
            regs[addr - 0x1000] = value;
        }
    }
    float f(size_t addr) const { return bits_float(mem[addr]); }
    uint32_t reg(size_t addr) const { return regs[addr - 0x1000]; }
    float regf(size_t addr) const { return bits_float(reg(addr)); }

    void pos_matrix(size_t idx, float out[3][4]) const {
        const size_t b = (idx & 0x3F) * 4;
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 4; c++) out[r][c] = f(b + (size_t)r * 4 + (size_t)c);
    }
    void normal_matrix(size_t idx, float out[3][3]) const {
        const size_t b = 0x400 + (idx & 0x1F) * 3;
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 3; c++) out[r][c] = f(b + (size_t)r * 3 + (size_t)c);
    }
    void projection(float out[4][4]) const {
        float p[6];
        for (int i = 0; i < 6; i++) p[i] = regf(0x1020 + (size_t)i);
        if (reg(0x1026) == 0) {
            const float m[4][4] = {
                {p[0], 0.0f, p[1], 0.0f},
                {0.0f, p[2], p[3], 0.0f},
                {0.0f, 0.0f, p[4], p[5]},
                {0.0f, 0.0f, -1.0f, 0.0f},
            };
            std::memcpy(out, m, sizeof m);
        } else {
            const float m[4][4] = {
                {p[0], 0.0f, 0.0f, p[1]},
                {0.0f, p[2], 0.0f, p[3]},
                {0.0f, 0.0f, p[4], p[5]},
                {0.0f, 0.0f, 0.0f, 1.0f},
            };
            std::memcpy(out, m, sizeof m);
        }
    }
    void viewport(float out[6]) const {
        const float wd = regf(0x101A), ht = regf(0x101B), zr = regf(0x101C);
        const float xo = regf(0x101D), yo = regf(0x101E), zf = regf(0x101F);
        const float cx = xo - 342.0f, cy = yo - 342.0f;
        const float far = zf / 16777215.0f;
        const float near = (zf - zr) / 16777215.0f;
        out[0] = cx - wd;
        out[1] = cy + ht;
        out[2] = 2.0f * wd;
        out[3] = -2.0f * ht;
        out[4] = near;
        out[5] = far;
    }
};

// ---- BP (bp.rs): TEV, textures, blending, depth, scissor, copy
struct Bp {
    uint32_t regs[256] = {};
    int32_t tev_regs[4][4] = {};
    uint8_t konst[4][4] = {};

    static int32_t sext11(uint32_t v) {
        uint32_t x = v & 0x7FFu;
        return (int32_t)(x & 0x400u ? x | ~0x7FFu : x);
    }

    void write(size_t reg, uint32_t value) {
        value &= 0x00FFFFFFu;
        regs[reg] = value;
        if (reg >= kTevReg && reg < kTevReg + 8) {
            const size_t i = (reg - kTevReg) / 2;
            const int32_t lo = sext11(value), hi = sext11(value >> 12);
            const bool is_konst = ((value >> 23) & 1) != 0;
            const bool second = (reg & 1) != 0;
            auto c8 = [](int32_t v) -> uint8_t { return (uint8_t)std::clamp(v, 0, 255); };
            if (is_konst) {
                if (second) {
                    konst[i][2] = c8(lo);
                    konst[i][1] = c8(hi);
                } else {
                    konst[i][0] = c8(lo);
                    konst[i][3] = c8(hi);
                }
            } else if (second) {
                tev_regs[i][2] = lo;
                tev_regs[i][1] = hi;
            } else {
                tev_regs[i][0] = lo;
                tev_regs[i][3] = hi;
            }
        }
    }

    void tex_regs(size_t map, uint32_t& mode0, uint32_t& mode1, uint32_t& img0, uint32_t& img3,
                  uint32_t& tlut) const {
        const size_t m0 = map < 4 ? 0x80 : 0xA0;
        const size_t m1 = map < 4 ? 0x84 : 0xA4;
        const size_t i0 = map < 4 ? 0x88 : 0xA8;
        const size_t i3 = map < 4 ? 0x94 : 0xB4;
        const size_t tl = map < 4 ? 0x98 : 0xB8;
        const size_t n = map & 3;
        mode0 = regs[m0 + n];
        mode1 = regs[m1 + n];
        img0 = regs[i0 + n];
        img3 = regs[i3 + n];
        tlut = regs[tl + n];
    }

    void render_state(const Xf& xf, GxRenderState& s) const {
        s.used_tex = 0;
        s.nuv = 0;
        const uint32_t gen = regs[kGenMode];
        s.num_tex_gens = gen & 15;
        s.num_colors = (gen >> 4) & 7;
        s.num_tev_stages = ((gen >> 10) & 15) + 1;
        s.cull = (uint8_t)((gen >> 14) & 3);
        std::memcpy(s.tev_regs, tev_regs, sizeof s.tev_regs);
        std::memcpy(s.konst, konst, sizeof s.konst);
        s.alpha_compare = regs[kAlphaCompare];
        s.z_mode = regs[kZMode];
        s.blend_mode = regs[kBlendMode];
        s.constant_alpha = regs[kConstantAlpha];
        s.color_update = ((regs[kBlendMode] >> 3) & 1) != 0;
        s.alpha_update = ((regs[kBlendMode] >> 4) & 1) != 0;
        xf.viewport(s.viewport);
        s.perspective = xf.reg(0x1026) == 0;
        // scissor: top-left and bottom-right are inclusive and carry a +342 bias; the offset is in units of 2
        const uint32_t tl = regs[kScissorTl], br = regs[kScissorBr];
        const uint32_t off = regs[kScissorOffset];
        const int32_t ox = (int32_t)(off & 0x1FF) * 2 - 342;
        const int32_t oy = (int32_t)((off >> 10) & 0x1FF) * 2 - 342;
        const int32_t x0 = (int32_t)((tl >> 12) & 0x7FF) - 342 - ox;
        const int32_t y0 = (int32_t)(tl & 0x7FF) - 342 - oy;
        const int32_t x1 = (int32_t)((br >> 12) & 0x7FF) - 342 - ox;
        const int32_t y1 = (int32_t)(br & 0x7FF) - 342 - oy;
        s.scissor[0] = x0;
        s.scissor[1] = y0;
        s.scissor[2] = std::max(0, x1 - x0 + 1);
        s.scissor[3] = std::max(0, y1 - y0 + 1);
        // swap tables: KSEL registers 0..7 hold table n/2 entries (even: r,g; odd: b,a)
        for (int t = 0; t < 4; t++) {
            const uint32_t even = regs[kTevKsel + 2 * t], odd = regs[kTevKsel + 2 * t + 1];
            s.swaps[t][0] = (uint8_t)(even & 3);
            s.swaps[t][1] = (uint8_t)((even >> 2) & 3);
            s.swaps[t][2] = (uint8_t)(odd & 3);
            s.swaps[t][3] = (uint8_t)((odd >> 2) & 3);
        }
        const uint32_t nstages = std::min<uint32_t>(s.num_tev_stages, 16);
        int map_tc[8];
        for (int m = 0; m < 8; m++) map_tc[m] = -1;
        for (uint32_t n = 0; n < nstages; n++) {
            const uint32_t order = regs[kTref + n / 2];
            const uint32_t ksel = regs[kTevKsel + n / 2];
            const uint32_t shift = (n & 1) == 0 ? 0 : 12;
            const uint32_t ks = (n & 1) == 0 ? (ksel >> 4) : (ksel >> 14);
            GxTevStage& st = s.tev[n];
            st.color_env = regs[kTevColorEnv + 2 * n];
            st.alpha_env = regs[kTevColorEnv + 2 * n + 1];
            st.texmap = (uint8_t)((order >> shift) & 7);
            st.texcoord = (uint8_t)((order >> (shift + 3)) & 7);
            st.tex_enable = (uint8_t)((order >> (shift + 6)) & 1);
            st.chan = (uint8_t)((order >> (shift + 7)) & 7);
            st.konst_color = (uint8_t)(ks & 31);
            st.konst_alpha = (uint8_t)((ks >> 5) & 31);
            if (st.tex_enable) {
                const int tm = st.texmap & 7;
                s.used_tex |= 1u << tm;
                if (map_tc[tm] < 0) map_tc[tm] = st.texcoord & 7;
                const uint8_t tc = (uint8_t)((st.texcoord & 7) + 1);
                if (tc > s.nuv) s.nuv = tc;
            }
        }
        s.used_tex &= 0xFFu;
        for (int m = 0; m < 8; m++) {
                // Only maps used by an active TEV stage are read by any sink.
                if ((s.used_tex & (1u << m)) == 0) continue;
                uint32_t mode0, mode1, img0, img3, tlut;
                tex_regs((size_t)m, mode0, mode1, img0, img3, tlut);
                GxTextureDesc& t = s.textures[m];
                t.uv_s = 1.0f;
                t.uv_t = 1.0f;
                t.addr = (img3 & 0x00FFFFFFu) << 5;
                t.width = (img0 & 0x3FF) + 1;
                t.height = ((img0 >> 10) & 0x3FF) + 1;
                t.format = (uint8_t)((img0 >> 20) & 15);
                t.wrap_s = (uint8_t)(mode0 & 3);
                t.wrap_t = (uint8_t)((mode0 >> 2) & 3);
                t.mag_linear = (uint8_t)((mode0 >> 4) & 1);
                // GX min filter is bits 5-7 with its linear bit in bit 7 (hardware
                // values: 0 near, 4 linear, 1/5 mip near, 2/6 mip linear).
                t.min_linear = (uint8_t)((mode0 >> 7) & 1);
                t.tlut_offset = tlut & 0x3FF;
                t.tlut_format = (uint8_t)((tlut >> 10) & 3);
                // Hardware scales S/T by (SU_TS+1) texels. The renderer samples
                // normalized coordinates, so fold any manual scale (which differs
                // from the texture size) into a per-map UV multiplier.
                const int tc = map_tc[m];
                if (tc >= 0) {
                    const uint32_t ss = regs[0x30 + 2 * tc] & 0xFFFFu;
                    const uint32_t ts = regs[0x31 + 2 * tc] & 0xFFFFu;
                    if (ss != 0 && t.width != 0 && ss != t.width - 1) t.uv_s = (float)(ss + 1) / (float)t.width;
                    if (ts != 0 && t.height != 0 && ts != t.height - 1) t.uv_t = (float)(ts + 1) / (float)t.height;
                }
            }
    }
};

// ---- vertex decode (vertex.rs)
struct Reader {
    const uint8_t* d = nullptr;
    size_t len = 0;
    size_t pos = 0;
    const uint8_t* take(size_t n, size_t& got) {
        // exec() checked avail >= 3 + count*size and one vertex consumes exactly
        // size bytes, so a read inside the vertex never passes data_len.
        const uint8_t* p = d + pos;
        pos += n;
        got = n;
        return p;
    }
    uint8_t u8() {
        size_t got = 0;
        const uint8_t* p = take(1, got);
        return got ? p[0] : 0;
    }
    size_t index(Form f) {
        if (f == Form::Index8) return u8();
        size_t got = 0;
        const uint8_t* p = take(2, got);
        return got == 2 ? (size_t)be16(p) : 0;
    }
};

float read_comp(const uint8_t* src, size_t len, size_t at, Comp c, uint32_t shift) {
    const uint32_t sh = std::min<uint32_t>(shift, 31);
    const float scale = bits_float((127u - sh) << 23);
    switch (c) {
        case Comp::U8:
            if (__builtin_expect(at + 1 <= len, 1)) return (float)src[at] * scale;
            break;
        case Comp::I8:
            if (__builtin_expect(at + 1 <= len, 1)) return (float)(int8_t)src[at] * scale;
            break;
        case Comp::U16:
            if (__builtin_expect(at + 2 <= len, 1))
                return (float)((uint16_t)src[at] << 8 | src[at + 1]) * scale;
            break;
        case Comp::I16:
            if (__builtin_expect(at + 2 <= len, 1))
                return (float)(int16_t)((uint16_t)src[at] << 8 | src[at + 1]) * scale;
            break;
        default:
            if (__builtin_expect(at + 4 <= len, 1))
                return bits_float((uint32_t)src[at] << 24 | (uint32_t)src[at + 1] << 16 |
                                  (uint32_t)src[at + 2] << 8 | (uint32_t)src[at + 3]);
            break;
    }
    auto b = [&](size_t i) -> uint8_t { return at + i < len ? src[at + i] : 0; };
    switch (c) {
        case Comp::U8: return (float)b(0) * scale;
        case Comp::I8: return (float)(int8_t)b(0) * scale;
        case Comp::U16: return (float)((uint16_t)b(0) << 8 | b(1)) * scale;
        case Comp::I16: return (float)(int16_t)((uint16_t)b(0) << 8 | b(1)) * scale;
        default: {
            const uint32_t v = (uint32_t)b(0) << 24 | (uint32_t)b(1) << 16 | (uint32_t)b(2) << 8 | b(3);
            return bits_float(v);
        }
    }
}

// Exact (float)v / (float)max values for the colour component widths, built
// with the same division so the results are bit-identical to computing it per
// channel, without a floating-point divide per component.
struct ColorTables {
    float d255[256], d63[64], d31[32], d15[16];
    ColorTables() {
        for (int i = 0; i < 256; i++) d255[i] = (float)i / 255.0f;
        for (int i = 0; i < 64; i++) d63[i] = (float)i / 63.0f;
        for (int i = 0; i < 32; i++) d31[i] = (float)i / 31.0f;
        for (int i = 0; i < 16; i++) d15[i] = (float)i / 15.0f;
    }
};
const ColorTables g_col_tab;

void decode_color(const uint8_t* src, size_t len, ColorFmt fmt, float out[4]) {
    uint8_t pad[4] = {0, 0, 0, 0};
    if (__builtin_expect(len < color_size(fmt), 0)) {
        const size_t n = std::min<size_t>(len, 4);
        std::memcpy(pad, src, n);
        src = pad;
    }
    auto bb = [&](size_t i) -> uint32_t { return src[i]; };
    switch (fmt) {
        case ColorFmt::Rgb565: {
            const uint32_t v = load_be16(src);
            out[0] = g_col_tab.d31[(v >> 11) & 31];
            out[1] = g_col_tab.d63[(v >> 5) & 63];
            out[2] = g_col_tab.d31[v & 31];
            out[3] = 1.0f;
            break;
        }
        case ColorFmt::Rgb888:
        case ColorFmt::Rgb888x:
            out[0] = g_col_tab.d255[bb(0)];
            out[1] = g_col_tab.d255[bb(1)];
            out[2] = g_col_tab.d255[bb(2)];
            out[3] = 1.0f;
            break;
        case ColorFmt::Rgba4444: {
            const uint32_t v = load_be16(src);
            out[0] = g_col_tab.d15[(v >> 12) & 15];
            out[1] = g_col_tab.d15[(v >> 8) & 15];
            out[2] = g_col_tab.d15[(v >> 4) & 15];
            out[3] = g_col_tab.d15[v & 15];
            break;
        }
        case ColorFmt::Rgba6666: {
            const uint32_t v = bb(0) << 16 | bb(1) << 8 | bb(2);
            out[0] = g_col_tab.d63[(v >> 18) & 63];
            out[1] = g_col_tab.d63[(v >> 12) & 63];
            out[2] = g_col_tab.d63[(v >> 6) & 63];
            out[3] = g_col_tab.d63[v & 63];
            break;
        }
        default: {
            const uint32_t v = load_be32(src);
            out[0] = g_col_tab.d255[(v >> 24) & 255];
            out[1] = g_col_tab.d255[(v >> 16) & 255];
            out[2] = g_col_tab.d255[(v >> 8) & 255];
            out[3] = g_col_tab.d255[v & 255];
            break;
        }
    }
}

void packed_rgba(uint32_t v, float out[4]) {
    out[0] = (float)(v >> 24) / 255.0f;
    out[1] = (float)((v >> 16) & 255) / 255.0f;
    out[2] = (float)((v >> 8) & 255) / 255.0f;
    out[3] = (float)(v & 255) / 255.0f;
}

struct Chan {
    bool vertex_colour = false;
    bool vertex_alpha = false;
    bool vertex_ambient = false;
    bool lit = false;
    uint32_t diffuse_func = 0;
    float mat[4] = {0, 0, 0, 0};
    float amb[4] = {0, 0, 0, 0};
    float lights_pos[8][3] = {};
    float lights_col[8][3] = {};
    size_t n_lights = 0;
};

struct TexGen {
    bool stq = false;
    bool abc1 = false;
    uint32_t ty = 0;
    uint32_t row = 0;
};

// XF-derived vertex decode constants. XF registers change far less often than
// draws, so this is rebuilt only when Xf::version moves.
struct DecodeSetup {
    uint32_t xf_version = 0;
    bool valid = false;
    float proj[4][4];
    float zr = 0.0f, zf = 0.0f;
    size_t num_chan = 0, num_tex = 0;
    bool lighting = false;
    bool perspective = true;
    Chan chans[2];
    TexGen texgens[8];
    // Matrix memories read per vertex (skinning switches matrix per vertex):
    // loaded on first use after a matrix write, then read directly.
    uint32_t mat_version = 0xFFFFFFFFu;
    uint64_t pm_valid = 0;
    uint64_t pm_ident = 0;  // cached matrix is exactly identity
    float pm[64][3][4];
    uint32_t nm_valid = 0;
    uint32_t nm_ident = 0;
    float nm[32][3][3];
};

void update_decode_setup(const Xf& xf, DecodeSetup& ds) {
    ds.xf_version = xf.version;
    ds.valid = true;
    xf.projection(ds.proj);
    ds.zr = xf.regf(0x101C);
    ds.zf = xf.regf(0x101F);
    ds.num_chan = (size_t)std::min<uint32_t>(xf.reg(0x1009), 2);
    ds.num_tex = (size_t)std::min<uint32_t>(xf.reg(0x103F), 8);
    ds.perspective = xf.reg(0x1026) == 0;
    for (int c = 0; c < 2; c++) {
        Chan& ch = ds.chans[c];
        ch.n_lights = 0;
        const uint32_t ctrl = xf.reg(0x100E + (size_t)c);
        const uint32_t mask = ((ctrl >> 2) & 15) | (((ctrl >> 11) & 15) << 4);
        for (int l = 0; l < 8; l++) {
            if (((mask >> l) & 1) == 0) continue;
            const size_t lb = 0x600 + (size_t)l * 16;
            float lc[4];
            packed_rgba(xf.mem[lb + 3], lc);
            ch.lights_pos[ch.n_lights][0] = xf.f(lb + 10);
            ch.lights_pos[ch.n_lights][1] = xf.f(lb + 11);
            ch.lights_pos[ch.n_lights][2] = xf.f(lb + 12);
            ch.lights_col[ch.n_lights][0] = lc[0];
            ch.lights_col[ch.n_lights][1] = lc[1];
            ch.lights_col[ch.n_lights][2] = lc[2];
            ch.n_lights++;
        }
        ch.vertex_colour = (ctrl & 1) != 0;
        ch.vertex_alpha = (xf.reg(0x1010 + (size_t)c) & 1) != 0;
        ch.vertex_ambient = ((ctrl >> 6) & 1) != 0;
        ch.lit = ((ctrl >> 1) & 1) != 0;
        ch.diffuse_func = (ctrl >> 7) & 3;
        packed_rgba(xf.reg(0x100C + (size_t)c), ch.mat);
        packed_rgba(xf.reg(0x100A + (size_t)c), ch.amb);
    }
    ds.lighting = false;
    for (size_t c = 0; c < ds.num_chan; c++)
        if (ds.chans[c].lit) ds.lighting = true;
    for (int n = 0; n < 8; n++) {
        const uint32_t info = xf.reg(0x1040 + (size_t)std::min(n, 7));
        ds.texgens[n].stq = ((info >> 1) & 1) != 0;
        ds.texgens[n].abc1 = ((info >> 2) & 1) != 0;
        ds.texgens[n].ty = (info >> 4) & 7;
        ds.texgens[n].row = (info >> 7) & 31;
    }
}

inline float comp_scale(uint32_t shift) {
    const uint32_t sh = std::min<uint32_t>(shift, 31);
    return bits_float((127u - sh) << 23);
}
inline bool fbits_is(float x, uint32_t bits) {
    uint32_t u;
    std::memcpy(&u, &x, 4);
    return u == bits;
}
// Exact identity only (+1.0 and +0.0 bit patterns, never -0.0 or NaN).
bool mat34_identity(const float m[3][4]) {
    return fbits_is(m[0][0], 0x3F800000u) && fbits_is(m[0][1], 0) && fbits_is(m[0][2], 0) &&
           fbits_is(m[0][3], 0) && fbits_is(m[1][0], 0) && fbits_is(m[1][1], 0x3F800000u) &&
           fbits_is(m[1][2], 0) && fbits_is(m[1][3], 0) && fbits_is(m[2][0], 0) &&
           fbits_is(m[2][1], 0) && fbits_is(m[2][2], 0x3F800000u) && fbits_is(m[2][3], 0);
}
bool mat33_identity(const float m[3][3]) {
    return fbits_is(m[0][0], 0x3F800000u) && fbits_is(m[0][1], 0) && fbits_is(m[0][2], 0) &&
           fbits_is(m[1][0], 0) && fbits_is(m[1][1], 0x3F800000u) && fbits_is(m[1][2], 0) &&
           fbits_is(m[2][0], 0) && fbits_is(m[2][1], 0) && fbits_is(m[2][2], 0x3F800000u);
}
inline float read_fixed(const uint8_t* src, size_t at, Comp c, float scale) {
    switch (c) {
        case Comp::U8: return (float)src[at] * scale;
        case Comp::I8: return (float)(int8_t)src[at] * scale;
        case Comp::U16: return (float)((uint16_t)src[at] << 8 | src[at + 1]) * scale;
        case Comp::I16: return (float)(int16_t)((uint16_t)src[at] << 8 | src[at + 1]) * scale;
        default:
            return bits_float((uint32_t)src[at] << 24 | (uint32_t)src[at + 1] << 16 |
                              (uint32_t)src[at + 2] << 8 | (uint32_t)src[at + 3]);
    }
}

struct AttrLoc {
    size_t off = 0, sz = 0;
};

// Inline byte layout of one vertex (fixed GX order): every present attribute
// takes its slot (direct value, or the index for an array form).
struct DecodeLayout {
    size_t size = 0;
    size_t off_pos_mtx = 0;
    size_t off_tex_mtx[8] = {};
    AttrLoc pos, nrm, col[2], tex[8];
    size_t pos_comps = 0, nrm_comps = 0;
    size_t pos_need = 0, nrm_need = 0;
    size_t col_need[2] = {}, tex_need[8] = {};
};

DecodeLayout make_layout(const VertexFormat& f) {
    DecodeLayout L;
    size_t off = 0;
    L.off_pos_mtx = off;
    if (f.pos_mtx_idx) off += 1;
    for (int i = 0; i < 8; i++) {
        L.off_tex_mtx[i] = off;
        if (f.tex_mtx_idx[i]) off += 1;
    }
    auto place = [&](Form fm, size_t elem, AttrLoc& loc) {
        loc.off = off;
        loc.sz = fm == Form::Direct ? elem : index_size(fm);
        off += loc.sz;
    };
    L.pos_comps = 2 + (f.pos_xyz ? 1 : 0);
    L.pos_need = L.pos_comps * comp_size(f.pos_fmt);
    place(f.pos, L.pos_need, L.pos);
    L.nrm_comps = 3 + 6 * (f.normal_nbt ? 1 : 0);
    L.nrm_need = L.nrm_comps * comp_size(f.normal_fmt);
    place(f.normal, L.nrm_need, L.nrm);
    for (int c = 0; c < 2; c++) {
        L.col_need[c] = color_size(f.color_fmt[c]);
        place(f.color[c], L.col_need[c], L.col[c]);
    }
    for (int t = 0; t < 8; t++) {
        L.tex_need[t] = (size_t)(1 + (f.tex_st[t] ? 1 : 0)) * comp_size(f.tex_fmt[t]);
        place(f.tex[t], L.tex_need[t], L.tex[t]);
    }
    L.size = off;
    return L;
}

struct TgPlan {
    uint8_t row, ty;
    bool abc1, stq, mtx_idx;
    size_t mtx_off, mtx_def;
};

// Per-draw decode choices that depend on the vertex format and the XF setup,
// cached until either changes.
struct DrawPlan {
    bool ch_const[2] = {false, false};
    bool ch_use_vcol[2] = {false, false};
    bool need_normal = false;  // lighting or a texgen uses the normal
    bool light_vec = false;    // a lit channel uses the diffuse term
    TgPlan tg[8] = {};
    uint32_t tc_need = 0;
    uint32_t tc_zero = 0;  // texcoords with no source attribute: keep (0, 0, 1)
    uint8_t n_texread = 0;
    uint8_t texread[8] = {};
};

DrawPlan make_draw_plan(const VertexFormat& f, const Cp& cp, const DecodeSetup& ds) {
    DrawPlan plan;
    for (int c = 0; c < 2; c++) {
        if ((size_t)c >= ds.num_chan) continue;
        const Chan& ch = ds.chans[c];
        if (!ch.lit && !ch.vertex_colour && !ch.vertex_alpha) {
            plan.ch_const[c] = true;
            continue;
        }
        const bool has_vcol = f.color[c] != Form::None;
        plan.ch_use_vcol[c] = has_vcol && (ch.vertex_colour || ch.vertex_alpha || (ch.lit && ch.vertex_ambient));
    }
    for (size_t n = 0; n < ds.num_tex; n++) {
        const TexGen& g = ds.texgens[std::min<size_t>(n, 7)];
        TgPlan& p = plan.tg[n];
        p.row = (uint8_t)g.row;
        p.ty = (uint8_t)g.ty;
        p.abc1 = g.abc1;
        p.stq = g.stq;
        p.mtx_idx = f.tex_mtx_idx[n];
        p.mtx_off = 0;  // filled by the caller (layout offset)
        p.mtx_def = n < 4 ? (size_t)((cp.mat_idx_a >> (6 + 6 * n)) & 0x3F)
                          : (size_t)((cp.mat_idx_b >> (6 * (n - 4))) & 0x3F);
        if (g.ty == 0 && g.row == 1) plan.need_normal = true;
        if (g.row >= 5 && g.row <= 12) plan.tc_need |= 1u << (g.row - 5);
    }
    for (size_t c = 0; c < ds.num_chan; c++) {
        if (ds.chans[c].lit && ds.chans[c].diffuse_func != 0) {
            plan.need_normal = true;
            plan.light_vec = true;
        }
    }
    uint32_t present = 0;
    for (int t = 0; t < 8; t++) {
        if (f.tex[t] == Form::None) continue;
        present |= 1u << t;
        if ((plan.tc_need & (1u << t)) != 0) plan.texread[plan.n_texread++] = (uint8_t)t;
    }
    plan.tc_zero = plan.tc_need & ~present;
    return plan;
}

__attribute__((noinline)) void read_i16_clamped(const uint8_t* ram, uint32_t base, uint32_t stride,
                                                uint32_t idx, uint32_t shift, size_t need, size_t n,
                                                float* dst) {
    const uint64_t at = (uint64_t)base + (uint64_t)idx * stride;
    const uint8_t* src = ram;
    size_t slen = 0;
    if (at <= kRamLimit) {
        src = ram + at;
        slen = std::min<size_t>(kRamLimit - (size_t)at, need);
    }
    for (size_t i = 0; i < n; i++) dst[i] = read_comp(src, slen, i * 2, Comp::I16, shift);
}

__attribute__((noinline)) void read_i8_clamped(const uint8_t* ram, uint32_t base, uint32_t stride,
                                               uint32_t idx, uint32_t shift, size_t need, size_t n,
                                               float* dst) {
    const uint64_t at = (uint64_t)base + (uint64_t)idx * stride;
    const uint8_t* src = ram;
    size_t slen = 0;
    if (at <= kRamLimit) {
        src = ram + at;
        slen = std::min<size_t>(kRamLimit - (size_t)at, need);
    }
    for (size_t i = 0; i < n; i++) dst[i] = read_comp(src, slen, i, Comp::I8, shift);
}

// Fast decoder for the dominant battle-draw vertex format: indexed I16
// position / normal / texcoord arrays, one lit channel (diffuse function != 0),
// a constant second channel, and five fixed-matrix texgens (tc0, tc1, position
// x3). Produces the same values as the generic loop below; any other format
// falls back to the generic decoder.
void decode_vertices_i16_fast(const VertexFormat& f, const DecodeLayout& L, const DecodeSetup& ds,
                              const Cp& cp, float pos_scale, uint32_t nrm_shift, float nrm_scale,
                              float t0_scale, float t1_scale, const uint8_t* __restrict ram,
                              const uint8_t* __restrict data, size_t count, size_t size,
                              const float (*pm)[4], bool pm_ident, const float (*nm)[3], bool nm_ident,
                              const float (*tgm[5])[4], const bool tgi[5], size_t ntex, const float c1[4],
                              std::vector<GxVertex>& __restrict out) {
    const float (&proj)[4][4] = ds.proj;
    const float zr = ds.zr, zf = ds.zf;
    const Chan& ch = ds.chans[0];
    const size_t nl = ch.n_lights;
    float amb[3], mat0[3];
    const float alpha0 = ch.mat[3];
    for (int k = 0; k < 3; k++) {
        amb[k] = ch.amb[k];
        mat0[k] = ch.mat[k];
    }
    float lpos[8][3], lcol[8][3];
    for (size_t li = 0; li < nl && li < 8; li++) {
        for (int k = 0; k < 3; k++) {
            lpos[li][k] = ch.lights_pos[li][k];
            lcol[li][k] = ch.lights_col[li][k];
        }
    }
    const uint32_t pos_base = cp.array_base[0], pos_stride = cp.array_stride[0];
    const uint32_t nrm_base = cp.array_base[1], nrm_stride = cp.array_stride[1];
    const uint32_t t0_base = cp.array_base[4], t0_stride = cp.array_stride[4];
    const uint32_t t1_base = cp.array_base[5], t1_stride = cp.array_stride[5];
    const size_t off_pos = L.pos.off, off_nrm = L.nrm.off;
    const size_t off_t0 = L.tex[0].off, off_t1 = L.tex[1].off;
    const uint32_t pos_shift = f.pos_shift, t0_shift = f.tex_shift[0], t1_shift = f.tex_shift[1];
    const float (*const tm0)[4] = tgm[0];
    const float (*const tm1)[4] = tgm[1];
    const float (*const tm2)[4] = tgm[2];
    const float (*const tm3)[4] = tgm[3];
    const float (*const tm4)[4] = tgm[4];
    const bool ti0 = tgi[0], ti1 = tgi[1], ti2 = tgi[2], ti3 = tgi[3], ti4 = tgi[4];

    for (size_t v = 0; v < count; v++) {
        const uint8_t* vb = data + v * size;
        float p[3];
        {
            const uint32_t idx = load_be16(vb + off_pos);
            const uint64_t at = (uint64_t)pos_base + (uint64_t)idx * pos_stride;
            if (__builtin_expect(at + 6 <= kRamLimit, 1)) {
                const uint8_t* s = ram + at;
                p[0] = (float)(int16_t)load_be16(s) * pos_scale;
                p[1] = (float)(int16_t)load_be16(s + 2) * pos_scale;
                p[2] = (float)(int16_t)load_be16(s + 4) * pos_scale;
            } else {
                read_i16_clamped(ram, pos_base, pos_stride, idx, pos_shift, 6, 3, p);
            }
        }
        float nrm[3];
        {
            const uint32_t idx = load_be16(vb + off_nrm);
            const uint64_t at = (uint64_t)nrm_base + (uint64_t)idx * nrm_stride;
            if (__builtin_expect(at + 3 <= kRamLimit, 1)) {
                const uint8_t* s = ram + at;
                nrm[0] = (float)(int8_t)s[0] * nrm_scale;
                nrm[1] = (float)(int8_t)s[1] * nrm_scale;
                nrm[2] = (float)(int8_t)s[2] * nrm_scale;
            } else {
                read_i8_clamped(ram, nrm_base, nrm_stride, idx, nrm_shift, 3, 3, nrm);
            }
        }
        float t0x, t0y, t1x, t1y;
        {
            const uint32_t idx = load_be16(vb + off_t0);
            const uint64_t at = (uint64_t)t0_base + (uint64_t)idx * t0_stride;
            if (__builtin_expect(at + 4 <= kRamLimit, 1)) {
                const uint8_t* s = ram + at;
                t0x = (float)(int16_t)load_be16(s) * t0_scale;
                t0y = (float)(int16_t)load_be16(s + 2) * t0_scale;
            } else {
                float tmp[2];
                read_i16_clamped(ram, t0_base, t0_stride, idx, t0_shift, 4, 2, tmp);
                t0x = tmp[0];
                t0y = tmp[1];
            }
        }
        {
            const uint32_t idx = load_be16(vb + off_t1);
            const uint64_t at = (uint64_t)t1_base + (uint64_t)idx * t1_stride;
            if (__builtin_expect(at + 4 <= kRamLimit, 1)) {
                const uint8_t* s = ram + at;
                t1x = (float)(int16_t)load_be16(s) * t1_scale;
                t1y = (float)(int16_t)load_be16(s + 2) * t1_scale;
            } else {
                float tmp[2];
                read_i16_clamped(ram, t1_base, t1_stride, idx, t1_shift, 4, 2, tmp);
                t1x = tmp[0];
                t1y = tmp[1];
            }
        }
        float view[3];
        if (pm_ident) {
            view[0] = p[0];
            view[1] = p[1];
            view[2] = p[2];
        } else {
            for (int r = 0; r < 3; r++)
                view[r] = pm[r][0] * p[0] + pm[r][1] * p[1] + pm[r][2] * p[2] + pm[r][3];
        }
        float clip[4];
        clip[0] = proj[0][0] * view[0] + 0.0f + proj[0][2] * view[2] + 0.0f;
        clip[1] = proj[1][1] * view[1] + 0.0f + proj[1][2] * view[2] + 0.0f;
        clip[2] = proj[2][2] * view[2] + 0.0f + proj[2][3];
        clip[3] = -view[2] + 0.0f;
        const float w = clip[3];
        const float ndc_z = w != 0.0f ? clip[2] / w : 0.0f;
        const float depth = std::clamp((ndc_z * zr + zf) / 16777215.0f, 0.0f, 1.0f);
        float n_view[3];
        if (nm_ident) {
            n_view[0] = nrm[0];
            n_view[1] = nrm[1];
            n_view[2] = nrm[2];
        } else {
            for (int r = 0; r < 3; r++)
                n_view[r] = nm[r][0] * nrm[0] + nm[r][1] * nrm[1] + nm[r][2] * nrm[2];
        }
        float lit[3] = {amb[0], amb[1], amb[2]};
        for (size_t li = 0; li < nl; li++) {
            float ldir[3];
            for (int k = 0; k < 3; k++) ldir[k] = lpos[li][k] - view[k];
            const float len = std::max(
                std::sqrt(ldir[0] * ldir[0] + ldir[1] * ldir[1] + ldir[2] * ldir[2]), 1e-6f);
            for (int k = 0; k < 3; k++) ldir[k] /= len;
            const float ndotl = std::max(
                0.0f, n_view[0] * ldir[0] + n_view[1] * ldir[1] + n_view[2] * ldir[2]);
            for (int k = 0; k < 3; k++) lit[k] += lcol[li][k] * ndotl;
        }
        GxVertex& vert = out[v];
        vert.pos[0] = clip[0];
        vert.pos[1] = clip[1];
        vert.pos[2] = depth * w;
        vert.pos[3] = w;
        for (int k = 0; k < 3; k++) vert.col[0][k] = std::clamp(lit[k], 0.0f, 1.0f) * mat0[k];
        vert.col[0][3] = alpha0;
        vert.col[1][0] = c1[0];
        vert.col[1][1] = c1[1];
        vert.col[1][2] = c1[2];
        vert.col[1][3] = c1[3];
        if (ti0) {
            vert.uv[0][0] = t0x;
            vert.uv[0][1] = t0y;
            vert.uv[0][2] = 1.0f;
        } else {
            const float (*m)[4] = tm0;
            vert.uv[0][0] = m[0][0] * t0x + m[0][1] * t0y + m[0][2] * 1.0f + m[0][3] * 1.0f;
            vert.uv[0][1] = m[1][0] * t0x + m[1][1] * t0y + m[1][2] * 1.0f + m[1][3] * 1.0f;
            vert.uv[0][2] = m[2][0] * t0x + m[2][1] * t0y + m[2][2] * 1.0f + m[2][3] * 1.0f;
        }
        if (ti1) {
            vert.uv[1][0] = t1x;
            vert.uv[1][1] = t1y;
            vert.uv[1][2] = 1.0f;
        } else {
            const float (*m)[4] = tm1;
            vert.uv[1][0] = m[0][0] * t1x + m[0][1] * t1y + m[0][2] * 1.0f + m[0][3] * 1.0f;
            vert.uv[1][1] = m[1][0] * t1x + m[1][1] * t1y + m[1][2] * 1.0f + m[1][3] * 1.0f;
            vert.uv[1][2] = m[2][0] * t1x + m[2][1] * t1y + m[2][2] * 1.0f + m[2][3] * 1.0f;
        }
        if (ti2) {
            vert.uv[2][0] = p[0];
            vert.uv[2][1] = p[1];
            vert.uv[2][2] = p[2];
        } else {
            const float (*m)[4] = tm2;
            vert.uv[2][0] = m[0][0] * p[0] + m[0][1] * p[1] + m[0][2] * p[2] + m[0][3] * 1.0f;
            vert.uv[2][1] = m[1][0] * p[0] + m[1][1] * p[1] + m[1][2] * p[2] + m[1][3] * 1.0f;
            vert.uv[2][2] = m[2][0] * p[0] + m[2][1] * p[1] + m[2][2] * p[2] + m[2][3] * 1.0f;
        }
        if (ti3) {
            vert.uv[3][0] = p[0];
            vert.uv[3][1] = p[1];
            vert.uv[3][2] = p[2];
        } else {
            const float (*m)[4] = tm3;
            vert.uv[3][0] = m[0][0] * p[0] + m[0][1] * p[1] + m[0][2] * p[2] + m[0][3] * 1.0f;
            vert.uv[3][1] = m[1][0] * p[0] + m[1][1] * p[1] + m[1][2] * p[2] + m[1][3] * 1.0f;
            vert.uv[3][2] = m[2][0] * p[0] + m[2][1] * p[1] + m[2][2] * p[2] + m[2][3] * 1.0f;
        }
        if (ntex > 4) {
            if (ti4) {
                vert.uv[4][0] = p[0];
                vert.uv[4][1] = p[1];
                vert.uv[4][2] = p[2];
            } else {
                const float (*m)[4] = tm4;
                vert.uv[4][0] = m[0][0] * p[0] + m[0][1] * p[1] + m[0][2] * p[2] + m[0][3] * 1.0f;
                vert.uv[4][1] = m[1][0] * p[0] + m[1][1] * p[1] + m[1][2] * p[2] + m[1][3] * 1.0f;
                vert.uv[4][2] = m[2][0] * p[0] + m[2][1] * p[1] + m[2][2] * p[2] + m[2][3] * 1.0f;
            }
        }
    }
}

// Fast decoder for the skinned lit family: per-vertex I16 position matrix
// index, indexed I16 position / normal / texcoord arrays, one lit channel, a
// constant second channel, texgen 0 = tc0 through a fixed matrix (row 5, stq
// off) and optional texgen 1 = position through a fixed matrix (row 0, abc1
// and stq on). Same values as the generic loop.
void decode_vertices_i16_skin_fast(const VertexFormat& f, const DecodeLayout& L, DecodeSetup& ds,
                                   const Xf& xf, const Cp& cp, float pos_scale, uint32_t nrm_shift,
                                   float nrm_scale, float t0_scale, const uint8_t* __restrict ram,
                                   const uint8_t* __restrict data, size_t count, size_t size,
                                   const float (*tgm[2])[4], const bool tgi[2], size_t nuv,
                                   const float c1[4], std::vector<GxVertex>& __restrict out) {
    const float (&proj)[4][4] = ds.proj;
    const float zr = ds.zr, zf = ds.zf;
    const Chan& ch = ds.chans[0];
    const size_t nl = ch.n_lights;
    float amb[3], mat0[3];
    const float alpha0 = ch.mat[3];
    for (int k = 0; k < 3; k++) {
        amb[k] = ch.amb[k];
        mat0[k] = ch.mat[k];
    }
    float lpos[8][3], lcol[8][3];
    for (size_t li = 0; li < nl && li < 8; li++) {
        for (int k = 0; k < 3; k++) {
            lpos[li][k] = ch.lights_pos[li][k];
            lcol[li][k] = ch.lights_col[li][k];
        }
    }
    const uint32_t pos_base = cp.array_base[0], pos_stride = cp.array_stride[0];
    const uint32_t nrm_base = cp.array_base[1], nrm_stride = cp.array_stride[1];
    const uint32_t t0_base = cp.array_base[4], t0_stride = cp.array_stride[4];
    const size_t off_pos = L.pos.off, off_nrm = L.nrm.off, off_t0 = L.tex[0].off;
    const size_t off_pm = L.off_pos_mtx;
    const uint32_t pos_shift = f.pos_shift, t0_shift = f.tex_shift[0];
    const float (*const tm0)[4] = tgm[0];
    const float (*const tm1)[4] = tgm[1];
    const bool ti0 = tgi[0], ti1 = tgi[1];

    for (size_t v = 0; v < count; v++) {
        const uint8_t* vb = data + v * size;
        float p[3];
        {
            const uint32_t idx = load_be16(vb + off_pos);
            const uint64_t at = (uint64_t)pos_base + (uint64_t)idx * pos_stride;
            if (__builtin_expect(at + 6 <= kRamLimit, 1)) {
                const uint8_t* s = ram + at;
                p[0] = (float)(int16_t)load_be16(s) * pos_scale;
                p[1] = (float)(int16_t)load_be16(s + 2) * pos_scale;
                p[2] = (float)(int16_t)load_be16(s + 4) * pos_scale;
            } else {
                read_i16_clamped(ram, pos_base, pos_stride, idx, pos_shift, 6, 3, p);
            }
        }
        float nrm[3];
        {
            const uint32_t idx = load_be16(vb + off_nrm);
            const uint64_t at = (uint64_t)nrm_base + (uint64_t)idx * nrm_stride;
            if (__builtin_expect(at + 3 <= kRamLimit, 1)) {
                const uint8_t* s = ram + at;
                nrm[0] = (float)(int8_t)s[0] * nrm_scale;
                nrm[1] = (float)(int8_t)s[1] * nrm_scale;
                nrm[2] = (float)(int8_t)s[2] * nrm_scale;
            } else {
                read_i8_clamped(ram, nrm_base, nrm_stride, idx, nrm_shift, 3, 3, nrm);
            }
        }
        float t0x, t0y;
        {
            const uint32_t idx = load_be16(vb + off_t0);
            const uint64_t at = (uint64_t)t0_base + (uint64_t)idx * t0_stride;
            if (__builtin_expect(at + 4 <= kRamLimit, 1)) {
                const uint8_t* s = ram + at;
                t0x = (float)(int16_t)load_be16(s) * t0_scale;
                t0y = (float)(int16_t)load_be16(s + 2) * t0_scale;
            } else {
                float tmp[2];
                read_i16_clamped(ram, t0_base, t0_stride, idx, t0_shift, 4, 2, tmp);
                t0x = tmp[0];
                t0y = tmp[1];
            }
        }
        const size_t mi = (size_t)(vb[off_pm] & 0x3F);
        const uint64_t pbit = 1ull << mi;
        if (__builtin_expect((ds.pm_valid & pbit) == 0, 0)) {
            xf.pos_matrix(mi, ds.pm[mi]);
            if (mat34_identity(ds.pm[mi])) ds.pm_ident |= pbit;
            else ds.pm_ident &= ~pbit;
            ds.pm_valid |= pbit;
        }
        const float (*pm)[4] = ds.pm[mi];
        const bool pm_ident = ((ds.pm_ident >> mi) & 1ull) != 0;
        const size_t ni = mi & 31;
        const uint32_t nbit = 1u << ni;
        if (__builtin_expect((ds.nm_valid & nbit) == 0, 0)) {
            xf.normal_matrix(mi, ds.nm[ni]);
            if (mat33_identity(ds.nm[ni])) ds.nm_ident |= nbit;
            else ds.nm_ident &= ~nbit;
            ds.nm_valid |= nbit;
        }
        const float (*nm)[3] = ds.nm[ni];
        const bool nm_ident = ((ds.nm_ident >> ni) & 1u) != 0;
        float view[3];
        if (pm_ident) {
            view[0] = p[0];
            view[1] = p[1];
            view[2] = p[2];
        } else {
            for (int r = 0; r < 3; r++)
                view[r] = pm[r][0] * p[0] + pm[r][1] * p[1] + pm[r][2] * p[2] + pm[r][3];
        }
        float clip[4];
        clip[0] = proj[0][0] * view[0] + 0.0f + proj[0][2] * view[2] + 0.0f;
        clip[1] = proj[1][1] * view[1] + 0.0f + proj[1][2] * view[2] + 0.0f;
        clip[2] = proj[2][2] * view[2] + 0.0f + proj[2][3];
        clip[3] = -view[2] + 0.0f;
        const float w = clip[3];
        const float ndc_z = w != 0.0f ? clip[2] / w : 0.0f;
        const float depth = std::clamp((ndc_z * zr + zf) / 16777215.0f, 0.0f, 1.0f);
        float n_view[3];
        if (nm_ident) {
            n_view[0] = nrm[0];
            n_view[1] = nrm[1];
            n_view[2] = nrm[2];
        } else {
            for (int r = 0; r < 3; r++)
                n_view[r] = nm[r][0] * nrm[0] + nm[r][1] * nrm[1] + nm[r][2] * nrm[2];
        }
        float lit[3] = {amb[0], amb[1], amb[2]};
        for (size_t li = 0; li < nl; li++) {
            float ldir[3];
            for (int k = 0; k < 3; k++) ldir[k] = lpos[li][k] - view[k];
            const float len = std::max(
                std::sqrt(ldir[0] * ldir[0] + ldir[1] * ldir[1] + ldir[2] * ldir[2]), 1e-6f);
            for (int k = 0; k < 3; k++) ldir[k] /= len;
            const float ndotl = std::max(
                0.0f, n_view[0] * ldir[0] + n_view[1] * ldir[1] + n_view[2] * ldir[2]);
            for (int k = 0; k < 3; k++) lit[k] += lcol[li][k] * ndotl;
        }
        GxVertex& vert = out[v];
        vert.pos[0] = clip[0];
        vert.pos[1] = clip[1];
        vert.pos[2] = depth * w;
        vert.pos[3] = w;
        for (int k = 0; k < 3; k++) vert.col[0][k] = std::clamp(lit[k], 0.0f, 1.0f) * mat0[k];
        vert.col[0][3] = alpha0;
        vert.col[1][0] = c1[0];
        vert.col[1][1] = c1[1];
        vert.col[1][2] = c1[2];
        vert.col[1][3] = c1[3];
        // texgen 0: tc0, row 5, abc1 off, stq off
        if (ti0) {
            vert.uv[0][0] = t0x;
            vert.uv[0][1] = t0y;
            vert.uv[0][2] = 1.0f;
        } else {
            const float (*m)[4] = tm0;
            vert.uv[0][0] = m[0][0] * t0x + m[0][1] * t0y + m[0][2] * 1.0f + m[0][3] * 1.0f;
            vert.uv[0][1] = m[1][0] * t0x + m[1][1] * t0y + m[1][2] * 1.0f + m[1][3] * 1.0f;
            vert.uv[0][2] = 1.0f;
        }
        if (nuv > 1) {
            // texgen 1: position, row 0, abc1 on, stq on
            if (ti1) {
                vert.uv[1][0] = p[0];
                vert.uv[1][1] = p[1];
                vert.uv[1][2] = p[2];
            } else {
                const float (*m)[4] = tm1;
                vert.uv[1][0] = m[0][0] * p[0] + m[0][1] * p[1] + m[0][2] * p[2] + m[0][3] * 1.0f;
                vert.uv[1][1] = m[1][0] * p[0] + m[1][1] * p[1] + m[1][2] * p[2] + m[1][3] * 1.0f;
                vert.uv[1][2] = m[2][0] * p[0] + m[2][1] * p[1] + m[2][2] * p[2] + m[2][3] * 1.0f;
            }
        }
    }
}

// Decode one draw's vertices into GxVertex (view-space colours, clip-space
// positions, texture coordinates): the same results as the reference decoder,
// with the per-vertex byte layout and per-draw choices computed once up front.
void decode_vertices(const VertexFormat& __restrict f, const DecodeLayout& __restrict L,
                     const DrawPlan& __restrict plan, const Cp& __restrict cp, const Xf& __restrict xf,
                     DecodeSetup& __restrict ds, const uint8_t* __restrict ram, const uint8_t* __restrict data,
                     size_t data_len, size_t count, size_t size, uint32_t nuv,
                     std::vector<GxVertex>& __restrict out) {
    if (count == 0) {
        out.clear();
        return;
    }
    if (out.size() != count) {
        out.clear();
        out.resize(count);
    }
    if (__builtin_expect(!ds.valid || ds.xf_version != xf.version, 0)) update_decode_setup(xf, ds);
    const float (&proj)[4][4] = ds.proj;
    const float zr = ds.zr, zf = ds.zf;
    const size_t num_chan = ds.num_chan;
    const size_t num_tex = ds.num_tex;
    if (nuv > 8) nuv = 8;
    const size_t tex_n = std::min(num_tex, (size_t)nuv);  // texgens the TEV stages read
    // Local copy: the matrix caches in ds are written inside the loop, so a
    // pointer into ds would reload channel fields for every vertex.
    Chan lchan[2] = {ds.chans[0], ds.chans[1]};
    const Chan* chans = lchan;
    const TexGen* texgens = ds.texgens;
    const bool lighting = ds.lighting;

    const size_t pos_comps = L.pos_comps;
    const size_t pos_need = L.pos_need;
    const size_t nrm_need = L.nrm_need;
    const size_t off_pos = L.pos.off, off_norm = L.nrm.off;
    const size_t off_col[2] = {L.col[0].off, L.col[1].off};
    const size_t off_tex[8] = {L.tex[0].off, L.tex[1].off, L.tex[2].off, L.tex[3].off,
                               L.tex[4].off, L.tex[5].off, L.tex[6].off, L.tex[7].off};
    const size_t col_need[2] = {L.col_need[0], L.col_need[1]};
    const size_t tex_need[8] = {L.tex_need[0], L.tex_need[1], L.tex_need[2], L.tex_need[3],
                                L.tex_need[4], L.tex_need[5], L.tex_need[6], L.tex_need[7]};
    (void)data_len;
    if (ds.mat_version != xf.mat_version) {
        ds.mat_version = xf.mat_version;
        ds.pm_valid = 0;
        ds.pm_ident = 0;
        ds.nm_valid = 0;
        ds.nm_ident = 0;
    }
    auto get_pm = [&](size_t idx) -> const float (*)[4] {
        idx &= 63;
        const uint64_t bit = 1ull << idx;
        if ((ds.pm_valid & bit) == 0) {
            xf.pos_matrix(idx, ds.pm[idx]);
            if (mat34_identity(ds.pm[idx])) ds.pm_ident |= bit;
            else ds.pm_ident &= ~bit;
            ds.pm_valid |= bit;
        }
        return ds.pm[idx];
    };
    auto get_nm = [&](size_t idx) -> const float (*)[3] {
        idx &= 31;
        const uint32_t bit = 1u << idx;
        if ((ds.nm_valid & bit) == 0) {
            xf.normal_matrix(idx, ds.nm[idx]);
            if (mat33_identity(ds.nm[idx])) ds.nm_ident |= bit;
            else ds.nm_ident &= ~bit;
            ds.nm_valid |= bit;
        }
        return ds.nm[idx];
    };

    const float pos_scale = comp_scale(f.pos_shift);
    const uint32_t nrm_shift = (f.normal_fmt == Comp::I8 || f.normal_fmt == Comp::U8) ? 6
                               : (f.normal_fmt == Comp::I16 || f.normal_fmt == Comp::U16) ? 14 : 0;
    const float nrm_scale = comp_scale(nrm_shift);
    float tex_scale[8];
    for (int t = 0; t < 8; t++) tex_scale[t] = comp_scale(f.tex_shift[t]);
    const Comp pos_fmt = f.pos_fmt;
    const Comp nrm_fmt = f.normal_fmt;
    const Form pos_form = f.pos, nrm_form = f.normal;
    const ColorFmt color_fmt[2] = {f.color_fmt[0], f.color_fmt[1]};
    const Comp tex_fmt[8] = {f.tex_fmt[0], f.tex_fmt[1], f.tex_fmt[2], f.tex_fmt[3],
                             f.tex_fmt[4], f.tex_fmt[5], f.tex_fmt[6], f.tex_fmt[7]};
    const bool tex_st[8] = {f.tex_st[0], f.tex_st[1], f.tex_st[2], f.tex_st[3],
                            f.tex_st[4], f.tex_st[5], f.tex_st[6], f.tex_st[7]};

    // Source bytes of one attribute: inline in the vertex, or the indexed
    // element of the CP array (clamped to main memory like the reference).
    auto read_attr = [&](Form fm, const uint8_t* vb, size_t in_off, size_t need, size_t arr_n,
                         const uint8_t*& src, size_t& slen) {
        if (fm == Form::Direct) {
            src = vb + in_off;
            slen = need;
        } else {
            const size_t idx = fm == Form::Index8 ? (size_t)vb[in_off] : (size_t)load_be16(vb + in_off);
            const uint64_t at = (uint64_t)cp.array_base[arr_n] + (uint64_t)idx * cp.array_stride[arr_n];
            if (at > kRamLimit) {
                src = ram;
                slen = 0;
            } else {
                src = ram + at;
                slen = std::min<size_t>(kRamLimit - (size_t)at, need);
            }
        }
    };

    // Convert n components of one attribute with the component-format switch
    // hoisted out of the component loop and one bounds check for the whole
    // element (the reference reads per component and clamps at the end).
    auto read_vals = [&](const uint8_t* src, size_t slen, Comp c, uint32_t shift, float scale, size_t n,
                         float* dst) {
        const size_t csz = comp_size(c);
        if (__builtin_expect(slen >= n * csz, 1)) {
            switch (c) {
                case Comp::U8:
                    for (size_t i = 0; i < n; i++) dst[i] = (float)src[i] * scale;
                    return;
                case Comp::I8:
                    for (size_t i = 0; i < n; i++) dst[i] = (float)(int8_t)src[i] * scale;
                    return;
                case Comp::U16:
                    for (size_t i = 0; i < n; i++) dst[i] = (float)load_be16(src + 2 * i) * scale;
                    return;
                case Comp::I16:
                    for (size_t i = 0; i < n; i++) dst[i] = (float)(int16_t)load_be16(src + 2 * i) * scale;
                    return;
                default:
                    for (size_t i = 0; i < n; i++) dst[i] = bits_float(load_be32(src + 4 * i));
                    return;
            }
        }
        for (size_t i = 0; i < n; i++) dst[i] = read_comp(src, slen, i * csz, c, shift);
    };

    const bool ch_const[2] = {plan.ch_const[0], plan.ch_const[1]};
    const bool ch_use_vcol[2] = {plan.ch_use_vcol[0], plan.ch_use_vcol[1]};
    const TgPlan* tg = plan.tg;
    const uint32_t tc_zero = plan.tc_zero;
    (void)num_chan;
    (void)texgens;
    (void)chans;

    const size_t fixed_pm = (size_t)(cp.mat_idx_a & 0x3F);
    // Matrices that do not vary per vertex are fetched once per draw.
    const bool pos_var = f.pos_mtx_idx;
    const float (*pm_fixed)[4] = pos_var ? nullptr : get_pm(fixed_pm);
    const bool pm_fixed_ident = !pos_var && ((ds.pm_ident >> fixed_pm) & 1ull) != 0;
    const float (*nm_fixed)[3] = (lighting && !pos_var) ? get_nm(fixed_pm) : nullptr;
    const bool nm_fixed_ident = lighting && !pos_var && ((ds.nm_ident >> (fixed_pm & 31)) & 1u) != 0;
    const float (*tg_fixed[8])[4] = {};
    bool tg_ident[8] = {};
    for (size_t n = 0; n < tex_n; n++) {
        if (!tg[n].mtx_idx && tg[n].ty == 0) {
            const size_t midx = tg[n].mtx_def & 63;
            tg_fixed[n] = get_pm(midx);
            tg_ident[n] = ((ds.pm_ident >> midx) & 1ull) != 0;
        }
    }
    float chan_const[2][4];
    bool chan_const_out[2];
    for (int c = 0; c < 2; c++) {
        if ((size_t)c >= num_chan) {
            chan_const[c][0] = chan_const[c][1] = chan_const[c][2] = chan_const[c][3] = 1.0f;
            chan_const_out[c] = true;
        } else if (ch_const[c]) {
            for (int k = 0; k < 4; k++) chan_const[c][k] = chans[c].mat[k];
            chan_const_out[c] = true;
        } else {
            chan_const_out[c] = false;
        }
    }

    // Constant-light contribution for channels that add all light colours
    // without a per-vertex angle term (diffuse function 0, fixed ambient):
    // same additions in the same order as the per-vertex loop below.
    float chan_lit_static[2][3] = {};
    bool chan_lit_static_ok[2] = {false, false};
    for (int c = 0; c < 2; c++) {
        const Chan& ch = lchan[c];
        if (!ch.lit || ch.diffuse_func != 0 || ch.vertex_ambient) continue;
        for (int k = 0; k < 3; k++) {
            float acc = ch.amb[k];
            for (size_t li = 0; li < ch.n_lights; li++) acc += ch.lights_col[li][k];
            chan_lit_static[c][k] = acc;
        }
        chan_lit_static_ok[c] = true;
    }

    const bool chan_ok = num_chan >= 1 && !chan_const_out[0] && chan_const_out[1] && lchan[0].lit &&
                         lchan[0].diffuse_func != 0 && !lchan[0].vertex_colour &&
                         !lchan[0].vertex_alpha && !lchan[0].vertex_ambient;
    const bool no_vcol = f.color[0] == Form::None && f.color[1] == Form::None;
    const bool posi16 = f.pos_xyz && f.pos == Form::Index16 && f.pos_fmt == Comp::I16 && pos_comps == 3 &&
                        f.normal == Form::Index16 && f.normal_fmt == Comp::I8 && !f.normal_nbt &&
                        plan.need_normal && no_vcol && ds.perspective && plan.tc_zero == 0;
    bool fast_i16 = false;
    if (posi16 && !f.pos_mtx_idx && (nuv == 4 || nuv == 5) && num_tex == nuv && chan_ok &&
        plan.n_texread == 2 && plan.texread[0] == 0 && plan.texread[1] == 1 &&
        f.tex[0] == Form::Index16 && f.tex[1] == Form::Index16 && tex_fmt[0] == Comp::I16 &&
        tex_fmt[1] == Comp::I16 && tex_st[0] && tex_st[1] && tg[0].row == 5 && tg[1].row == 6 &&
        tg[0].ty == 0 && tg[1].ty == 0 && !tg[0].abc1 && !tg[1].abc1 && tg[0].stq && tg[1].stq &&
        !tg[0].mtx_idx && !tg[1].mtx_idx) {
        fast_i16 = true;
        for (size_t n = 2; n < nuv; n++)
            if (tg[n].row != 0 || tg[n].ty != 0 || !tg[n].abc1 || !tg[n].stq || tg[n].mtx_idx)
                fast_i16 = false;
    }
    if (fast_i16) {
        const float (*tgm[5])[4] = {tg_fixed[0], tg_fixed[1], tg_fixed[2], tg_fixed[3], tg_fixed[4]};
        const bool tgi[5] = {tg_ident[0], tg_ident[1], tg_ident[2], tg_ident[3], tg_ident[4]};
        decode_vertices_i16_fast(f, L, ds, cp, pos_scale, nrm_shift, nrm_scale, tex_scale[0], tex_scale[1], ram,
                                 data, count, size, pm_fixed, pm_fixed_ident, nm_fixed, nm_fixed_ident, tgm, tgi,
                                 nuv, chan_const[1], out);
        return;
    }
    if (posi16 && f.pos_mtx_idx && (nuv == 1 || nuv == 2) && num_tex == nuv && chan_ok &&
        plan.n_texread == 1 && plan.texread[0] == 0 && f.tex[0] == Form::Index16 &&
        tex_fmt[0] == Comp::I16 && tex_st[0] && tg[0].row == 5 && tg[0].ty == 0 && !tg[0].abc1 &&
        !tg[0].stq && !tg[0].mtx_idx &&
        (nuv == 1 || (tg[1].row == 0 && tg[1].ty == 0 && tg[1].abc1 && tg[1].stq && !tg[1].mtx_idx))) {
        const float (*tgm[2])[4] = {tg_fixed[0], tg_fixed[1]};
        const bool tgi[2] = {tg_ident[0], tg_ident[1]};
        decode_vertices_i16_skin_fast(f, L, ds, xf, cp, pos_scale, nrm_shift, nrm_scale, tex_scale[0], ram, data,
                                      count, size, tgm, tgi, nuv, chan_const[1], out);
        return;
    }
    for (size_t v = 0; v < count; v++) {
        const uint8_t* vb = data + v * size;
        const size_t pos_mtx = pos_var ? (size_t)(vb[L.off_pos_mtx] & 0x3F) : fixed_pm;

        float p[3];
        if (pos_form == Form::Direct && pos_fmt == Comp::F32 && pos_comps == 3) {
            // Common GX layout: three big-endian floats inline in the vertex.
            p[0] = bits_float(load_be32(vb + off_pos));
            p[1] = bits_float(load_be32(vb + off_pos + 4));
            p[2] = bits_float(load_be32(vb + off_pos + 8));
        } else if (pos_form != Form::None) {
            const uint8_t* src;
            size_t slen;
            read_attr(pos_form, vb, off_pos, pos_need, 0, src, slen);
            read_vals(src, slen, pos_fmt, f.pos_shift, pos_scale, pos_comps, p);
            if (pos_comps < 3) p[2] = 0.0f;
        } else {
            p[0] = p[1] = p[2] = 0.0f;
        }
        float nrm[3];
        if (nrm_form != Form::None && plan.need_normal) {
            if (nrm_form == Form::Direct && nrm_fmt == Comp::F32) {
                nrm[0] = bits_float(load_be32(vb + off_norm));
                nrm[1] = bits_float(load_be32(vb + off_norm + 4));
                nrm[2] = bits_float(load_be32(vb + off_norm + 8));
            } else {
                const uint8_t* src;
                size_t slen;
                read_attr(nrm_form, vb, off_norm, nrm_need, 1, src, slen);
                read_vals(src, slen, nrm_fmt, nrm_shift, nrm_scale, 3, nrm);
            }
        } else {
            nrm[0] = nrm[1] = nrm[2] = 0.0f;
        }
        float vcol[2][4];
        bool have_vcol[2] = {false, false};
        for (int c = 0; c < 2; c++) {
            if (!ch_use_vcol[c]) continue;
            const Form cf = f.color[c];
            if (cf == Form::Direct) {
                decode_color(vb + off_col[c], col_need[c], color_fmt[c], vcol[c]);
            } else {
                const uint8_t* src;
                size_t slen;
                read_attr(cf, vb, off_col[c], col_need[c], 2 + (size_t)c, src, slen);
                decode_color(src, slen, color_fmt[c], vcol[c]);
            }
            have_vcol[c] = true;
        }
        float tc[8][3];
        for (uint32_t m = tc_zero; m != 0; m &= m - 1) {
            const int t = __builtin_ctz(m);
            tc[t][0] = 0.0f;
            tc[t][1] = 0.0f;
            tc[t][2] = 1.0f;
        }
        for (int ti = 0; ti < plan.n_texread; ti++) {
            const int t = plan.texread[ti];
            if (f.tex[t] == Form::Direct && tex_fmt[t] == Comp::F32) {
                tc[t][0] = bits_float(load_be32(vb + off_tex[t]));
                tc[t][1] = tex_st[t] ? bits_float(load_be32(vb + off_tex[t] + 4)) : 0.0f;
                tc[t][2] = 1.0f;
                continue;
            }
            const uint8_t* src;
            size_t slen;
            read_attr(f.tex[t], vb, off_tex[t], tex_need[t], 4 + (size_t)t, src, slen);
            if (tex_st[t]) {
                read_vals(src, slen, tex_fmt[t], f.tex_shift[t], tex_scale[t], 2, tc[t]);
                tc[t][2] = 1.0f;
            } else {
                read_vals(src, slen, tex_fmt[t], f.tex_shift[t], tex_scale[t], 1, tc[t]);
                tc[t][1] = 0.0f;
                tc[t][2] = 1.0f;
            }
        }

        const float (*pm)[4] = pos_var ? get_pm(pos_mtx) : pm_fixed;
        const bool pm_ident = pos_var ? (((ds.pm_ident >> pos_mtx) & 1ull) != 0) : pm_fixed_ident;
        float view[3];
        if (pm_ident) {
            view[0] = p[0];
            view[1] = p[1];
            view[2] = p[2];
        } else {
            for (int r = 0; r < 3; r++)
                view[r] = pm[r][0] * p[0] + pm[r][1] * p[1] + pm[r][2] * p[2] + pm[r][3];
        }
        float clip[4];
        if (ds.perspective) {
            clip[0] = proj[0][0] * view[0] + 0.0f + proj[0][2] * view[2] + 0.0f;
            clip[1] = proj[1][1] * view[1] + 0.0f + proj[1][2] * view[2] + 0.0f;
            clip[2] = proj[2][2] * view[2] + 0.0f + proj[2][3];
            clip[3] = -view[2] + 0.0f;
        } else {
            clip[0] = proj[0][0] * view[0] + 0.0f + proj[0][3];
            clip[1] = proj[1][1] * view[1] + 0.0f + proj[1][3];
            clip[2] = proj[2][2] * view[2] + 0.0f + proj[2][3];
            clip[3] = proj[3][3] + 0.0f;
        }
        const float w = clip[3];
        const float ndc_z = w != 0.0f ? clip[2] / w : 0.0f;
        const float depth = std::clamp((ndc_z * zr + zf) / 16777215.0f, 0.0f, 1.0f);
        float n_view[3] = {0, 0, 0};
        if (lighting && plan.light_vec) {
            bool nm_ident = nm_fixed_ident;
            const float (*nm)[3] = nm_fixed;
            if (pos_var) {
                const size_t ni = pos_mtx & 31;
                nm_ident = ((ds.nm_ident >> ni) & 1u) != 0;
                if (!nm_ident) nm = get_nm(pos_mtx);
            }
            if (nm_ident) {
                n_view[0] = nrm[0];
                n_view[1] = nrm[1];
                n_view[2] = nrm[2];
            } else {
                for (int r = 0; r < 3; r++)
                    n_view[r] = nm[r][0] * nrm[0] + nm[r][1] * nrm[1] + nm[r][2] * nrm[2];
            }
        }
        GxVertex& vert = out[v];
        vert.pos[0] = clip[0];
        vert.pos[1] = clip[1];
        vert.pos[2] = depth * w;
        vert.pos[3] = w;
        for (int c = 0; c < 2; c++) {
            if (chan_const_out[c]) {
                vert.col[c][0] = chan_const[c][0];
                vert.col[c][1] = chan_const[c][1];
                vert.col[c][2] = chan_const[c][2];
                vert.col[c][3] = chan_const[c][3];
                continue;
            }
            const Chan& ch = chans[c];
            float base_rgb[3];
            if (ch.vertex_colour) {
                if (have_vcol[c]) {
                    base_rgb[0] = vcol[c][0];
                    base_rgb[1] = vcol[c][1];
                    base_rgb[2] = vcol[c][2];
                } else {
                    for (int k = 0; k < 3; k++) base_rgb[k] = ch.mat[k];
                }
            } else {
                for (int k = 0; k < 3; k++) base_rgb[k] = ch.mat[k];
            }
            float alpha;
            if (ch.vertex_alpha) alpha = have_vcol[c] ? vcol[c][3] : ch.mat[3];
            else alpha = ch.mat[3];
            float rgb[3] = {base_rgb[0], base_rgb[1], base_rgb[2]};
            if (ch.lit) {
                float lit[3];
                if (chan_lit_static_ok[c]) {
                    lit[0] = chan_lit_static[c][0];
                    lit[1] = chan_lit_static[c][1];
                    lit[2] = chan_lit_static[c][2];
                } else {
                    if (ch.vertex_ambient) {
                        if (have_vcol[c]) {
                            lit[0] = vcol[c][0];
                            lit[1] = vcol[c][1];
                            lit[2] = vcol[c][2];
                        } else {
                            lit[0] = ch.amb[0];
                            lit[1] = ch.amb[1];
                            lit[2] = ch.amb[2];
                        }
                    } else {
                        lit[0] = ch.amb[0];
                        lit[1] = ch.amb[1];
                        lit[2] = ch.amb[2];
                    }
                    if (ch.diffuse_func == 0) {
                        for (size_t li = 0; li < ch.n_lights; li++)
                            for (int k = 0; k < 3; k++) lit[k] += ch.lights_col[li][k];
                    } else {
                        for (size_t li = 0; li < ch.n_lights; li++) {
                            float ldir[3];
                            for (int k = 0; k < 3; k++) ldir[k] = ch.lights_pos[li][k] - view[k];
                            const float len = std::max(
                                std::sqrt(ldir[0] * ldir[0] + ldir[1] * ldir[1] + ldir[2] * ldir[2]), 1e-6f);
                            for (int k = 0; k < 3; k++) ldir[k] /= len;
                            const float ndotl = std::max(
                                0.0f, n_view[0] * ldir[0] + n_view[1] * ldir[1] + n_view[2] * ldir[2]);
                            for (int k = 0; k < 3; k++) lit[k] += ch.lights_col[li][k] * ndotl;
                        }
                    }
                }
                for (int k = 0; k < 3; k++) rgb[k] = std::clamp(lit[k], 0.0f, 1.0f) * base_rgb[k];
            }
            vert.col[c][0] = rgb[0];
            vert.col[c][1] = rgb[1];
            vert.col[c][2] = rgb[2];
            vert.col[c][3] = alpha;
        }
        for (size_t n = 0; n < tex_n; n++) {
            const TgPlan& g = tg[n];
            float src[3] = {0, 0, 0};
            if (g.row == 0) {
                src[0] = p[0];
                src[1] = p[1];
                src[2] = p[2];
            } else if (g.row == 1) {
                src[0] = nrm[0];
                src[1] = nrm[1];
                src[2] = nrm[2];
            } else if (g.row == 2) {
                src[0] = vert.col[0][0];
                src[1] = vert.col[0][1];
                src[2] = vert.col[0][2];
            } else if (g.row >= 5 && g.row <= 12) {
                const size_t s = g.row - 5;
                src[0] = tc[s][0];
                src[1] = tc[s][1];
                src[2] = tc[s][2];
            }
            if (g.ty != 0) {
                vert.uv[n][0] = src[0];
                vert.uv[n][1] = src[1];
                vert.uv[n][2] = 1.0f;
                continue;
            }
            const float input[4] = {src[0], src[1], g.abc1 ? src[2] : 1.0f, 1.0f};
            bool ident;
            const float (*m)[4];
            if (g.mtx_idx) {
                const size_t mi = (size_t)(vb[g.mtx_off] & 0x3F);
                ident = ((ds.pm_ident >> mi) & 1ull) != 0;
                m = ident ? nullptr : get_pm(mi);
            } else {
                ident = tg_ident[n];
                m = tg_fixed[n];
            }
            if (ident) {
                vert.uv[n][0] = input[0];
                vert.uv[n][1] = input[1];
                vert.uv[n][2] = g.stq ? input[2] : 1.0f;
                continue;
            }
            const float s = m[0][0] * input[0] + m[0][1] * input[1] + m[0][2] * input[2] + m[0][3] * input[3];
            const float t = m[1][0] * input[0] + m[1][1] * input[1] + m[1][2] * input[2] + m[1][3] * input[3];
            const float q = g.stq
                                ? m[2][0] * input[0] + m[2][1] * input[1] + m[2][2] * input[2] + m[2][3] * input[3]
                                : 1.0f;
            vert.uv[n][0] = s;
            vert.uv[n][1] = t;
            vert.uv[n][2] = q;
        }
        for (size_t n = tex_n; n < nuv; n++) {
            vert.uv[n][0] = 0.0f;
            vert.uv[n][1] = 0.0f;
            vert.uv[n][2] = 1.0f;
        }
    }
}

}  // namespace

struct Gx::Impl {
    struct FmtEntry {
        uint32_t lo = 0, hi = 0, a = 0, b = 0, c = 0;
        bool valid = false;
        VertexFormat f;
        DecodeLayout layout;
        DrawPlan plan;
        uint32_t plan_xf = 0, plan_mat_a = 0, plan_mat_b = 0;
        bool plan_valid = false;
        size_t size = 0;
    };
    Cp cp;
    Xf xf;
    Bp bp;
    GxTluts tluts;
    std::vector<uint8_t> buf;
    std::vector<GxVertex> verts;  // reused vertex buffer (keeps its capacity)
    GxDrawCall draw;              // reused draw call (state + vertex buffer)
    FmtEntry fmt_cache[8];        // VAT format cache, keyed by the CP registers it reads
    DecodeSetup dec;              // XF-derived vertex decode constants (cached until XF changes)
    bool state_dirty = true;      // BP/XF display state changed since the last draw
    uint32_t tlut_serial = 0;     // bumped on every TLUT load (palette hash cache key)
    uint32_t state_serial = 0;    // identifies the last GxRenderState built into draw.state
    bool lost = false;
    size_t zero_run = 0;
};

namespace {

void bp_write(Gx::Impl& s, GxStats& stats, uint32_t reg, uint32_t value, const uint8_t* ram,
              GxSink* sink) {
    const uint32_t v = value & 0x00FFFFFFu;
    reg &= 0xFFu;
    // Games often rewrite the same BP values before every draw of a model; an
    // unchanged register does not make the render state stale.
    const bool changed = s.bp.regs[reg] != v;
    s.bp.write(reg, v);
    if (changed) s.state_dirty = true;
    switch (reg) {
        case kTriggerCopy: {
            stats.copies += 1;
            const uint32_t* r = s.bp.regs;
            const uint32_t tl = r[kEfbTl], wh = r[kEfbWh];
            const uint32_t ar = r[kClearAr], gb = r[kClearGb];
            const uint32_t f = (v >> 3) & 15;
            GxCopyEfb c;
            c.x = tl & 0x3FF;
            c.y = (tl >> 10) & 0x3FF;
            c.width = (wh & 0x3FF) + 1;
            c.height = ((wh >> 10) & 0x3FF) + 1;
            c.dest = r[kEfbAddr] << 5;
            c.stride = (r[kEfbStride] & 0x3FF) << 5;
            c.to_xfb = ((v >> 14) & 1) != 0;
            c.clear = ((v >> 11) & 1) != 0;
            c.clear_color[0] = (uint8_t)(ar & 255);
            c.clear_color[1] = (uint8_t)((gb >> 8) & 255);
            c.clear_color[2] = (uint8_t)(gb & 255);
            c.clear_color[3] = (uint8_t)((ar >> 8) & 255);
            c.clear_z = r[kClearZ];
            c.half_scale = ((v >> 9) & 1) != 0;
            c.format = (uint8_t)(f / 2 + (f & 1) * 8);
            c.intensity = (uint8_t)((v >> 15) & 1);
            c.color_update = ((r[kBlendMode] >> 3) & 1) != 0;
            c.alpha_update = ((r[kBlendMode] >> 4) & 1) != 0;
            c.z_update = ((r[kZMode] >> 4) & 1) != 0;
            if (sink) sink->on_copy(c, ram, s.tluts);
            break;
        }
        case kSetDrawDone:
            if (sink) sink->on_finish();
            break;
        case kPeToken:
        case kPeTokenInt:
            if (sink) sink->on_token((uint16_t)(v & 0xFFFFu));
            break;
        case kLoadTlut1: {
            s.tlut_serial++;
            // main memory is mirrored every 32 MiB: the register has junk bits above the address
            const size_t src = (((s.bp.regs[kLoadTlut0] & 0x00FFFFFFu) << 5) & 0x01FFFFFFu);
            const size_t tmem = v & 0x3FFu;
            const size_t count = (v >> 10) & 0x7FFu;
            if (src <= kRamLimit && count * 32 <= kRamLimit - src) {
                s.tluts[tmem] = std::vector<uint8_t>(ram + src, ram + src + count * 32);
            }
            break;
        }
        default:
            break;
    }
}

// Run one command at d[0..avail). Returns bytes consumed, or kNeedMore when the
// command continues past the data present (a burst boundary or a truncated list).
ptrdiff_t exec(Gx::Impl& s, GxStats& stats, const uint8_t* d, size_t avail, const uint8_t* ram,
               GxSink* sink, int depth) {
    const uint8_t op = d[0];
    if (s.lost) {
        // GXFlush pads the pipe to 32 bytes with zeros: a run of them is where the game's commands start again.
        if (op == 0) {
            s.zero_run += 1;
            if (s.zero_run >= 8) {
                s.lost = false;
                s.zero_run = 0;
            }
        } else {
            s.zero_run = 0;
        }
        return 1;
    }
    switch (op) {
        // NOP, the "reset" and metrics opcodes, and vertex cache invalidation.
        case 0x00:
        case 0x01:
        case 0x44:
        case 0x48:
            return 1;
        case 0x08: {  // CP register load
            if (avail < 6) return kNeedMore;
            s.cp.load(d[1], be32(d + 2));
            return 6;
        }
        case 0x10: {  // XF register load
            if (avail < 5) return kNeedMore;
            const uint32_t h = be32(d + 1);
            const size_t count = (size_t)(((h >> 16) & 0xF) + 1);
            const size_t addr = h & 0xFFFF;
            if (avail < 5 + 4 * count) return kNeedMore;
            for (size_t i = 0; i < count; i++) s.xf.write(addr + i, be32(d + 5 + 4 * i));
            if (addr + count > 0x1000) s.state_dirty = true;  // XF registers feed the render state
            return (ptrdiff_t)(5 + 4 * count);
        }
        case 0x20:
        case 0x28:
        case 0x30:
        case 0x38: {  // indexed XF load
            if (avail < 5) return kNeedMore;
            const uint32_t v = be32(d + 1);
            const size_t index = v >> 16;
            const size_t count = (size_t)(((v >> 12) & 15) + 1);
            const size_t addr = v & 0xFFF;
            const size_t n = 12 + (size_t)(op - 0x20) / 8;
            const uint64_t base =
                (uint64_t)s.cp.array_base[n] + (uint64_t)index * s.cp.array_stride[n];
            for (size_t i = 0; i < count; i++) {
                const uint64_t at = base + 4 * i;
                if (at + 4 <= kRamLimit) s.xf.write(addr + i, be32(ram + at));
            }
            if (addr + count > 0x1000) s.state_dirty = true;
            return 5;
        }
        case 0x40: {  // display list in main memory
            if (avail < 9) return kNeedMore;
            const size_t addr = (size_t)(be32(d + 1) & 0x01FFFFFFu);
            const size_t size = (size_t)be32(d + 5);
            if (depth < kMaxListDepth && addr <= kRamLimit && size <= kRamLimit - addr) {
                const uint8_t* list = ram + addr;
                size_t pos = 0;
                while (pos < size) {
                    const ptrdiff_t n = exec(s, stats, list + pos, size - pos, ram, sink, depth + 1);
                    if (n == kNeedMore) break;  // a truncated list
                    pos += (size_t)n;
                }
            }
            // A list is self-contained: what is wrong inside it does not carry over.
            s.lost = false;
            s.zero_run = 0;
            return 9;
        }
        case 0x61: {  // BP register write
            if (avail < 5) return kNeedMore;
            const uint32_t v = be32(d + 1);
            bp_write(s, stats, (v >> 24) & 0xFFu, v & 0x00FFFFFFu, ram, sink);
            return 5;
        }
        default:
            break;
    }
    if (op >= 0x80 && op <= 0xBF) {  // draw: header + count vertices of the current VAT format
        if (avail < 3) return kNeedMore;
        const size_t count = be16(d + 1);
        const uint32_t vat = op & 7;
        auto& fc = s.fmt_cache[vat];
        if (__builtin_expect(!fc.valid || fc.lo != s.cp.vcd_lo || fc.hi != s.cp.vcd_hi || fc.a != s.cp.vat_a[vat] ||
                                 fc.b != s.cp.vat_b[vat] || fc.c != s.cp.vat_c[vat],
                             0)) {
            fc.f = make_vertex_format(s.cp, vat);
            fc.layout = make_layout(fc.f);
            fc.size = vertex_size(fc.f);
            fc.plan_valid = false;
            fc.lo = s.cp.vcd_lo;
            fc.hi = s.cp.vcd_hi;
            fc.a = s.cp.vat_a[vat];
            fc.b = s.cp.vat_b[vat];
            fc.c = s.cp.vat_c[vat];
            fc.valid = true;
        }
        const size_t size = fc.size;
        const size_t need = 3 + count * size;
        if (avail < need) return kNeedMore;
        GxPrim prim;
        bool valid = true;
        switch ((op >> 3) & 7) {
            case 0: prim = GxPrim::Quads; break;
            case 2: prim = GxPrim::Triangles; break;
            case 3: prim = GxPrim::TriangleStrip; break;
            case 4: prim = GxPrim::TriangleFan; break;
            case 5: prim = GxPrim::Lines; break;
            case 6: prim = GxPrim::LineStrip; break;
            case 7: prim = GxPrim::Points; break;
            default: valid = false; prim = GxPrim::Triangles; break;
        }
        if (valid) {
            GxDrawCall& draw = s.draw;
            draw.prim = prim;
            s.verts.swap(draw.vertices);
            if (!s.dec.valid || s.dec.xf_version != s.xf.version) update_decode_setup(s.xf, s.dec);
            if (!fc.plan_valid || fc.plan_xf != s.xf.version || fc.plan_mat_a != s.cp.mat_idx_a ||
                fc.plan_mat_b != s.cp.mat_idx_b) {
                fc.plan = make_draw_plan(fc.f, s.cp, s.dec);
                for (size_t n = 0; n < s.dec.num_tex && n < 8; n++) fc.plan.tg[n].mtx_off = fc.layout.off_tex_mtx[n];
                fc.plan_xf = s.xf.version;
                fc.plan_mat_a = s.cp.mat_idx_a;
                fc.plan_mat_b = s.cp.mat_idx_b;
                fc.plan_valid = true;
            }
            if (s.state_dirty) {
                s.bp.render_state(s.xf, draw.state);
                draw.state_serial = ++s.state_serial;
                s.state_dirty = false;
            }
            const uint64_t t0 = profile_ns();
            decode_vertices(fc.f, fc.layout, fc.plan, s.cp, s.xf, s.dec, ram, d + 3, count * size, count, size,
                            draw.state.nuv, draw.vertices);
            g_guest_perf.decode_ns.fetch_add(profile_ns() - t0, std::memory_order_relaxed);
            stats.draws += 1;
            stats.vertices += count;
            draw.tlut_serial = s.tlut_serial;
            if (sink) sink->on_draw(draw, ram, s.tluts);
            s.verts.swap(draw.vertices);
        }
        return (ptrdiff_t)need;
    }
    // The stream is out of step: skip to the next run of zero bytes (the game's next flush).
    stats.unknown += 1;
    if (!s.lost && stats.unknown <= 8) {
        std::fprintf(stderr,
                     "gx: command 0x%02x is not valid here; the stream is out of step, skipping to the next flush "
                     "(number %llu)\n",
                     op, (unsigned long long)stats.unknown);
    }
    s.lost = true;
    s.zero_run = 0;
    return 1;
}

}  // namespace

Gx::Gx() : impl_(new Impl()) {}
Gx::~Gx() = default;

void Gx::feed(const uint8_t* data, size_t len, const uint8_t* ram, GxSink* sink) {
    stats.bytes += len;
    Impl& s = *impl_;
    if (s.buf.empty()) {
        // Common case: the previous burst ended on a command boundary. Decode in place.
        size_t pos = 0;
        while (pos < len) {
            const ptrdiff_t n = exec(s, stats, data + pos, len - pos, ram, sink, 0);
            if (n == kNeedMore) break;
            pos += (size_t)n;
        }
        if (pos < len) s.buf.assign(data + pos, data + len);
        return;
    }
    if (len != 0) s.buf.insert(s.buf.end(), data, data + len);
    size_t pos = 0;
    while (pos < s.buf.size()) {
        const ptrdiff_t n = exec(s, stats, s.buf.data() + pos, s.buf.size() - pos, ram, sink, 0);
        if (n == kNeedMore) break;
        pos += (size_t)n;
    }
    // What is left (a command split between two bursts) moves to the front.
    if (pos == s.buf.size())
        s.buf.clear();
    else if (pos > 0)
        s.buf.erase(s.buf.begin(), s.buf.begin() + (ptrdiff_t)pos);
}

}  // namespace fepor::rt
