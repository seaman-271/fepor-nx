// SPDX-License-Identifier: GPL-2.0-or-later
// Runs the game's original instructions from guest memory. Only save states need it:
// the calls that were in progress when a state was made have no host stack any more,
// so they are finished one instruction at a time (state.cpp). Every function they
// call from then on is the generated one.
#pragma once

#include "fepor/ppc.h"

namespace fepor::rt {
/// Go on at `pc`, usually in the middle of a function. Returns only if the guest
/// thread does something no thread does: come back from its last function.
void interpret(fepor::Context& c, uint32_t pc);
}  // namespace fepor::rt
