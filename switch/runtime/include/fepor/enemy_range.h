// SPDX-License-Identifier: GPL-2.0-or-later
// Shows on the map how many enemies can attack each tile: the darker, the more.
// The tiles, and who reaches them, come from the game's own code (GFEE01).
#pragma once

namespace fepor::rt {
/// The button for it was pressed.
void enemy_ranges_toggle();
}  // namespace fepor::rt
