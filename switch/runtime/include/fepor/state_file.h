// SPDX-License-Identifier: GPL-2.0-or-later
// Save states as files: slotN.state, packed, and slotN.jpg with the preview.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "fepor/state.h"

namespace fepor::rt {

/// `path` without an extension. An older state there is replaced once the new one is complete.
bool state_write(const std::string& path, const SavedState& state, int64_t time);
/// Null: no file, damaged, or made by a version whose states cannot be used.
std::shared_ptr<SavedState> state_read(const std::string& path);
/// Whether there is a state, and when it was made.
bool state_peek(const std::string& path, int64_t& time);
bool state_preview(const std::string& path, StatePicture& out);
bool state_remove(const std::string& path);

/// `from` averaged down (or repeated up) to w * h.
void state_scale(const StatePicture& from, uint32_t w, uint32_t h, uint8_t* rgba);

}  // namespace fepor::rt
