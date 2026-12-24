// SPDX-License-Identifier: GPL-2.0-or-later
// Which Switch button stands for each GameCube button (Controls tab).
#pragma once

#include <atomic>

namespace fepor_nx {

// GameCube buttons that can be moved, and the port's own: the enemies' range. The
// D-pad and the sticks stay.
enum GcButton { kPadA, kPadB, kPadX, kPadY, kPadZ, kPadL, kPadR, kPadStart, kPadRange, kPadButtons };

// Switch buttons they can move to. Minus is left out: it always opens the menu.
constexpr const char* kSwitchButtons[] = {"A",  "B",  "X",    "Y",          "L",          "R",
                                          "ZL", "ZR", "Plus", "Left stick", "Right stick"};
constexpr int kSwitchButtonCount = sizeof kSwitchButtons / sizeof *kSwitchButtons;
constexpr int kDefaultButtons[kPadButtons] = {0, 1, 2, 3, 5, 6, 7, 8, 4};

struct Controls {
    std::atomic<int> button[kPadButtons]{0, 1, 2, 3, 5, 6, 7, 8, 4};  // index into kSwitchButtons
    std::atomic<int> flipX{0}, flipY{0};                           // C stick
    std::atomic<int> waiting{-1};                                  // GcButton that takes the next press, or -1

    // Two actions never share a button: the other one gets the button that became free.
    void assign(int action, int to) {
        const int from = button[action].load();
        for (auto& other : button)
            if (other.load() == to) other = from;
        button[action] = to;
    }
    // Settings from before there was an enemy range may use its button already.
    void free_range_button() {
        const auto used = [&](int b) {
            for (int i = 0; i < kPadButtons; i++)
                if (i != kPadRange && button[i].load() == b) return true;
            return false;
        };
        for (int b = kDefaultButtons[kPadRange], n = 0; n < kSwitchButtonCount; n++, b = (b + 1) % kSwitchButtonCount)
            if (!used(b)) {
                if (used(button[kPadRange])) button[kPadRange] = b;
                return;
            }
    }
    void reset() {
        for (int i = 0; i < kPadButtons; i++) button[i] = kDefaultButtons[i];
        flipX = flipY = 0;
    }
};

Controls& controls();

}  // namespace fepor_nx
