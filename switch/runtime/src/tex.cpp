// SPDX-License-Identifier: GPL-2.0-or-later
// GX texture decode (texture.rs), moved out of render.cpp so the Switch
// renderer's producer can make texture snapshots with the same pixels.
#include "fepor/tex.h"

#include <cstring>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace fepor::rt {

uint64_t fnv1a(const uint8_t* d, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ d[i]) * 0x100000001b3ull;
    return h;
}

// ---- texture decode (texture.rs)
constexpr uint8_t kI4 = 0, kI8 = 1, kIA4 = 2, kIA8 = 3, kRGB565 = 4, kRGB5A3 = 5, kRGBA8 = 6;
constexpr uint8_t kC4 = 8, kC8 = 9, kC14X2 = 10, kCMPR = 14;

void block_dims(uint8_t format, uint32_t& bw, uint32_t& bh) {
    switch (format) {
        case kI4:
        case kC4:
        case kCMPR:
            bw = 8;
            bh = 8;
            break;
        case kI8:
        case kIA4:
        case kC8:
            bw = 8;
            bh = 4;
            break;
        default:
            bw = 4;
            bh = 4;
            break;
    }
}

size_t image_size(uint8_t format, uint32_t w, uint32_t h) {
    uint32_t bw, bh;
    block_dims(format, bw, bh);
    const size_t blocks = (size_t)((w + bw - 1) / bw) * (size_t)((h + bh - 1) / bh);
    const size_t per = format == kRGBA8 ? 64 : 32;
    return blocks * per;
}

size_t copy_image_size(uint8_t format, uint32_t w, uint32_t h) {
    // GX copy formats 0..6, 11, 12 and 14 are sized like the texture format
    // with the same number; 7..10 (GX_CTF_A8, R8, G8, B8) are the 8-bit
    // channel copies, written as I8 (8x4 tiles, 32 bytes = 1 byte per texel;
    // see libogc __GetImageTileCount).
    switch (format) {
        case 7:
        case 8:
        case 9:
        case 10: return image_size(kI8, w, h);
        default: return image_size(format, w, h);
    }
}

void rgb565(uint16_t v, uint8_t out[4]) {
    const uint32_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    out[0] = (uint8_t)(r * 255 / 31);
    out[1] = (uint8_t)(g * 255 / 63);
    out[2] = (uint8_t)(b * 255 / 31);
    out[3] = 255;
}

void rgb5a3(uint16_t v, uint8_t out[4]) {
    if (v & 0x8000) {
        const uint32_t r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
        out[0] = (uint8_t)(r * 255 / 31);
        out[1] = (uint8_t)(g * 255 / 31);
        out[2] = (uint8_t)(b * 255 / 31);
        out[3] = 255;
    } else {
        const uint32_t a = (v >> 12) & 7, r = (v >> 8) & 15, g = (v >> 4) & 15, b = v & 15;
        out[0] = (uint8_t)(r * 255 / 15);
        out[1] = (uint8_t)(g * 255 / 15);
        out[2] = (uint8_t)(b * 255 / 15);
        out[3] = (uint8_t)(a * 255 / 7);
    }
}

void palette_entry(const std::vector<uint8_t>* tlut, uint8_t fmt, size_t i, uint8_t out[4]) {
    uint16_t v = 0;
    if (tlut && 2 * i + 2 <= tlut->size()) v = (uint16_t)((uint16_t)(*tlut)[2 * i] << 8 | (*tlut)[2 * i + 1]);
    switch (fmt) {
        case 0:  // IA8: alpha high, intensity low
            out[0] = out[1] = out[2] = (uint8_t)(v & 255);
            out[3] = (uint8_t)(v >> 8);
            break;
        case 1: rgb565(v, out); break;
        default: rgb5a3(v, out); break;
    }
}

// The formats battle scenes and maps bring in by the dozen when they start.
// Same pixels as the general loops below, a table or a palette of ready-made
// texels instead of divisions and one copy per pixel.
namespace {
constexpr uint32_t pack(uint32_t r, uint32_t g, uint32_t b, uint32_t a) { return r | g << 8 | b << 16 | a << 24; }
struct Expand {
    uint32_t c3[8]{}, c4[16]{}, c5[32]{}, c6[64]{};
    constexpr Expand() {
        for (uint32_t i = 0; i < 8; i++) c3[i] = i * 255 / 7;
        for (uint32_t i = 0; i < 16; i++) c4[i] = i * 17;
        for (uint32_t i = 0; i < 32; i++) c5[i] = i * 255 / 31;
        for (uint32_t i = 0; i < 64; i++) c6[i] = i * 255 / 63;
    }
};
constexpr Expand kExpand;
inline uint32_t load16(const uint8_t* p) { return (uint32_t)p[0] << 8 | p[1]; }
inline uint32_t texel565(uint32_t v) {
    return pack(kExpand.c5[v >> 11], kExpand.c6[v >> 5 & 63], kExpand.c5[v & 31], 255);
}
inline uint32_t texel5a3(uint32_t v) {
    if (v & 0x8000) return pack(kExpand.c5[v >> 10 & 31], kExpand.c5[v >> 5 & 31], kExpand.c5[v & 31], 255);
    return pack(kExpand.c4[v >> 8 & 15], kExpand.c4[v >> 4 & 15], kExpand.c4[v & 15], kExpand.c3[v >> 12 & 7]);
}

// Tiles of BW x BH texels, 32 bytes each; row(source row, target) writes one tile row.
template <uint32_t BW, uint32_t BH, class Row>
void each_tile(uint8_t* dst, uint32_t w, uint32_t h, const uint8_t* t, Row row) {
    for (uint32_t y0 = 0; y0 < h; y0 += BH)
        for (uint32_t x0 = 0; x0 < w; x0 += BW, t += 32)
            for (uint32_t y = 0; y < BH; y++) {
                uint32_t out[BW];
                row(t + y * (32 / BH), out);
                std::memcpy(dst + ((size_t)(y0 + y) * w + x0) * 4, out, sizeof out);
            }
}

// Whole tiles only. False: not one of these formats.
bool decode_blocks(uint8_t* dst, uint8_t format, uint32_t w, uint32_t h, const uint8_t* data,
                   const std::vector<uint8_t>* tlut, uint8_t tlut_fmt) {
    if (format == kCMPR) {
        for (uint32_t y0 = 0; y0 < h; y0 += 8)
            for (uint32_t x0 = 0; x0 < w; x0 += 8)
                for (uint32_t sub = 0; sub < 4; sub++, data += 8) {
                    const uint32_t a = load16(data), b = load16(data + 2);
                    const uint32_t r0 = kExpand.c5[a >> 11], g0 = kExpand.c6[a >> 5 & 63], b0 = kExpand.c5[a & 31];
                    const uint32_t r1 = kExpand.c5[b >> 11], g1 = kExpand.c6[b >> 5 & 63], b1 = kExpand.c5[b & 31];
                    uint32_t pal[4] = {pack(r0, g0, b0, 255), pack(r1, g1, b1, 255), 0, 0};
                    if (a > b) {
                        pal[2] = pack((2 * r0 + r1) / 3, (2 * g0 + g1) / 3, (2 * b0 + b1) / 3, 255);
                        pal[3] = pack((r0 + 2 * r1) / 3, (g0 + 2 * g1) / 3, (b0 + 2 * b1) / 3, 255);
                    } else {
                        pal[2] = pack((r0 + r1) / 2, (g0 + g1) / 2, (b0 + b1) / 2, 255);
                    }
                    uint8_t* d = dst + ((size_t)(y0 + (sub >> 1) * 4) * w + x0 + (sub & 1) * 4) * 4;
                    for (uint32_t y = 0; y < 4; y++, d += (size_t)w * 4) {
                        const uint32_t bits = data[4 + y];
                        const uint32_t out[4] = {pal[bits >> 6], pal[bits >> 4 & 3], pal[bits >> 2 & 3], pal[bits & 3]};
                        std::memcpy(d, out, sizeof out);
                    }
                }
        return true;
    }
    const auto palette = [&](uint32_t* out, size_t n) {
        for (size_t i = 0; i < n; i++) {
            uint8_t px[4];
            palette_entry(tlut, tlut_fmt, i, px);
            std::memcpy(&out[i], px, 4);
        }
    };
    if (format == kI4 || (format == kC4 && tlut)) {
        uint32_t pal[16];
        if (format == kC4) palette(pal, 16);
        else
            for (uint32_t i = 0; i < 16; i++) pal[i] = i * 0x11111111u;
        each_tile<8, 8>(dst, w, h, data, [&](const uint8_t* s, uint32_t* out) {
            for (int x = 0; x < 4; x++) out[2 * x] = pal[s[x] >> 4], out[2 * x + 1] = pal[s[x] & 15];
        });
        return true;
    }
    if (format == kC8 && tlut) {
        uint32_t pal[256];
        palette(pal, 256);
        each_tile<8, 4>(dst, w, h, data, [&](const uint8_t* s, uint32_t* out) {
            for (int x = 0; x < 8; x++) out[x] = pal[s[x]];
        });
        return true;
    }
    if (format == kRGB565) {
        each_tile<4, 4>(dst, w, h, data, [](const uint8_t* s, uint32_t* out) {
            for (int x = 0; x < 4; x++) out[x] = texel565(load16(s + 2 * x));
        });
        return true;
    }
    if (format == kRGB5A3) {
        each_tile<4, 4>(dst, w, h, data, [](const uint8_t* s, uint32_t* out) {
            for (int x = 0; x < 4; x++) out[x] = texel5a3(load16(s + 2 * x));
        });
        return true;
    }
    return false;
}
}  // namespace

void decode_texture_to(uint8_t* dst, uint8_t format, uint32_t w, uint32_t h, const uint8_t* data, size_t dlen,
                       const std::vector<uint8_t>* tlut, uint8_t tlut_fmt) {
    if (w == 0 || h == 0) return;
    uint32_t bw, bh;
    block_dims(format, bw, bh);
    // Whole-texel-block textures (the common case, incl. FMV planes and screen
    // textures) skip the per-pixel bounds checks for both source and target.
    const bool full = (w % bw) == 0 && (h % bh) == 0 && dlen >= image_size(format, w, h);
    // Tight tile loops for the formats that dominate snapshots: I8 and IA4
    // (8x4 tiles: FMV Y/U/V planes, intensity/alpha textures) and RGBA8 (4x4
    // tiles). Every output pixel is written, so the caller may pass an
    // uninitialised buffer; partial textures are zeroed below.
    if (full && (format == kI8 || format == kIA4)) {
        const uint32_t tw = w / 8, th = h / 4;
        const uint8_t* t = data;
        for (uint32_t by = 0; by < th; by++) {
            for (uint32_t bx = 0; bx < tw; bx++, t += 32) {
                for (uint32_t y = 0; y < 4; y++) {
                    const uint8_t* s = t + (size_t)y * 8;
                    uint8_t* d = dst + ((size_t)(by * 4 + y) * w + (size_t)bx * 8) * 4;
#if defined(__ARM_NEON)
                    // One tile row (8 texels) becomes 32 output bytes: vst4_u8
                    // interleaves the four channel vectors into RGBA order.
                    const uint8x8_t v = vld1_u8(s);
                    if (format == kI8) {
                        const uint8x8x4_t q = {{v, v, v, v}};
                        vst4_u8(d, q);
                    } else {
                        const uint8x8_t lo = vmul_u8(vand_u8(v, vdup_n_u8(15)), vdup_n_u8(17));
                        const uint8x8_t hi = vmul_u8(vshr_n_u8(v, 4), vdup_n_u8(17));
                        const uint8x8x4_t q = {{lo, lo, lo, hi}};
                        vst4_u8(d, q);
                    }
#else
                    if (format == kI8) {
                        // One 32-bit RGBA store per texel (value repeated 4 times).
                        for (uint32_t x = 0; x < 8; x++) {
                            const uint32_t p = (uint32_t)s[x] * 0x01010101u;
                            std::memcpy(d + 4 * x, &p, 4);
                        }
                    } else {
                        for (uint32_t x = 0; x < 8; x++) {
                            const uint8_t v = s[x];
                            const uint8_t i = (uint8_t)((v & 15) * 17);
                            d[4 * x + 0] = i;
                            d[4 * x + 1] = i;
                            d[4 * x + 2] = i;
                            d[4 * x + 3] = (uint8_t)((v >> 4) * 17);
                        }
                    }
#endif
                }
            }
        }
        return;
    }
    if (full && format == kRGBA8) {
        const uint32_t tw = w / 4, th = h / 4;
        const uint8_t* t = data;
        for (uint32_t by = 0; by < th; by++) {
            for (uint32_t bx = 0; bx < tw; bx++, t += 64) {
                for (uint32_t y = 0; y < 4; y++) {
                    const uint8_t* s = t + (size_t)y * 8;
                    const uint8_t* s2 = s + 32;
                    uint8_t* d = dst + ((size_t)(by * 4 + y) * w + (size_t)bx * 4) * 4;
                    // RGBA8 has four pixels per tile row. Read 8 bytes per plane
                    // and write exactly 16 bytes, including on the final row.
                    for (uint32_t x = 0; x < 4; x++) {
                        d[4 * x + 0] = s[2 * x + 1];
                        d[4 * x + 1] = s2[2 * x];
                        d[4 * x + 2] = s2[2 * x + 1];
                        d[4 * x + 3] = s[2 * x];
                    }
                }
            }
        }
        return;
    }
    if (full && decode_blocks(dst, format, w, h, data, tlut, tlut_fmt)) return;
    if (!full) std::memset(dst, 0, (size_t)w * h * 4);  // edge tiles and short data keep zero pixels
    auto put = [&](uint32_t x, uint32_t y, const uint8_t px[4]) {
        if (full || (x < w && y < h)) {
            const size_t o = ((size_t)y * w + x) * 4;
            std::memcpy(dst + o, px, 4);
        }
    };
    auto byte = [&](size_t i) -> uint8_t { return full ? data[i] : (i < dlen ? data[i] : 0); };
    auto be16 = [&](size_t i) -> uint16_t { return (uint16_t)((uint16_t)byte(i) << 8 | byte(i + 1)); };
    size_t off = 0;
    const uint32_t bx_count = (w + bw - 1) / bw, by_count = (h + bh - 1) / bh;
    for (uint32_t by = 0; by < by_count; by++) {
        for (uint32_t bx = 0; bx < bx_count; bx++) {
            const uint32_t x0 = bx * bw, y0 = by * bh;
            if (format == kI4 || format == kC4) {
                for (uint32_t y = 0; y < 8; y++) {
                    for (uint32_t x = 0; x < 8; x++) {
                        const uint8_t b = byte(off + (size_t)y * 4 + x / 2);
                        const uint8_t v = (x % 2 == 0) ? (b >> 4) : (b & 15);
                        uint8_t px[4];
                        if (format == kI4) {
                            const uint8_t i = (uint8_t)(v * 17);
                            px[0] = px[1] = px[2] = px[3] = i;
                        } else if (tlut) {
                            palette_entry(tlut, tlut_fmt, v, px);
                        } else {
                            px[0] = px[1] = px[2] = (uint8_t)(v * 17);
                            px[3] = 255;
                        }
                        put(x0 + x, y0 + y, px);
                    }
                }
                off += 32;
            } else if (format == kI8 || format == kC8) {
                for (uint32_t y = 0; y < 4; y++) {
                    for (uint32_t x = 0; x < 8; x++) {
                        const uint8_t v = byte(off + (size_t)y * 8 + x);
                        uint8_t px[4];
                        if (format == kI8) {
                            px[0] = px[1] = px[2] = px[3] = v;
                        } else if (tlut) {
                            palette_entry(tlut, tlut_fmt, v, px);
                        } else {
                            px[0] = px[1] = px[2] = v;
                            px[3] = 255;
                        }
                        put(x0 + x, y0 + y, px);
                    }
                }
                off += 32;
            } else if (format == kIA4) {
                for (uint32_t y = 0; y < 4; y++) {
                    for (uint32_t x = 0; x < 8; x++) {
                        const uint8_t v = byte(off + (size_t)y * 8 + x);
                        uint8_t px[4];
                        px[3] = (uint8_t)((v >> 4) * 17);
                        px[0] = px[1] = px[2] = (uint8_t)((v & 15) * 17);
                        put(x0 + x, y0 + y, px);
                    }
                }
                off += 32;
            } else if (format == kIA8) {
                for (uint32_t y = 0; y < 4; y++) {
                    for (uint32_t x = 0; x < 4; x++) {
                        const size_t o = off + ((size_t)y * 4 + x) * 2;
                        const uint8_t a = byte(o), i = byte(o + 1);
                        const uint8_t px[4] = {i, i, i, a};
                        put(x0 + x, y0 + y, px);
                    }
                }
                off += 32;
            } else if (format == kRGB565 || format == kRGB5A3 || format == kC14X2) {
                for (uint32_t y = 0; y < 4; y++) {
                    for (uint32_t x = 0; x < 4; x++) {
                        const uint16_t v = be16(off + ((size_t)y * 4 + x) * 2);
                        uint8_t px[4];
                        if (format == kRGB565) rgb565(v, px);
                        else if (format == kRGB5A3) rgb5a3(v, px);
                        else if (tlut) palette_entry(tlut, tlut_fmt, v & 0x3FFF, px);
                        else px[0] = px[1] = px[2] = 0, px[3] = 255;
                        put(x0 + x, y0 + y, px);
                    }
                }
                off += 32;
            } else if (format == kRGBA8) {
                for (uint32_t y = 0; y < 4; y++) {
                    for (uint32_t x = 0; x < 4; x++) {
                        const size_t i = ((size_t)y * 4 + x) * 2;
                        const uint8_t a = byte(off + i), r = byte(off + i + 1);
                        const uint8_t g = byte(off + 32 + i), b = byte(off + 32 + i + 1);
                        const uint8_t px[4] = {r, g, b, a};
                        put(x0 + x, y0 + y, px);
                    }
                }
                off += 64;
            } else if (format == kCMPR) {
                for (uint32_t sub = 0; sub < 4; sub++) {
                    const uint32_t sx = (sub % 2) * 4, sy = (sub / 2) * 4;
                    const size_t o = off + (size_t)sub * 8;
                    const uint16_t c0 = be16(o), c1 = be16(o + 2);
                    uint8_t p0[4], p1[4];
                    rgb565(c0, p0);
                    rgb565(c1, p1);
                    auto mix = [&](const uint8_t a[4], const uint8_t b[4], uint32_t wa, uint32_t wb, uint8_t r[4]) {
                        const uint32_t d = wa + wb;
                        for (int k = 0; k < 3; k++) r[k] = (uint8_t)(((uint32_t)a[k] * wa + (uint32_t)b[k] * wb) / d);
                        r[3] = 255;
                    };
                    uint8_t pal[4][4];
                    std::memcpy(pal[0], p0, 4);
                    std::memcpy(pal[1], p1, 4);
                    if (c0 > c1) {
                        mix(p0, p1, 2, 1, pal[2]);
                        mix(p0, p1, 1, 2, pal[3]);
                    } else {
                        mix(p0, p1, 1, 1, pal[2]);
                        const uint8_t zero[4] = {0, 0, 0, 0};
                        std::memcpy(pal[3], zero, 4);
                    }
                    for (uint32_t y = 0; y < 4; y++) {
                        const uint8_t row = byte(o + 4 + y);
                        for (uint32_t x = 0; x < 4; x++) {
                            const uint32_t idx = (row >> (6 - 2 * x)) & 3;
                            put(x0 + sx + x, y0 + sy + y, pal[idx]);
                        }
                    }
                }
                off += 32;
            } else {
                for (uint32_t y = 0; y < bh; y++) {
                    for (uint32_t x = 0; x < bw; x++) {
                        const uint8_t px[4] = {255, 0, 255, 255};
                        put(x0 + x, y0 + y, px);
                    }
                }
                off += 32;
            }
        }
    }
}

void decode_texture(uint8_t format, uint32_t w, uint32_t h, const uint8_t* data, size_t dlen,
                    const std::vector<uint8_t>* tlut, uint8_t tlut_fmt, std::vector<uint8_t>& out) {
    out.resize((size_t)w * h * 4);  // decode_texture_to writes every byte (zeroes partial textures)
    if (!out.empty()) decode_texture_to(out.data(), format, w, h, data, dlen, tlut, tlut_fmt);
}

}  // namespace fepor::rt
