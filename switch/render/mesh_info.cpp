// SPDX-License-Identifier: GPL-2.0-or-later
#include "mesh_info.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace fepor_nx {

void MeshInfo::build(const uint8_t* data, unsigned vertexCount, uint16_t* indices, bool real) {
    constexpr unsigned kHashSize = 128;
    constexpr float kFar = 1e30f;
    float low[3] = {kFar, kFar, kFar}, high[3] = {-kFar, -kFar, -kFar};
    uint16_t last[kHashSize]{};  // hash -> vertex + 1
    unique = 0;
    rigid = true;
    otherMatrix = false;
    for (Part& part : parts) part = {{kFar, kFar, kFar}, {-kFar, -kFar, -kFar}};
    for (unsigned i = 0; i < vertexCount; ++i) {
        const uint8_t* p = data + kVertexBytes * i;
        // Two vertices are the same only when all 24 bytes agree. A hash
        // collision just loses a repeat.
        const unsigned hash = (p[1] * 31u + p[3] * 17u + p[5] * 7u + p[0] * 13u + p[2] * 5u + p[4]) & (kHashSize - 1);
        if (last[hash] && !std::memcmp(data + kVertexBytes * (last[hash] - 1), p, kVertexBytes)) {
            indices[i] = last[hash] - 1;
            continue;
        }
        last[hash] = i + 1;
        indices[i] = i;
        ++unique;
        const unsigned matrix = real ? 0 : p[9];
        rigid = rigid && matrix == 0;
        otherMatrix = otherMatrix || matrix >= kMatrices;
        Part& part = parts[matrix < kMatrices ? matrix : 0];
        for (int j = 0; j < 3; ++j) {
            float x = (int16_t)(p[2 * j] << 8 | p[2 * j + 1]);  // big-endian position
            if (real) {
                const uint8_t* b = p + 4 * j;
                x = std::bit_cast<float>(uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | b[3]);
            }
            low[j] = std::min(low[j], x);
            high[j] = std::max(high[j], x);
            part.low[j] = std::min(part.low[j], x);
            part.high[j] = std::max(part.high[j], x);
        }
    }
    for (int j = 0; j < 3; ++j) {
        center[j] = .5f * (low[j] + high[j]);
        radius[j] = .5f * (high[j] - low[j]);
    }
}

bool MeshInfo::bounds(const fepor::rt::MapUniform& u, const float* viewport, GuestBox& box) const {
    if (!(u.nm[0][3] >= 0 && viewport[2] > 0 && viewport[3] > 0)) return false;
    const float positionScale = u.nm[0][3] > 0 ? u.nm[0][3] : 1.f;  // 0: float positions
    const bool wide = u.nm[2][3] < 0;  // 16-bit normals take the place of the matrix number
    if (!wide && otherMatrix) return false;
    box = GuestBox{1e6f, -1e6f, 1e6f, -1e6f};
    for (int matrix = 0; matrix < (wide ? 1 : kMatrices); ++matrix) {
        const Part& part = parts[matrix];
        if (!wide && part.low[0] > part.high[0]) continue;
        const float(*rows)[4] = u.pm;
        if (matrix) rows = &u.tex[0][0] + (matrix * 6 - 3);  // as in map.vert
        float middle[3], reach[3];
        for (int j = 0; j < 3; ++j) {
            middle[j] = rows[j][3];
            reach[j] = 0;
            for (int k = 0; k < 3; ++k) {
                const float m = rows[j][k] * positionScale;
                middle[j] += m * (wide ? center[k] : .5f * (part.low[k] + part.high[k]));
                reach[j] += std::abs(m) * (wide ? radius[k] : .5f * (part.high[k] - part.low[k]));
            }
        }
        const float nearW = -middle[2] - reach[2], farW = -middle[2] + reach[2];
        if (!(nearW > .01f && farW < 1e8f)) return false;
        float edge[2][2];
        for (int j = 0; j < 2; ++j) {
            // The projection of map.vert, as an interval.
            const float scale = u.proj[j][j] * (j ? -1.f : 1.f), bias = u.proj[j][2] * (j ? 1.f : -1.f);
            const float l = middle[j] * scale - reach[j] * std::abs(scale), h = middle[j] * scale + reach[j] * std::abs(scale);
            edge[j][0] = viewport[j] + (1.f + bias + l / (l < 0 ? nearW : farW)) * (.5f * viewport[j + 2]);
            edge[j][1] = viewport[j] + (1.f + bias + h / (h > 0 ? nearW : farW)) * (.5f * viewport[j + 2]);
            if (!(edge[j][0] > -1e6f && edge[j][1] < 1e6f)) return false;
        }
        box.left = std::min(box.left, edge[0][0] - 1.f), box.right = std::max(box.right, edge[0][1] + 1.f);
        box.top = std::min(box.top, edge[1][0] - 1.f), box.bottom = std::max(box.bottom, edge[1][1] + 1.f);
    }
    return true;
}

// Transforms the bounding box with the absolute matrix. Meshes with wide
// normals or several matrices, and those that cross the near plane, count as visible.
bool MeshInfo::outside(const fepor::rt::MapUniform& u, const float* viewport, int left, int top, int right,
                       int bottom) const {
    if (!rigid || !(u.nm[2][3] > 0 && u.nm[0][3] >= 0 && viewport[2] > 0 && viewport[3] > 0)) return false;
    float c[3], r[3];  // box in view space
    const float positionScale = u.nm[0][3] > 0 ? u.nm[0][3] : 1.f;
    for (int j = 0; j < 3; ++j) {
        const float* m = u.pm[j];
        c[j] = m[3];
        r[j] = 0;
        float error = std::abs(m[3]) + 1.f;
        for (int k = 0; k < 3; ++k) {
            const float v = m[k] * positionScale;
            c[j] += v * center[k];
            r[j] += std::abs(v) * radius[k];
            error += std::abs(v * center[k]);
        }
        r[j] += (error + r[j]) * 0.00002f;  // rounding
        if (!std::isfinite(c[j]) || !std::isfinite(r[j])) return false;
    }
    const float nearW = -c[2] - r[2], farW = -c[2] + r[2];
    if (!(nearW > .01f && std::isfinite(farW))) return false;
    for (int j = 0; j < 2; ++j) {
        // The projection of map.vert, as an interval with a margin of four guest pixels.
        const float scale = u.proj[j][j] * (j ? -1.f : 1.f);
        const float bias = u.proj[j][2] * (j ? 1.f : -1.f);
        const float l = c[j] * scale - r[j] * std::abs(scale), h = c[j] * scale + r[j] * std::abs(scale);
        const float low = l / (l < 0 ? nearW : farW), high = h / (h > 0 ? nearW : farW);
        if (!(std::abs(bias) < 16.f && std::isfinite(low) && std::isfinite(high))) return false;
        const float first = viewport[j] + (1.f + bias + low) * (.5f * viewport[j + 2]);
        const float last = viewport[j] + (1.f + bias + high) * (.5f * viewport[j + 2]);
        if (last < (j ? top : left) - 4.f || first > (j ? bottom : right) + 5.f) return true;
    }
    return false;
}

}  // namespace fepor_nx
