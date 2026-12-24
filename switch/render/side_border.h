// SPDX-License-Identifier: GPL-2.0-or-later
// Carved stone beside pictures that are 4:3 (conversations, chapter titles).
#pragma once

#include <cstdint>

#include "fepor/rt.h"

namespace fepor_nx {
constexpr int kBorderMaxW = 288, kBorderMaxH = 1080;

/// Read the artwork. False (and no borders) when the disc does not have it.
bool border_load(const fepor::rt::Disc& disc);
bool border_ready();
/// Draw the left border into a tightly packed RGBA8 image and return its width in
/// pixels. The right one is its mirror image. It covers the black side and fades
/// out over the picture, except beside a dialogue box, which has its own frame.
int border_render(uint8_t* pixels, int screenHeight, bool dialogueBox);
}  // namespace fepor_nx
