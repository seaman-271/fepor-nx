// SPDX-License-Identifier: GPL-2.0-or-later
// Facts about one packed mesh: which vertices repeat, and how large it is.
#pragma once

#include <cstdint>

#include "fepor/rt.h"
#include "sprite_layout.h"

namespace fepor_nx {

// Kept per frame slot. The packet's bytes stay in that slot and are compared
// before this is used again.
struct MeshInfo {
    static constexpr uint32_t kMaxVertices = 128;
    static constexpr uint32_t kVertexBytes = 24;

    uint32_t offset = 0, count = 0;
    uint32_t unique = 0;      // vertices left after dropping repeated ones
    uint64_t generation = 0;  // frame of the slot that last drew it
    uint64_t mesh = 0;        // MapMesh::id of the vertices, and what they were drawn as
    fepor::rt::GxPrim prim = fepor::rt::GxPrim::Triangles;
    float center[3]{}, radius[3]{};
    bool rigid = false;  // every vertex uses the first matrix
    // The same box for the vertices of each matrix. The uniform block has room for three.
    static constexpr int kMatrices = 3;
    struct Part {
        float low[3], high[3];
    };
    Part parts[kMatrices];
    bool otherMatrix = false;

    // `real`: float positions (a position scale of 0), else 16-bit ones.
    void build(const uint8_t* data, unsigned vertexCount, uint16_t* indices, bool real);
    // Entirely outside the scissor rectangle (guest pixels, inclusive).
    bool outside(const fepor::rt::MapUniform& u, const float* viewport, int left, int top, int right, int bottom) const;
    // Where the mesh is on the screen, or a larger box. False when that is not known.
    bool bounds(const fepor::rt::MapUniform& u, const float* viewport, GuestBox& box) const;
    // Drawing through indices is worth it when a fifth of the vertices repeat.
    bool worth_indexing() const { return unique * 5 <= count * 4; }
};

}  // namespace fepor_nx
