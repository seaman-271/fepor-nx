// SPDX-License-Identifier: GPL-2.0-or-later
// Shows on the map every tile an enemy can attack, as if the player had marked them all
// with A: the game (GFEE01) finds the tiles, draws them and plays the sounds.
#pragma once

namespace fepor::rt {
/// The button for it was pressed.
void enemy_ranges_toggle();
/// Another state of the game was loaded (its thread): look at the enemies again.
void enemy_ranges_forget();
}  // namespace fepor::rt
