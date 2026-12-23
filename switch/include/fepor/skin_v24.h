// SPDX-License-Identifier: GPL-2.0-or-later
// V24: native kernels for the battle skinning loops f_8006d54c / f_8006d66c.
//
// Both transform, in place in the locked cache, a stream of big-endian s16
// vectors (GQR 0x08070807: s16, 8 fractional bits) by the 3x4 matrix in the
// paired-single registers f0..f7:
//   f0 = (m00, m10)  f2 = (m01, m11)  f4 = (m02, m12)  f6 = (t0, t1)
//   f1 = (m20,  - )  f3 = (m21,  - )  f5 = (m22,  - )  f7 = (t2,  - )
// out = m2 * z + (m1 * y + (m0 * x [+ t]))   (the generated operation order)
// stored as (row0, row1) in one pair and row2 as a single, truncated to s16.
// f_8006d54c adds t to every 2nd vector (position, normal, ...), f_8006d66c to
// every 4th. Gekko rounds each fused result to double and then to single; one
// single-precision fused rounding gives the same single except in rare
// double-rounding ties, and the result is then truncated to 1/256 units.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

namespace fepor::skin_v24 {

struct Mat {
    float r[3][4];  // row, (x, y, z, t)
};

inline int16_t load_be16(const uint8_t* p) {
    return (int16_t)(uint16_t)((uint16_t)p[0] << 8 | p[1]);
}
inline void store_be16(uint8_t* p, int16_t v) {
    p[0] = (uint8_t)((uint16_t)v >> 8);
    p[1] = (uint8_t)v;
}
// fcvtzs #8 to s64, then saturating narrows to s32 and s16 (battle_st)
inline int16_t quant(float v) {
    if (v != v) return 0;
    const double s = std::trunc((double)v * 256.0);
    if (s >= 32767.0) return 32767;
    if (s <= -32768.0) return -32768;
    return (int16_t)s;
}

// Transform n vectors at p (6 bytes each). every: 2 or 4 (translate the
// vectors whose index is a multiple of it).
inline void run(uint8_t* p, uint32_t n, const Mat& M, uint32_t every) {
    for (uint32_t j = 0; j < n; j++, p += 6) {
        const float x = (float)load_be16(p) * 0x1p-8f;
        const float y = (float)load_be16(p + 2) * 0x1p-8f;
        const float z = (float)load_be16(p + 4) * 0x1p-8f;
        const bool t = (j % every) == 0;
        int16_t o[3];
        for (int r = 0; r < 3; r++) {
            float a = t ? std::fma(M.r[r][0], x, M.r[r][3]) : M.r[r][0] * x;
            a = std::fma(M.r[r][1], y, a);
            a = std::fma(M.r[r][2], z, a);
            o[r] = quant(a);
        }
        store_be16(p, o[0]);
        store_be16(p + 2, o[1]);
        store_be16(p + 4, o[2]);
    }
}

}  // namespace fepor::skin_v24
