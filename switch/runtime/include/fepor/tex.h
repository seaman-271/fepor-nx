// SPDX-License-Identifier: GPL-2.0-or-later
// GX texture decode (texture.rs): shared by the CPU software renderer and the
// Switch renderer's texture snapshot code.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace fepor::rt {

uint64_t fnv1a(const uint8_t* d, size_t n);
// Bytes of GX texture data in RAM for this format and size.
size_t image_size(uint8_t format, uint32_t w, uint32_t h);
// Bytes of RAM written by an EFB copy in this GX copy format (the low nibble of
// the format passed to GXSetTexCopyDst) and size. The 8-bit channel copies
// GX_CTF_A8/R8/G8/B8 are written as I8 textures (8x4 tiles, 32 bytes: 1 byte
// per texel); image_size() would size those unknown format numbers as 16-bit.
size_t copy_image_size(uint8_t format, uint32_t w, uint32_t h);
// Decode a GX texture to w*h RGBA8 (row 0 is the top row). Indexed formats use
// tlut (big-endian 16-bit entries) with the tlut format (0 IA8, 1 RGB565, else RGB5A3).
void decode_texture(uint8_t format, uint32_t w, uint32_t h, const uint8_t* data, size_t dlen,
                    const std::vector<uint8_t>* tlut, uint8_t tlut_fmt, std::vector<uint8_t>& out);
// Same decode into a caller-provided w*h*4 buffer. Whole-tile textures write
// every pixel (no zero fill needed before the call); partial textures zero the
// buffer first.
void decode_texture_to(uint8_t* dst, uint8_t format, uint32_t w, uint32_t h, const uint8_t* data, size_t dlen,
                       const std::vector<uint8_t>* tlut, uint8_t tlut_fmt);

}  // namespace fepor::rt
