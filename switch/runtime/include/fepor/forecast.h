// SPDX-License-Identifier: GPL-2.0-or-later
// Hit, damage and critical chance of the two fighters, as the map's combat
// forecast shows them. The game plays out the whole fight before the battle scene
// starts, so they are taken after it has worked out both sides and before the
// first blow (GFEE01 801a5268, see port_edits.txt).
#pragma once

#include <cstdint>

namespace fepor {
void battle_forecast(const uint8_t* ram, uint32_t battle);  // called by the generated game code
}

namespace fepor::rt {
struct ForecastSide {
    uint8_t hit = 0, damage = 0, crit = 0;
    uint8_t strikes = 0;  // blows in the exchange; 0: cannot attack, the forecast shows dashes
    bool operator==(const ForecastSide&) const = default;
};
struct Forecast {
    ForecastSide left, right;
    bool operator==(const Forecast&) const = default;
};
/// The current battle's numbers, by side of the screen. False when there are none.
bool forecast(Forecast& out);
/// The battle scene is over: forget the numbers last returned. Scenes without a
/// fight, such as healing, then have none.
void forecast_done();
/// The numbers for a save state, and those of the state that was loaded (0: none).
uint64_t forecast_state();
void forecast_restore(uint64_t state);
}  // namespace fepor::rt
