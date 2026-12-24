// SPDX-License-Identifier: GPL-2.0-or-later
// Native versions of hot guest routines: SDK matrix, vertex-format, fog
// and square-root code, the AX reverb and the model keyframe reader. The
// recompiled originals are kept as f_<address>_exact and still run whenever the
// input is outside what a native version handles.
//
// Registers the PowerPC ABI lets a callee destroy are not reproduced. Memory
// is, bit for bit, except in mtx_concat: one fused single-precision step can
// differ in the last bit from Gekko's double-then-single rounding in rare ties.
//
// PC builds check all of this on live game data: FEPOR_NATIVE_CHECK=<n> runs
// both versions on every n-th call and compares the whole guest memory.
#include <cmath>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#if !defined(__SWITCH__)
#include <cstdio>
#include <cstdlib>
#include <vector>
#endif

#include "fepor/port_hooks.h"
#include "fepor/ppc.h"
#include "fepor/rt.h"

#pragma clang fp contract(off)

extern "C" void fepor_fifo_write(const void* src, int size);

#define NATIVE_LIST(X)                                                                                          \
    X(802643c0)                                                                                                 \
    X(80202024) X(80201ff0) X(80224dcc) X(80224d7c) X(802387e8) X(80224304) X(8021f750) X(8021fe4c) X(80063614) \
        X(8000c0c0)
#define X(a) void f_##a##_exact(fepor::Context& __restrict c);
NATIVE_LIST(X)
#undef X

namespace {
using namespace fepor;

// Host pointer to n bytes of guest RAM, or null.
FEPOR_INLINE uint8_t* ram(const Context& c, uint32_t ea, uint32_t n) {
    const uint32_t at = ea & 0x3FFFFFFFu;
    return __builtin_expect(at <= kRamSize - n, 1) ? c.ram + at : nullptr;
}
FEPOR_INLINE uint32_t g32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}
FEPOR_INLINE void p32(uint8_t* p, uint32_t v) {
    v = __builtin_bswap32(v);
    std::memcpy(p, &v, 4);
}
FEPOR_INLINE int32_t gs16(const uint8_t* p) { return (int16_t)(p[0] << 8 | p[1]); }
FEPOR_INLINE float gf(const uint8_t* p) { return std::bit_cast<float>(g32(p)); }
FEPOR_INLINE void pf(uint8_t* p, float v) { p32(p, std::bit_cast<uint32_t>(v)); }
// Gekko's single-precision fused step: one rounding to double, one to single.
FEPOR_INLINE float fused(float a, float c, float b) { return (float)std::fma((double)a, (double)c, (double)b); }

// Special-purpose registers.
constexpr uint32_t kSprGqr0 = 912, kSprGqr5 = 917;  // how paired-single loads and stores convert
constexpr uint32_t kGqrInteger = 0x00040004u;       // set: to or from integers instead of floats

// Interrupts stay as responsive as with the original loop's back-edges.
FEPOR_INLINE void ticks(Context& c, uint32_t n) {
    if (__builtin_expect(fepor_ticks > n, 1)) {
        fepor_ticks -= n;
        return;
    }
    fepor_ticks = 0;
    fepor_poll(&c);
}

// ---- matrices

bool mtx_concat(Context& c) {  // PSMTXConcat(a, b, ab)
    const uint8_t* a = ram(c, c.r[3], 48);
    const uint8_t* b = ram(c, c.r[4], 48);
    uint8_t* o = ram(c, c.r[5], 48);
    if (!a || !b || !o || (c.spr[kSprGqr0] & kGqrInteger)) return false;
#if defined(__aarch64__)
    const auto ld = [](const uint8_t* p) { return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(p))); };
    const auto st = [](uint8_t* p, float32x4_t v) { vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_f32(v))); };
    const float32x4_t b0 = ld(b), b1 = ld(b + 16), b2 = ld(b + 32);
    const float32x4_t unit = {0.0f, 0.0f, 0.0f, 1.0f};
    float32x4_t row[3];
    for (int i = 0; i < 3; i++) {
        const float32x4_t r = ld(a + 16 * i);
        float32x4_t v = vmulq_laneq_f32(b0, r, 0);
        v = vfmaq_laneq_f32(v, b1, r, 1);
        v = vfmaq_laneq_f32(v, b2, r, 2);
        const float32x4_t t = vfmaq_laneq_f32(v, unit, r, 3);
        row[i] = vcombine_f32(vget_low_f32(v), vget_high_f32(t));
    }
    for (int i = 0; i < 3; i++) st(o + 16 * i, row[i]);
#else
    float A[12], B[12], O[12];
    for (int i = 0; i < 12; i++) A[i] = gf(a + 4 * i), B[i] = gf(b + 4 * i);
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 4; k++) {
            const float* r = A + 4 * i;
            float v = std::fma(B[8 + k], r[2], std::fma(B[4 + k], r[1], B[k] * r[0]));
            if (k >= 2) v = std::fma(k == 3 ? 1.0f : 0.0f, r[3], v);
            O[4 * i + k] = v;
        }
    for (int i = 0; i < 12; i++) pf(o + 4 * i, O[i]);
#endif
    return true;
}

bool mtx_copy(Context& c) {  // PSMTXCopy(src, dst)
    const uint8_t* a = ram(c, c.r[3], 48);
    uint8_t* o = ram(c, c.r[4], 48);
    if (!a || !o || (a != o && a < o + 48 && o < a + 48) || (c.spr[kSprGqr0] & kGqrInteger)) return false;
    if (a != o) std::memcpy(o, a, 48);
    return true;
}

// XF register load: header, then n matrix words that are already big-endian.
template <int Row>
FEPOR_INLINE bool load_mtx(const Context& c, uint32_t header) {
    const uint8_t* a = ram(c, c.r[3], 48);
    if (!a || (c.spr[kSprGqr0] & kGqrInteger)) return false;
    uint8_t out[5 + 3 * Row];
    out[0] = 0x10;
    p32(out + 1, header);
    for (int i = 0; i < 3; i++) std::memcpy(out + 5 + Row * i, a + 16 * i, Row);
    fepor_fifo_write(out, sizeof out);
    return true;
}
bool load_nrm_mtx(Context& c) { return load_mtx<12>(c, (c.r[4] * 3 + 0x400u) | 0x80000u); }
bool load_pos_mtx(Context& c) { return load_mtx<16>(c, (c.r[4] << 2) | 0xB0000u); }

// ---- GX state

// The SDK's copy of the GX registers (__GXData): its address is at r2 - kGxDataPtr.
constexpr uint32_t kGxDataPtr = 0x4EB8, kGxDataSize = 0x5B0;
constexpr uint32_t kGxVcdLo = 0x14, kGxVcdHi = 0x18;                // which vertex attributes are sent, and how
constexpr uint32_t kGxVatA = 0x1C, kGxVatB = 0x3C, kGxVatC = 0x5C;  // attribute formats, 8 words each
constexpr uint32_t kGxNormalType = 0x4D0, kGxHasNormal = 0x4D4, kGxHasNbt = 0x4D5;
constexpr uint32_t kGxDirtyVat = 0x5AB, kGxDirty = 0x5AC;  // registers still to be sent to the GPU
constexpr uint32_t kGxDirtyVcdBit = 8, kGxDirtyVatBit = 0x10;

// GXAttr values.
constexpr uint32_t kAttrPos = 9, kAttrNormal = 10, kAttrColor0 = 11, kAttrColor1 = 12, kAttrTex0 = 13, kAttrTex7 = 20;
constexpr uint32_t kAttrNbt = 25;  // normal, binormal and tangent
constexpr uint32_t kAttrEnd = 255;

struct Field {
    uint8_t shift;
    uint32_t mask;
};
FEPOR_INLINE void put(uint32_t& w, uint32_t v, Field f) { w = (w & ~f.mask) | ((v << f.shift) & f.mask); }

bool set_vtx_descv(Context& c) {  // GXSetVtxDescv(list)
    const uint8_t* gx_ptr = ram(c, c.r[2] - kGxDataPtr, 4);
    if (!gx_ptr) return false;
    uint8_t* gx = ram(c, g32(gx_ptr), kGxDataSize);
    if (!gx) return false;
    uint32_t n = 0;  // validate before the first write
    for (;; n++) {
        const uint8_t* e = ram(c, c.r[3] + 8 * n, 8);
        if (!e || n > 64) return false;
        const uint32_t a = g32(e);
        if (a == kAttrEnd) break;
        if ((int32_t)g32(e + 4) < 0) return false;
    }
    static constexpr Field lo[13] = {{0, 1},    {1, 2},     {2, 4},     {3, 8}, {4, 0x10},    {5, 0x20},    {6, 0x40},
                                     {7, 0x80}, {8, 0x100}, {9, 0x600}, {0, 0}, {13, 0x6000}, {15, 0x18000}};
    const uint8_t* e = n ? ram(c, c.r[3], 8 * n) : gx;
    if (!e) return false;
    uint32_t vcdLo = g32(gx + kGxVcdLo), vcdHi = g32(gx + kGxVcdHi);
    for (uint32_t i = 0; i < n; i++, e += 8) {
        const uint32_t a = g32(e), v = g32(e + 4);
        if (a == kAttrNormal || a == kAttrNbt) {
            const uint32_t self = a == kAttrNormal ? kGxHasNormal : kGxHasNbt;
            const uint32_t other = a == kAttrNormal ? kGxHasNbt : kGxHasNormal;
            gx[self] = v != 0;
            if (v) {
                gx[other] = 0;
                p32(gx + kGxNormalType, v);
            }
        } else if (a <= kAttrColor1) {
            put(vcdLo, v, lo[a]);
        } else if (a <= kAttrTex7) {
            const uint8_t s = (uint8_t)(2 * (a - kAttrTex0));
            put(vcdHi, v, {s, 3u << s});
        }
    }
    put(vcdLo, gx[kGxHasNormal] || gx[kGxHasNbt] ? g32(gx + kGxNormalType) : 0, {11, 0x1800});
    p32(gx + kGxVcdLo, vcdLo);
    p32(gx + kGxVcdHi, vcdHi);
    p32(gx + kGxDirty, g32(gx + kGxDirty) | kGxDirtyVcdBit);
    ticks(c, n);
    return true;
}

bool set_vtx_attr_fmtv(Context& c) {  // GXSetVtxAttrFmtv(vtxfmt, list)
    const uint8_t* gx_ptr = ram(c, c.r[2] - kGxDataPtr, 4);
    if (!gx_ptr || c.r[3] > 7) return false;
    uint8_t* gx = ram(c, g32(gx_ptr), kGxDataSize);
    if (!gx) return false;
    uint32_t n = 0;
    for (;; n++) {
        const uint8_t* e = ram(c, c.r[4] + 16 * n, 16);
        if (!e || n > 64) return false;
        if (g32(e) == kAttrEnd) break;
    }
    const uint8_t* e = n ? ram(c, c.r[4], 16 * n) : gx;
    if (!e) return false;
    // Per texture coordinate 0..7: register word (A, B, C) and shift of count, type and fraction.
    static constexpr struct {
        uint8_t w, s, tw, ts, fw, fs;
    } tex[8] = {{0, 21, 0, 22, 0, 25}, {1, 0, 1, 1, 1, 4}, {1, 9, 1, 10, 1, 13},  {1, 18, 1, 19, 1, 22},
                {1, 27, 1, 28, 2, 0},  {2, 5, 2, 6, 2, 9}, {2, 14, 2, 15, 2, 18}, {2, 23, 2, 24, 2, 27}};
    uint8_t* reg[3] = {gx + kGxVatA + 4 * c.r[3], gx + kGxVatB + 4 * c.r[3], gx + kGxVatC + 4 * c.r[3]};
    uint32_t w[3] = {g32(reg[0]), g32(reg[1]), g32(reg[2])};
    for (uint32_t i = 0; i < n; i++, e += 16) {
        const uint32_t a = g32(e), cnt = g32(e + 4), type = g32(e + 8), frac = e[12];
        if (a >= kAttrTex0 && a <= kAttrTex7) {
            const auto& t = tex[a - kAttrTex0];
            put(w[t.w], cnt, {t.s, 1u << t.s});
            put(w[t.tw], type, {t.ts, 7u << t.ts});
            put(w[t.fw], frac, {t.fs, 0x1Fu << t.fs});
        } else if (a == kAttrPos) {
            put(w[0], cnt, {0, 1});
            put(w[0], type, {1, 0xE});
            put(w[0], frac, {4, 0x1F0});
        } else if (a == kAttrNormal || a == kAttrNbt) {
            put(w[0], type, {10, 0x1C00});
            put(w[0], cnt == 2 ? 1 : cnt, {9, 0x200});
            put(w[0], cnt == 2, {31, 0x80000000u});
        } else if (a == kAttrColor0) {
            put(w[0], cnt, {13, 0x2000});
            put(w[0], type, {14, 0x1C000});
        } else if (a == kAttrColor1) {
            put(w[0], cnt, {17, 0x20000});
            put(w[0], type, {18, 0x1C0000});
        }
    }
    for (int i = 0; i < 3; i++) p32(reg[i], w[i]);
    p32(gx + kGxDirty, g32(gx + kGxDirty) | kGxDirtyVatBit);
    gx[kGxDirtyVat] |= (uint8_t)(1u << c.r[3]);
    ticks(c, n);
    return true;
}

// GXInitFogAdjTable(table, width, projection): ten square roots and divisions
// for a result that depends on five values, and the game asks for the same
// few tables all the time.
struct FogTable {
    uint32_t key[5];
    uint8_t out[20];
    bool valid;
};
FogTable g_fog[4];
unsigned g_fog_next = 0;

bool fog_adj_table(Context& c) {
    uint8_t* out = ram(c, c.r[3], 20);
    const uint8_t* m = ram(c, c.r[5], 64);
    if (!out || !m) return false;
    const uint32_t key[5] = {c.r[4] & 0xFFFFu, g32(m), g32(m + 0x28), g32(m + 0x2C), g32(m + 0x3C)};
    for (const FogTable& t : g_fog)
        if (t.valid && std::memcmp(t.key, key, sizeof key) == 0) {
            std::memcpy(out, t.out, sizeof t.out);
            return true;
        }
    f_80224304_exact(c);
    FogTable& t = g_fog[g_fog_next++ % 4];
    std::memcpy(t.key, key, sizeof key);
    std::memcpy(t.out, out, sizeof t.out);
    t.valid = true;
    return true;
}

// ---- math

// The C library's bit-by-bit square root. It is correctly rounded, like the instruction.
bool fd_sqrt(Context& c) {
    const uint64_t b = std::bit_cast<uint64_t>(c.f[1].x);
    if (b - 1 >= 0x7FEFFFFFFFFFFFFFull) return false;  // zero, negative, infinite, NaN
    c.f[1].x = __builtin_sqrt(c.f[1].x);
    return true;
}

// ---- model keyframes

FEPOR_INLINE float key_scale(uint32_t scale) {  // 2^-scale, 6-bit signed
    const int s = (int)(scale & 0x3F);
    return std::bit_cast<float>((uint32_t)(127 - (s >= 32 ? s - 64 : s)) << 23);
}

// f_80063614(data, track, s16 frame, float *out, float frame): one value per channel of a track.
bool keyframes(Context& c) {
    uint8_t* const d = ram(c, c.r[3], 0x30);
    uint8_t* const track = ram(c, c.r[4], 0x10);
    if (!d || !track) return false;
    const int32_t n = (int32_t)g32(track + 0xC);
    if (n <= 0) return true;
    if (n > 0x1000) return false;
    const uint32_t first = g32(track + 8), channels = g32(d + 0x24), keys = g32(d + 0x2C), out = c.r[6];
    const float now = (float)c.f[1].x;
    if (!((double)now == c.f[1].x)) return false;
    if (g32(d + 0xC) & 0x10) {  // s16 (frame, value) pairs
        const int32_t t = (int16_t)c.r[5];
        const uint8_t* ch = ram(c, channels + first * 12, 12 * n);
        if (!ch) return false;
        uint32_t gqr = 0;
        for (int32_t i = 0; i < n; i++, ch += 12) {
            const uint32_t count = (uint32_t)(ch[6] << 8 | ch[7]);
            const uint8_t* k = ram(c, keys + g32(ch + 8) * 4, 4 * count + 4);
            uint8_t* o = ram(c, out + 4u * (uint32_t)(ch[0] << 8 | ch[1]), 4);
            if (!k || !o || count == 0) return false;  // redone from the start by the original
            const float scale = key_scale(ch[2]);
            gqr = (uint32_t)ch[2] << 8 | 7u;
            gqr |= gqr << 16;
            float v;
            if (t >= gs16(k + 4 * (count - 1))) {
                v = (float)gs16(k + 4 * count - 2) * scale;
            } else if (t < gs16(k)) {
                v = (float)gs16(k + 2) * scale;
            } else {
                int32_t lo = 0, hi = (int32_t)count - 1, at = -1;
                bool hit = false;
                while (lo <= hi) {
                    const int32_t mid = lo + ((hi - lo) >> 1);
                    const int32_t f = gs16(k + 4 * mid) & 0xFFFF;
                    if (f < t) lo = mid + 1;
                    else if (f > t) hi = mid - 1;
                    else {
                        at = mid;
                        hit = true;
                        break;
                    }
                }
                if (!hit) {
                    if (hi < 0) return false;
                    at = lo > (int32_t)count - 1 ? (int32_t)count - 1 : gs16(k + 4 * lo) > t ? lo - 1 : lo;
                    if (at < 0) return false;
                }
                const uint8_t* p = k + 4 * at;
                const float v0 = (float)gs16(p + 2) * scale, v1 = (float)gs16(p + 6) * scale;
                const float t0 = (float)gs16(p), t1 = (float)gs16(p + 4);
                v = v0 + (v1 - v0) * (now - t0) / (t1 - t0);
                gqr = 0x70007u;
            }
            pf(o, v);
        }
        c.spr[kSprGqr5] = gqr;
        ticks(c, (uint32_t)n);
        return true;
    }
    // Float keys {s32 frame, value, slope in, slope out}, found through a per-frame index table.
    const uint8_t* rc = ram(c, c.r[2] - 0x797Cu, 0x20);
    const uint8_t* ch = ram(c, channels + first * 20, 20 * n);
    if (!rc || !ch || !(now > -32768.0f && now < 65536.0f)) return false;
    const float zero = gf(rc), limit = gf(rc + 8), c3 = gf(rc + 0xC), c2 = gf(rc + 0x10), two = gf(rc + 0x14);
    const uint32_t frame = (uint32_t)(int32_t)now * 2, index = g32(d + 0x28);
    for (int32_t i = 0; i < n; i++, ch += 20) {
        const uint32_t kind = g32(ch), count = g32(ch + 4);
        uint8_t* o = ram(c, out + 4 * kind, 4);
        if (!o) return false;
        float v = gf(ch + 0x10);
        if (count != 0) {
            const uint8_t* ix = ram(c, index + 2 * g32(ch + 8) + frame, 2);
            if (!ix) return false;
            const int32_t at = gs16(ix);
            const uint8_t* k = ram(c, keys + 16 * g32(ch + 0xC) + (at < 0 ? 0u : 16u * (uint32_t)at), 32);
            if (!k) return false;
            float t0 = zero;
            if (at >= 0) {
                t0 = (float)(int32_t)g32(k);
                v = gf(k + 4);
                k += 16;
            }
            if (at != (int32_t)(count - 1)) {
                const float t1 = (float)(int32_t)g32(k), dv = gf(k + 4) - v;
                if ((int32_t)kind >= 27 && (int32_t)kind < 31) {
                    const float s1 = gf(k + 12);
                    if (s1 < limit) {  // Hermite; in the original's order of operations
                        const float len = t1 - t0, u = (now - t0) / len, u2 = u * u, u3 = u * u2;
                        const float a = len * gf(k + 8), b = len * s1;
                        const float h2 = u + -(float)std::fma((double)two, (double)u2, -(double)u3);
                        const float h1 = fused(c3, u3, c2 * u2);
                        v = v + fused(u3 - u2, b, fused(h1, dv, h2 * a));
                    }
                } else {
                    v = fused(dv, (now - t0) / (t1 - t0), v);
                }
            }
        }
        pf(o, v);
    }
    ticks(c, (uint32_t)n);
    return true;
}

// ---- table lookup by id

// f_8000c0c0(id): first of 224 entries (0x70 bytes each) whose id matches. The
// linear search touches every entry's cache line, so remember where ids were.
uint8_t g_slot[256];

bool find_entry(Context& c) {
    constexpr uint32_t kTable = 0x802A66D8u, kStride = 0x70, kCount = 224;
    const uint32_t id = c.r[3];
    if (id == 0) return false;  // a free entry: always the first one
    const uint8_t* t = ram(c, kTable, kStride * kCount);
    uint8_t& slot = g_slot[(id ^ id >> 8 ^ id >> 16 ^ id >> 24) & 255];
    uint32_t at = slot;
    if (g32(t + kStride * at) != id) {
        for (at = 0; at < kCount && g32(t + kStride * at) != id; at++) {}
        if (at == kCount) {
            c.r[3] = 0;
            return true;
        }
        slot = (uint8_t)at;
    }
    c.r[3] = kTable + kStride * at;
    return true;
}

// ---- AX reverb

constexpr int kSamples = 160;

constexpr uint32_t kLineSize = 0x14;
struct Line {  // a delay line in guest memory: {write, read, size, buffer, last output}
    uint8_t* state;
    uint8_t* buf;
    uint32_t wr, rd, size, delay;  // in samples
    float last;
};

bool open_line(const Context& c, uint32_t ea, Line& l) {
    l.state = ram(c, ea, kLineSize);
    if (!l.state) return false;
    const uint32_t wr = g32(l.state), rd = g32(l.state + 4), size = g32(l.state + 8);
    if ((wr | rd | size) & 3 || size == 0 || size > 0x100000 || wr >= size || rd >= size) return false;
    l.buf = ram(c, g32(l.state + 12), size);
    l.wr = wr / 4, l.rd = rd / 4, l.size = size / 4;
    l.delay = (l.wr + l.size - l.rd) % l.size;
    l.last = gf(l.state + 16);
    return l.buf && l.delay >= 2;  // a block of delay samples never reads what it writes
}
void close_line(const Line& l) {
    p32(l.state, l.wr * 4);
    p32(l.state + 4, l.rd * 4);
    pf(l.state + 16, l.last);
}

// in[i] + gain * (the line's previous output) goes into the line. Feedback comb
// (out = line output) or all-pass (out = previous output - gain * stored).
template <bool AllPass>
FEPOR_INLINE void run_line(Line& l, float gain, const float* __restrict in, float* __restrict out) {
    for (uint32_t i = 0; i < kSamples;) {
        uint32_t n = kSamples - i;
        if (n > l.size - l.wr) n = l.size - l.wr;
        if (n > l.size - l.rd) n = l.size - l.rd;
        if (n > l.delay) n = l.delay;
        float prev[kSamples + 1];
        prev[0] = l.last;
        const uint8_t* r = l.buf + 4 * l.rd;
        for (uint32_t k = 0; k < n; k++) prev[k + 1] = gf(r + 4 * k);
        uint8_t* w = l.buf + 4 * l.wr;
        for (uint32_t k = 0; k < n; k++) {
            const float s = fused(gain, prev[k], in[i + k]);
            pf(w + 4 * k, s);
            out[i + k] = AllPass ? -(float)std::fma((double)gain, (double)s, -(double)prev[k]) : prev[k + 1];
        }
        l.last = prev[n];
        i += n;
        if ((l.wr += n) == l.size) l.wr = 0;
        if ((l.rd += n) == l.size) l.rd = 0;
    }
}

// Offsets in the reverb state. "Per channel" fields repeat for left, right and surround.
constexpr uint32_t kReverbSize = 0x1C4;
constexpr uint32_t kReverbPass = 0x0, kReverbComb = 0xB4;  // delay lines, 3 per channel
constexpr uint32_t kChannelLines = 3 * kLineSize;
constexpr uint32_t kReverbPassGain = 0x168;
constexpr uint32_t kReverbCombGain = 0x16C;  // 3 per channel
constexpr uint32_t kReverbLow = 0x190;       // last low-pass output, per channel
constexpr uint32_t kReverbWet = 0x19C, kReverbDamp = 0x1A0;
constexpr uint32_t kReverbPreDelay = 0x1A4;                          // in samples, 0 for none
constexpr uint32_t kReverbPreBuffer = 0x1AC, kReverbPrePos = 0x1B8;  // per channel
constexpr uint32_t kReverbConstants = 0x8036C3E0u;                   // floats: low-pass input scale, output scale

// f_802643c0(samples, reverb, channel): 160 s32 samples in place.
bool reverb(Context& c) {
    uint8_t* const samples = ram(c, c.r[3], 4 * kSamples);
    const uint32_t rv = c.r[4], ch = c.r[5];
    uint8_t* const s = ram(c, rv, kReverbSize);
    const uint8_t* const k = ram(c, kReverbConstants, 8);
    if (!samples || !s || !k || ch > 2) return false;
    const uint32_t pre = g32(s + kReverbPreDelay);
    uint8_t *cell = nullptr, *stray = nullptr;
    uint32_t next = 0;
    if (pre != 0) {
        // Pre-delay. The library saves the advanced pointer to base + kReverbPrePos instead of back into the
        // reverb state, so it reuses one cell: a one-sample delay plus a stray word in the buffer.
        const uint32_t at = g32(s + kReverbPrePos + 4 * ch), base = g32(s + kReverbPreBuffer + 4 * ch);
        cell = ram(c, at, 4);
        stray = ram(c, base + kReverbPrePos, 4);
        if (!cell || !stray || cell == stray) return false;
        next = at + 4 == base + 4 * (pre - 1) ? base : at + 4;
    }
    Line comb[3], pass[3];
    for (uint32_t i = 0; i < 3; i++)
        if (!open_line(c, rv + kReverbComb + kChannelLines * ch + kLineSize * i, comb[i]) ||
            !open_line(c, rv + kReverbPass + kChannelLines * ch + kLineSize * i, pass[i]))
            return false;
    const float gain = gf(s + kReverbPassGain), damp = gf(s + kReverbDamp), scale = gf(k);
    const float wet = gf(s + kReverbWet) * gf(k + 4), dry = gf(k + 4) - wet;
    float x[kSamples], delayed[kSamples], a[kSamples], b[kSamples], sum[kSamples];
    for (int i = 0; i < kSamples; i++) x[i] = (float)(int32_t)g32(samples + 4 * i);
    const float* in = x;
    if (cell) {
        delayed[0] = gf(cell);
        for (int i = 1; i < kSamples; i++) delayed[i] = x[i - 1];
        pf(cell, x[kSamples - 1]);
        p32(stray, next);
        in = delayed;
    }
    run_line<false>(comb[0], gf(s + kReverbCombGain + 12 * ch), in, sum);
    run_line<false>(comb[1], gf(s + kReverbCombGain + 4 + 12 * ch), in, a);
    run_line<false>(comb[2], gf(s + kReverbCombGain + 8 + 12 * ch), in, b);
    for (int i = 0; i < kSamples; i++) sum[i] = sum[i] + a[i] + b[i];
    run_line<true>(pass[0], gain, sum, a);
    run_line<true>(pass[1], gain, a, b);
    float low = gf(s + kReverbLow + 4 * ch);
    for (int i = 0; i < kSamples; i++) b[i] = low = fused(damp, low, b[i] * scale);
    run_line<true>(pass[2], gain, b, a);
    for (int i = 0; i < kSamples; i++) {
        const float v = fused(wet, a[i], dry * x[i]);
        p32(samples + 4 * i, !(v > -2147483648.0f) ? 0x80000000u
                             : v >= 2147483648.0f  ? 0x7FFFFFFFu
                                                   : (uint32_t)(int32_t)v);
    }
    for (int i = 0; i < 3; i++) close_line(comb[i]), close_line(pass[i]);
    pf(s + kReverbLow + 4 * ch, low);
    ticks(c, kSamples - 1);
    return true;
}

// ---- entry points

#if defined(__SWITCH__)
#define NATIVE(address, name)                                      \
    void f_##address(fepor::Context& __restrict c) {               \
        if (__builtin_expect(!name(c), 0)) f_##address##_exact(c); \
    }
#else
// Runs the original, then the native version from the same state, and compares.
// Everything below the stack pointer is scratch; r3 and f1 may be results.
void check(Context& c, bool (*fn)(Context&), HostFn exact, const char* name, unsigned& calls) {
    static const unsigned every = std::getenv("FEPOR_NATIVE_CHECK") ? std::atoi(std::getenv("FEPOR_NATIVE_CHECK")) : 0;
    static const bool off = std::getenv("FEPOR_NATIVE_OFF") != nullptr;
    static unsigned long long checks = 0, bad = 0, declined = 0;
    if (off) return exact(c);
    // Undoing a run would also undo what the disc thread loads meanwhile.
    if (every == 0 || calls++ % every || fepor::rt::machine().hw.disc_loading()) {
        if (!fn(c)) exact(c);
        return;
    }
    static std::vector<uint8_t> before(kRamSize), after(kRamSize);
    const Context start = c;
    const uint32_t t = fepor_ticks;
    fepor_ticks = 1u << 30;
    std::memcpy(before.data(), c.ram, kRamSize);
    exact(c);
    const Context want = c;
    std::memcpy(after.data(), c.ram, kRamSize);
    // Undo only what changed: the disc thread may be loading into other memory.
    const auto word = [](const uint8_t* p) {
        uint32_t v;
        std::memcpy(&v, p, 4);
        return v;
    };
    std::vector<uint32_t> touched;
    for (uint32_t i = 0; i < kRamSize; i += 4)
        if (word(before.data() + i) != word(after.data() + i)) touched.push_back(i);
    for (uint32_t i : touched) std::memcpy(c.ram + i, before.data() + i, 4);
    std::memcpy(&c, &start, sizeof c);
    const bool done = fn(c);
    fepor_ticks = t;
    checks++;
    if (!done) {
        declined++;
        for (uint32_t i : touched) std::memcpy(c.ram + i, after.data() + i, 4);
        std::memcpy(&c, &want, sizeof c);
        std::fprintf(stderr, "native: %s declined\n", name);
        return;
    }
    const uint32_t sp = start.r[1] & 0x3FFFFFFFu;
    uint32_t diffs = 0, first = 0, worst = 0;
    for (uint32_t i = 0; i < kRamSize; i += 4) {
        if (i + 0x400 >= sp && i < sp + 8) continue;  // the original's own frame and its LR save
        const uint32_t x = g32(after.data() + i), y = g32(c.ram + i);
        if (x == y) continue;
        if (!diffs++) first = i;
        const uint32_t u = x > y ? x - y : y - x;
        if (u > worst) worst = u;
    }
    const bool r3 = fn == find_entry && want.r[3] != c.r[3];
    const bool f1 = fn == fd_sqrt && std::bit_cast<uint64_t>(want.f[1].x) != std::bit_cast<uint64_t>(c.f[1].x);
    if (diffs || r3 || f1) {
        bad++;
        std::fprintf(stderr, "native: %s DIFFERS words %u first %06x worst %u r3 %d f1 %d\n", name, diffs, first, worst,
                     r3, f1);
    }
    if (checks % 2000 == 0)
        std::fprintf(stderr, "native: %llu checks, %llu different, %llu declined\n", checks, bad, declined);
}
#define NATIVE(address, name)                              \
    void f_##address(fepor::Context& __restrict c) {       \
        static unsigned calls = 0;                         \
        check(c, name, f_##address##_exact, #name, calls); \
    }
#endif

}  // namespace

NATIVE(802643c0, reverb)
NATIVE(80202024, mtx_concat)
NATIVE(80201ff0, mtx_copy)
NATIVE(80224dcc, load_nrm_mtx)
NATIVE(80224d7c, load_pos_mtx)
NATIVE(802387e8, fd_sqrt)
NATIVE(80224304, fog_adj_table)
NATIVE(8021f750, set_vtx_descv)
NATIVE(8021fe4c, set_vtx_attr_fmtv)
NATIVE(80063614, keyframes)
NATIVE(8000c0c0, find_entry)

fepor::Unpacking fepor::unpack_part(uint8_t* ram, Unpacking at, uint32_t end) {
    constexpr uint32_t kPart = 16384, kLongest = 18;  // bytes
    constexpr uint32_t kMask = 0x3FFFFFFFu;
    const uint32_t first = at.to & kMask;
    uint32_t in = at.from & kMask, out = first;
    end &= kMask;
    if (end > kRamSize || out >= end || in >= kRamSize) return at;
    const uint32_t stop = end - out > kPart + kLongest ? out + kPart : end - kLongest;
    if (end - out <= kLongest) return at;
    uint32_t left = at.left & 0xFFu, flags = at.flags & 0xFFu;
    while (out < stop && in < kRamSize - 32) {
        if (left == 0) {
            flags = ram[in++];
            left = 8;
        }
        if (flags & 0x80u) {
            const uint32_t length = (ram[in] >> 4) + 3u;
            const uint32_t back = ((ram[in] & 0xFu) << 8 | ram[in + 1]) + 1u;
            if (back > out) break;
            in += 2;
            uint8_t* const to = ram + out;
            const uint8_t* const from = to - back;
            // Only the bytes of the copy are written: the packed file may lie right behind.
            if (back < length) {
                for (uint32_t i = 0; i < length; i++) to[i] = from[i];
            } else if (length >= 8) {
                uint64_t a, b, c;
                std::memcpy(&a, from, 8);
                std::memcpy(&b, from + (length >= 16 ? 8 : 0), 8);
                std::memcpy(&c, from + length - 8, 8);
                std::memcpy(to, &a, 8);
                std::memcpy(to + (length >= 16 ? 8 : 0), &b, 8);
                std::memcpy(to + length - 8, &c, 8);
            } else if (length >= 4) {
                uint32_t a, b;
                std::memcpy(&a, from, 4);
                std::memcpy(&b, from + length - 4, 4);
                std::memcpy(to, &a, 4);
                std::memcpy(to + length - 4, &b, 4);
            } else {
                for (uint32_t i = 0; i < length; i++) to[i] = from[i];
            }
            out += length;
        } else {
            ram[out++] = ram[in++];
        }
        flags = flags << 1 & 0xFFu;
        left--;
    }
    fepor_ticks = 1;  // the game's loop looks for interrupts next
    return {at.from + (in - (at.from & kMask)), at.to + (out - first), left, extsb(flags)};
}
