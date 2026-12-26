// SPDX-License-Identifier: GPL-2.0-or-later
// Reads .png pictures: every colour type and depth, interlaced or not.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace fepor_nx {

struct PngImage {
    uint32_t width = 0, height = 0;
    std::unique_ptr<uint8_t[]> rgba;  // width * height * 4
};

// Returns what is wrong with the file, or null. Pictures of more than maxSide pixels are refused.
// spare: bytes after the picture to allocate for the caller.
const char* png_read(const uint8_t* file, size_t size, uint32_t maxSide, size_t spare, PngImage& out);

// The size only. Returns false when it is no .png file.
bool png_size(const uint8_t* file, size_t size, uint32_t& width, uint32_t& height);

}  // namespace fepor_nx
