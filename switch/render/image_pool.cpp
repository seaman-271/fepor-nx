// SPDX-License-Identifier: GPL-2.0-or-later
#include "image_pool.h"

namespace fepor_nx {

namespace {

uint32_t align_memblock_size(uint64_t bytes) {
    return (uint32_t)((bytes + DK_MEMBLOCK_ALIGNMENT - 1u) & ~(uint64_t)(DK_MEMBLOCK_ALIGNMENT - 1u));
}

uint64_t align_up(uint64_t offset, uint64_t alignment) { return (offset + alignment - 1) / alignment * alignment; }

DkImageLayout image_layout(DkDevice device, const ImageSpec& spec) {
    DkImageLayoutMaker maker;
    dkImageLayoutMakerDefaults(&maker, device);
    maker.flags = spec.flags;
    maker.format = spec.format;
    maker.dimensions[0] = spec.width;
    maker.dimensions[1] = spec.height;
    maker.dimensions[2] = 1;
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &maker);
    return layout;
}

}  // namespace

DkMemBlock create_block(DkDevice device, uint32_t bytes, uint32_t flags) {
    DkMemBlockMaker maker;
    dkMemBlockMakerDefaults(&maker, device, bytes);
    maker.flags = flags;
    return dkMemBlockCreate(&maker);
}

void destroy_block(DkMemBlock& block) {
    if (block) dkMemBlockDestroy(block);
    block = nullptr;
}

uint32_t image_pool_size(DkDevice device, const ImageSpec* specs, uint32_t count) {
    uint64_t used = 0;
    for (uint32_t i = 0; i < count; i++) {
        const DkImageLayout layout = image_layout(device, specs[i]);
        used = align_up(used, dkImageLayoutGetAlignment(&layout)) + dkImageLayoutGetSize(&layout);
    }
    return align_memblock_size(used + (64u << 10));
}

bool ImagePool::create(DkDevice device, uint32_t bytes) {
    bytes = align_memblock_size(bytes);
    DkMemBlockMaker maker;
    dkMemBlockMakerDefaults(&maker, device, bytes);
    maker.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    mem = dkMemBlockCreate(&maker);
    if (!mem) return false;
    gpu = dkMemBlockGetGpuAddr(mem);
    size = bytes;
    return true;
}

bool ImagePool::make(DkDevice device, const ImageSpec& spec, DkImage& image, DkImageView& view) {
    const DkImageLayout layout = image_layout(device, spec);
    const uint32_t bytes = (uint32_t)dkImageLayoutGetSize(&layout);
    const uint32_t offset = (uint32_t)align_up(used, dkImageLayoutGetAlignment(&layout));
    if (offset + bytes > size) return false;
    dkImageInitialize(&image, &layout, mem, offset);
    dkImageViewDefaults(&view, &image);
    used = offset + bytes;
    return true;
}

void ImagePool::destroy() {
    if (mem) dkMemBlockDestroy(mem);
    *this = ImagePool{};
}

}  // namespace fepor_nx
