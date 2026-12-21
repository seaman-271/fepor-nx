// SPDX-License-Identifier: GPL-2.0-or-later
// TEV combiner -> GLSL 460 for deko3d's uam compiler: a port of
// reference/fepor-recomp/crates/gx/src/tev.rs (WGSL generation). The fragment
// shader bakes the stage structure (inputs, operations, destinations, texture
// and channel selection, swap tables, alpha test) into the source; the colour
// registers, KONST colours and alpha test references are uniforms, so draws
// that only change colours share a shader.
#pragma once

#include <cstdint>
#include <string>

#include "fepor/rt.h"

namespace fepor::rt {

// std140 uniform block, 36 floats (144 bytes):
//   regs[4]  vec4 PREV, COLOR0, COLOR1, COLOR2
//   konst[4] vec4 KONST0..KONST3 (8-bit / 255)
//   atest    vec4 (ref0, ref1, 0, 0)
inline constexpr int kTevUniformFloats = 4 * 4 + 4 * 4 + 4;

// Shader variant identity: everything baked into the generated source
// (same fields and hash as tev.rs::shader_key, with the stage count clamped to 16).
uint64_t tev_shader_key(const GxRenderState& s);

// Uniform block values (REG / 255, KONST / 255, alpha test references 0..255).
void tev_uniforms(const GxRenderState& s, float out[kTevUniformFloats]);

// Number of texture coordinate sets the fragment shader reads (0..8): one more
// than the highest set used by a textured stage, 0 when none is textured.
int tev_tex_inputs(const GxRenderState& s);

// GLSL 460 sources for uam:
//   fragment: binding 0 = Tev uniform block, binding m (0..7) = sampler2D t{m};
//             inputs 0/1 = colours, 2+k = texture coordinate set k
//   vertex:   attributes 0 = clip position (vec4 f32), 1/2 = colours (UNORM8x4),
//             3+k = texture coordinate set k (vec3 f32); outputs 0/1 = colours,
//             2+k = texture coordinate set k (n_uv = 0..8 sets)
std::string tev_glsl_frag(const GxRenderState& s);
std::string tev_glsl_vert(int n_uv);

// Bytes per vertex with n_uv texture coordinate sets (pos 16, colours 8, uvs from 24),
// as tev.rs::vertex_stride. The deko3d vertex buffer uses this layout.
inline constexpr int tev_vertex_stride(int n_uv) { return 24 + 12 * n_uv; }

}  // namespace fepor::rt
