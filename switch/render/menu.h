// SPDX-License-Identifier: GPL-2.0-or-later
// Settings menu state and the small software-drawn overlay used by the renderer.
#pragma once

#include <atomic>
#include <cstdint>

namespace fepor_nx {

void menu_action(int move,int change,bool accept);
void menu_tab(int step);  // V39: L and R
void menu_texture(unsigned char*,unsigned,unsigned,int);
struct MenuState {
    std::atomic<int> text{0}, ui{0}, counter{0}, custom{0}, row{0};
    std::atomic<int> mips{1};  // V9: settings.ini "mips" (1 GX mipmaps, 0 base level only)
    std::atomic<int> efbcomp{1};  // V13: settings.ini "efbcomp" (1 compressed EFB colour, 0 uncompressed; no measured difference)
    std::atomic<int> chunk{1};    // V15: settings.ini "chunk" (1 chunked submission, 0 end of frame)
    std::atomic<int> spec{1};     // V19: settings.ini "spec" (1 specialised TEV shaders, 0 generic)
    std::atomic<int> docked{0};     // V33: 1080p picture on the handheld screen
    std::atomic<int> movie{0};      // V39: movies at 0 original 4:3, 1 stretched, 2 zoomed
    std::atomic<int> film{1};       // V40: remove the movies' interlacing lines (movie_film.h)
    std::atomic<int> skiplogos{0};  // V33: applied to the guest at boot
    std::atomic<bool> confirm{false}, save{false};
    std::atomic<bool> quit{false};  // V33: "Exit game": leave the main loop
    std::atomic<unsigned> loaded{0};

    std::atomic<unsigned> fps{0}; // presented frames, independent of SaltyNX
    std::atomic<bool> open{false};       // true while the settings menu is shown
    std::atomic<uint32_t> revision{1};   // changes whenever the menu picture changes
};

MenuState& menu_state();

// Read/write sdmc:/switch/fepor-nx/settings.ini.
void menu_load();
void menu_save();

const char* resolution_label(int index);      // "480P", "720P", "1080P"

// Draw the settings window (open) or the small FPS badge into a tightly packed
// RGBA8 image and return its size. One image pixel is one screen pixel; big
// selects the 1080p sizes. docked greys out the options for handheld mode.
struct MenuImage {
    int w, h;
};
constexpr int kMenuMaxW = 930;
constexpr int kMenuMaxH = 800;
MenuImage menu_render(uint8_t* pixels, bool open, bool big, bool docked);

}  // namespace fepor_nx
