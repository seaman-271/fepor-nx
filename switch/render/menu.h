// SPDX-License-Identifier: GPL-2.0-or-later
// Settings menu state and the small software-drawn overlay used by the renderer.
#pragma once

#include <atomic>
#include <cstdint>

namespace fepor_nx {

struct MenuState {
    std::atomic<bool> open{false};       // true while the settings menu is shown
    std::atomic<int> resolution{0};      // 0 = 480p, 1 = 720p, 2 = 1080p
    std::atomic<uint32_t> revision{1};   // changes whenever the menu picture changes
};

MenuState& menu_state();

// Read/write sdmc:/switch/FEPoR-Switch/settings.cfg.
void menu_load();
void menu_save();

const char* resolution_label(int index);      // "480P", "720P", "1080P"

// Draw the settings panel into a 640x240 RGBA8 buffer (transparent background).
constexpr int kMenuTextureW = 640;
constexpr int kMenuTextureH = 240;
void menu_render_overlay(uint8_t* rgba);

}  // namespace fepor_nx
