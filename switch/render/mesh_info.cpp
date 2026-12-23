// SPDX-License-Identifier: GPL-2.0-or-later
#include "mesh_info.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace fepor_nx {

void MeshInfo::build(const uint8_t* data, unsigned vertexCount, uint16_t* indices) {
    constexpr unsigned kHashSize = 128;
    int low[3] = {32767, 32767, 32767}, high[3] = {-32768, -32768, -32768};
    uint16_t last[kHashSize]{};  // hash -> vertex + 1
    unique = 0;
    rigid = true;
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
        rigid = rigid && p[9] == 0;  // matrix index
        for (int j = 0; j < 3; ++j) {
            const int x = (int16_t)(p[2 * j] << 8 | p[2 * j + 1]);  // big-endian position
            low[j] = std::min(low[j], x);
            high[j] = std::max(high[j], x);
        }
    }
    for (int j = 0; j < 3; ++j) {
        center[j] = .5f * (low[j] + high[j]);
        radius[j] = .5f * (high[j] - low[j]);
    }
}

// Transforms the bounding box with the absolute matrix. Meshes with wide
// normals or several matrices, and those that cross the near plane, count as visible.
bool MeshInfo::outside(const fepor::rt::MapUniform& u, const float* viewport, int left, int top, int right,
                       int bottom) const {
    if (!rigid || !(u.nm[2][3] > 0 && u.nm[0][3] > 0 && viewport[2] > 0 && viewport[3] > 0)) return false;
    float c[3], r[3];  // box in view space
    const float positionScale = u.nm[0][3];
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
