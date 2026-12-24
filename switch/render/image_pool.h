// SPDX-License-Identifier: GPL-2.0-or-later
// One GPU memory block that images are placed in one after the other.
#pragma once

#include <cstdint>
#include <deko3d.h>

namespace fepor_nx {

struct ImageSpec {
    DkImageFormat format;
    uint32_t flags;
    uint32_t width, height;
};

// Size of a block that holds these images. deko3d's own layout decides it:
// compressed images take whole 64 KiB pages, so width * height * 4 is too small.
uint32_t image_pool_size(DkDevice device, const ImageSpec* specs, uint32_t count);

DkMemBlock create_block(DkDevice device, uint32_t bytes, uint32_t flags);
void destroy_block(DkMemBlock& block);

struct ImagePool {
    DkMemBlock mem = nullptr;
    DkGpuAddr gpu = 0;
    uint32_t used = 0;
    uint32_t size = 0;

    bool create(DkDevice device, uint32_t bytes);
    bool make(DkDevice device, const ImageSpec& spec, DkImage& image, DkImageView& view);
    void destroy();
};

}  // namespace fepor_nx
