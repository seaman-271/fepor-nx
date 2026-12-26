// SPDX-License-Identifier: GPL-2.0-or-later
#include "button_pictures.h"

#include <algorithm>
#include <cmath>
#include <iterator>

#include "button_font.h"
#include "controls.h"
#include "menu.h"
#include "png_image.h"
#include "sprite_layout.h"

namespace fepor_nx {
namespace {

constexpr uint32_t kCell = 128;  // of button_font.h
constexpr uint32_t kScale = 4;   // of the new pictures

// The cells after the buttons of controls.h.
enum : int { kStick = kSwitchButtonCount, kRightStick, kDpad, kStickUpDown, kStickLeftRight, kStickAll, kCells };
static_assert(kCells == kButtonCells);

struct Picture {
    uint16_t width, height;
    uint8_t format;
    uint64_t hash;
    int button;  // GcButton
};
constexpr Picture kPictures[] = {
    {24, 24, kGxC8, 0x08c664bb54e853b2, kPadB},    {24, 32, kGxC8, 0x8922668a727c3125, kPadX},
    {32, 24, kGxC8, 0x72e4218d3a411978, kPadY},    {48, 24, kGxC8, 0xecaaf2400e91dfd4, kPadZ},
    {64, 64, kGxRgb5a3, 0x93d9c08b498485e9, kPadA}, {16, 16, kGxC8, 0x7fbb02a6a2e39c47, kPadStart},
};
static_assert(std::size(kPictures) == ButtonPictures::kStrip);

int button(int action) { return controls().button[action].load(std::memory_order_relaxed); }

struct Canvas {
    std::unique_ptr<uint8_t[]> rgba;
    uint32_t width, height;

    // A cell as a square around a point.
    void draw(const uint8_t* cells, int cell, float x, float y, float size) {
        const uint8_t* from = cells + size_t(cell) * kCell * kCell * 4;
        const float step = kCell / size, left = x - size / 2, top = y - size / 2;
        for (int py = std::max(int(top), 0); py < std::min(int(top + size + 1), int(height)); py++) {
            for (int px = std::max(int(left), 0); px < std::min(int(left + size + 1), int(width)); px++) {
                const float u = std::clamp((px + .5f - left) * step - .5f, 0.f, kCell - 1.001f);
                const float v = std::clamp((py + .5f - top) * step - .5f, 0.f, kCell - 1.001f);
                const int iu = int(u), iv = int(v);
                const float fu = u - iu, fv = v - iv;
                const float weight[4] = {(1 - fu) * (1 - fv), fu * (1 - fv), (1 - fu) * fv, fu * fv};
                float sum[3] = {}, alpha = 0;
                for (int k = 0; k < 4; k++) {
                    const uint8_t* p = from + (size_t(iv + (k >> 1)) * kCell + iu + (k & 1)) * 4;
                    const float a = weight[k] * p[3];
                    alpha += a;
                    for (int c = 0; c < 3; c++) sum[c] += a * p[c];
                }
                if (alpha < .5f) continue;
                // Over what is there.
                uint8_t* to = rgba.get() + (size_t(py) * width + px) * 4;
                const float under = to[3] * (1 - alpha / 255), all = alpha + under;
                for (int c = 0; c < 3; c++) to[c] = uint8_t((sum[c] + to[c] * under) / all + .5f);
                to[3] = uint8_t(std::min(all + .5f, 255.f));
            }
        }
    }
    // The soft disc behind the A of the map's display.
    void glow(float inner) {
        const float middle = width / 2.f;
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < width; x++) {
                const float r = std::hypot(x + .5f - middle, y + .5f - middle);
                if (r >= middle) continue;
                const float t = std::clamp((r - inner) / (middle - inner), 0.f, 1.f);
                uint8_t* p = rgba.get() + (size_t(y) * width + x) * 4;
                p[0] = p[1] = p[2] = 150;
                p[3] = uint8_t(12 + 44 * std::sin(3.1416f * t));
            }
        }
    }
};

}  // namespace

int ButtonPictures::find(uint8_t format, uint32_t width, uint32_t height, const uint8_t* data, size_t size) const {
    for (const Picture& p : kPictures)
        if (p.format == format && p.width == width && p.height == height && texture_hash(data, size) == p.hash)
            return int(&p - kPictures);
    return -1;
}

uint64_t ButtonPictures::setting() {
    if (!menu_state().prompts.load(std::memory_order_relaxed)) return 0;
    uint64_t all = 1;
    for (int i = 0; i < kPadButtons; i++) all = all * kSwitchButtonCount + uint64_t(button(i));
    return all;
}

std::shared_ptr<const PackImage> ButtonPictures::image(int which) {
    if (!cells_) {
        PngImage png;
        if (png_read(kButtonPng, sizeof kButtonPng, 8192, 0, png)) return nullptr;
        cells_ = std::move(png.rgba);
    }
    const bool strip = which == kStrip;
    Canvas canvas;
    canvas.width = (strip ? kStripWidth : kPictures[which].width) * kScale;
    canvas.height = (strip ? kIcon : kPictures[which].height) * kScale;
    canvas.rgba.reset(new uint8_t[size_t(canvas.width) * canvas.height * 4 +
                                  PackImage::smaller_bytes(canvas.width, canvas.height)]());
    if (strip) {
        constexpr float kSize = kIcon * kScale;
        const auto put = [&](int cell, float column, float size = .92f) {
            canvas.draw(cells_.get(), cell, (column - kFirst) * kSize, kSize / 2, size * kSize);
        };
        put(button(kPadA), 7.5f);
        put(button(kPadB), 8.5f);
        put(kRightStick, 9.5f);
        put(button(kPadY), 10.5f);
        put(button(kPadX), 11.5f);
        put(kStick, 12.5f);
        put(button(kPadL), 14.f);  // two icons wide, like R and Z
        put(button(kPadR), 16.f);
        put(kDpad, 17.5f);
        put(button(kPadStart), 18.5f);
        put(button(kPadZ), 20.f);
        put(kStickUpDown, 21.5f, .96f);
        put(kStickLeftRight, 22.5f, .96f);
        put(kStickAll, 24.5f, .96f);
    } else {
        const Picture& p = kPictures[which];
        float size = float(std::min(canvas.width, canvas.height)) * .96f;
        if (p.button == kPadA) {
            size *= .52f;  // as large as the green one
            canvas.glow(size / 2);
        }
        canvas.draw(cells_.get(), button(p.button), canvas.width / 2.f, canvas.height / 2.f, size);
    }
    auto made = std::make_shared<PackImage>();
    made->make_levels(std::move(canvas.rgba), canvas.width, canvas.height);
    return made;
}

ButtonPictures& button_pictures() {
    static ButtonPictures pictures;
    return pictures;
}

}  // namespace fepor_nx
