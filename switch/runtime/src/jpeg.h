// SPDX-License-Identifier: GPL-2.0-or-later
// The preview pictures of save states: baseline JPEG, colour at half size.
#pragma once

#include <cstdint>
#include <vector>

namespace fepor::rt {

std::vector<uint8_t> jpeg_encode(const uint8_t* rgba, uint32_t w, uint32_t h, int quality);
/// Baseline files up to 1280 x 1280 with one or three components. False: something else.
bool jpeg_decode(const uint8_t* data, size_t size, std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h);

}  // namespace fepor::rt
