// SPDX-License-Identifier: GPL-2.0-or-later
// The small parchment panel between the HP bars in battle scenes. Its frame
// and letters are read from the player's disc image.
#pragma once

#include <cstdint>

#include "fepor/forecast.h"
#include "fepor/rt.h"

namespace fepor_nx {
constexpr int kForecastMaxW = 375, kForecastMaxH = 168;

/// Read the artwork. False (and no panel) when the disc does not have it.
bool forecast_load(const fepor::rt::Disc& disc);
bool forecast_ready();
/// Draw the panel into a tightly packed RGBA8 image for a screen of this height.
struct ForecastImage {
    int w, h;  // in screen pixels
};
ForecastImage forecast_render(uint8_t* pixels, int screenHeight, const fepor::rt::Forecast& f);
}  // namespace fepor_nx
