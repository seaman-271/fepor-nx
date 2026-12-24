// SPDX-License-Identifier: GPL-2.0-or-later
// The two lookup tables of SMAA, computed when the game starts.
#pragma once

#include <cstdint>

namespace fepor_nx {

constexpr uint32_t kSmaaAreaSize = 80;                     // square, two bytes per texel
constexpr uint32_t kSmaaEndsW = 66, kSmaaEndsH = 33;       // one byte per texel

/// How much of a pixel a line covers above and below the edge, by the distances
/// to the line's two ends and by what the ends look like.
void smaa_area_table(uint8_t* out);
/// How far the end of a line is from the last filtered sample, 127 per pixel.
/// Left half: searching to the left or up, right half: to the right or down.
void smaa_ends_table(uint8_t* out);

}  // namespace fepor_nx
