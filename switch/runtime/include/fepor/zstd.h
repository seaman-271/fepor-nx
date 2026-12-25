// SPDX-License-Identifier: GPL-2.0-or-later
// Zstandard decompression (RFC 8878), for .rvz disc images.
#pragma once

#include <cstddef>
#include <cstdint>

namespace fepor::rt {
constexpr size_t kZstdSlack = 8;  // readable bytes needed behind the input
constexpr size_t kZstdError = SIZE_MAX;
/// Unpacks one frame. Returns its size, or kZstdError when the data is damaged or needs
/// more than `room` bytes.
size_t zstd_unpack(const uint8_t* in, size_t size, uint8_t* out, size_t room);
}  // namespace fepor::rt
