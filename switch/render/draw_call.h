// SPDX-License-Identifier: GPL-2.0-or-later
// What on_draw() and its helpers pass along about one GX draw.
#pragma once

#include "renderer.h"

namespace fepor_nx {

struct DrawCall {
    DrawCall(const Event& event, const DrawTraits& t)
        : ev(event), st(*event.state), traits(t), map(event.map.get()), setup(event.setup.get()), viewport(event.state->viewport) {}
    DrawCall(const DrawCall&) = delete;

    const Event& ev;
    const GxRenderState& st;
    const DrawTraits& traits;
    const fepor::rt::MapMesh* map;    // vertices the GPU transforms, or null: ev.verts
    const fepor::rt::MapSetup* setup;  // with map

    size_t input_vertices() const { return map ? map->count : ev.verts.size(); }
    bool flat() const { return !map && !st.perspective; }

    // Vertices. Quads become two triangles each.
    DkPrimitive prim = DkPrimitive_Triangles;
    size_t vertexCount = 0;
    uint32_t stride = 0;
    uint32_t vertex_bytes() const { return uint32_t(vertexCount) * stride; }
    DkGpuAddr vertexAddr = 0;
    bool indexed = false;  // 16-bit indices follow the vertices

    // Scissor in guest pixels (inclusive) and in output pixels.
    int left = 0, top = 0, right = 0, bottom = 0;
    int pixelLeft = 0, pixelTop = 0, pixelRight = 0, pixelBottom = 0;

    // The draw changes nothing outside this part, see alpha_area.cpp.
    bool limited = false;
    GuestBox limit;

    // Filled by upload_sprite_vertices() when every quad is a known kind of sprite.
    bool sharp = false;       // choose the sampler by the menu's settings, not by GX
    bool areaFilter = false;  // average the texels under a pixel
    bool text = false;
    bool portrait = false;
    uint32_t buttonStrip = 0;  // the texture to use instead, see use_button_strip()
    bool mirrorS = false;  // go on with the mirrored texture beyond its sides

    // Filled by choose_textures().
    DkResHandle handles[8];
    // Per map: u scale, v scale, then 1 and the wrap modes for an EFB copy, or
    // -width and height for the area filter.
    float ownScale[8][4];
    const float (*texScale)[4] = ownScale;  // or the last run's
    bool texturesReused = false;
    bool movie = false;
    uint32_t uvPick = 0;  // coordinate set of a one-stage draw

    // Filled by correct_viewport() and the upload functions.
    const float* viewport;
    float correctedViewport[4];
    VertUbo common;
    DkGpuAddr vertexUbo = 0, stateUbo = 0;

    bool fogged() const { return st.fog.on(); }
    // The exponential curves are only in the generic shaders.
    bool fog_curve() const { return st.fog.a[3] > 3.f; }
    bool one_stage_kind() const { return traits.shaderKind == kOneStage || traits.shaderKind == kFast; }
    bool direct = false;  // one of the shaders for an exact formula
};

// Primitive type and vertex count for deko3d. False when nothing is left to draw.
bool set_topology(DrawCall& d);

// A draw with CPU vertices, seen as 2D quads.
struct SpriteBatch {
    const GxTextureDesc* tex = nullptr;  // when the draw shows exactly one game texture
    bool battle = false;                 // part of the battle screen's display
    bool talk = false;                   // drawn over a 3D scene, so it may belong to a talk box
    bool talkPanel = false;              // may be the background of one
    bool windows = false;                // may belong to a map window
    bool base = false;                   // part of a screen of the base
    bool place = false;                  // picture of a place in a cutscene, wider than 4:3
    bool placeName = false;              // may belong to the name of that place
    bool sharpen = false;                // every quad is a known kind of sprite
    bool filler = false;                 // the tiles that fill a window
    SpriteHints hints;
    bool any() const { return tex || battle || talk || base; }

    // Quads whose place is fixed because their line of text crosses the middle.
    static constexpr size_t kMaxRunQuads = 512;
    bool hasRuns = false;
    bool inCentredRun[kMaxRunQuads];

    // The current quad.
    SpriteCell cell;
    SpriteRect rect;
    bool grow = false;   // cover a sixteenth of a pixel more on every side
    bool lower = false;  // move down by that much
    bool align = false;  // put the edges on whole pixels

    // Collected over all quads.
    bool allKnown = false, anyKnown = false;
    bool wholeTexels = true;  // every source rectangle starts and ends between texels
    bool photo = false;
    unsigned faceTiles = 0;
    int shiftLeft = 0, shiftRight = 0;  // last shift in each direction
};

}  // namespace fepor_nx
