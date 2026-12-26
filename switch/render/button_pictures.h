// SPDX-License-Identifier: GPL-2.0-or-later
// Switch buttons in place of the GameCube ones in the game's menus. They follow the Controls tab.
//
// The game has them in two forms: as pictures of their own in the display at the lower right of
// the map, and on the sheet with all small icons. For the sheet there is a strip with only the
// buttons; draws that show nothing else take that (Renderer::use_button_strip).
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "texture_pack.h"

namespace fepor_nx {

class ButtonPictures {
public:
    // The sheet: 32 x 9 icons of 24 pixels. The buttons are in the second row.
    static constexpr uint32_t kSheetWidth = 768, kSheetHeight = 216, kIcon = 24;
    static constexpr int kFirst = 7, kLast = 24;  // columns
    static constexpr int kNotAButton = 23;
    static constexpr uint32_t kStripWidth = (kLast - kFirst + 1) * kIcon;
    static constexpr int kStrip = 6;  // for image()

    // Which of the pictures of the map's display a texture is, or -1.
    int find(uint8_t format, uint32_t width, uint32_t height, const uint8_t* data, size_t size) const;
    // For the buttons as they are set now.
    std::shared_ptr<const PackImage> image(int which);
    // Changes when the player changes the buttons or the option: textures made before are old. 0: GameCube buttons.
    static uint64_t setting();

private:
    std::unique_ptr<uint8_t[]> cells_;
};

ButtonPictures& button_pictures();

}  // namespace fepor_nx
