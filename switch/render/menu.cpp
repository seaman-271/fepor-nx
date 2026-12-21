// SPDX-License-Identifier: GPL-2.0-or-later
#include "menu.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace fepor_nx {
namespace {

constexpr const char* kSettingsPath = "sdmc:/switch/FEPoR-Switch/settings.cfg";

struct Glyph {
    char c;
    uint8_t rows[7];
};

// 5x7 pixel font, bit 4 = leftmost column.
const Glyph kFont[] = {
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
    {'>', {0x10, 0x08, 0x04, 0x02, 0x04, 0x08, 0x10}},
    {':', {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00}},
    {'/', {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10}},
    {'-', {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}},
    {'(', {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02}},
    {')', {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08}},
    {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x04}},
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}},
    {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'2', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}},
    {'3', {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}},
    {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}},
    {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
    {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}},
    {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}},
    {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
    {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},
    {'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},
    {'D', {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}},
    {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},
    {'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}},
    {'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0E}},
    {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'I', {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'J', {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}},
    {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}},
    {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}},
    {'N', {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}},
    {'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},
    {'Q', {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}},
    {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
    {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}},
    {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
    {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}},
    {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}},
    {'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}},
    {'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}},
    {'Z', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}},
};

const Glyph* find_glyph(char c) {
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    for (const Glyph& g : kFont)
        if (g.c == c) return &g;
    return &kFont[0];
}

void put_pixel(uint8_t* p, int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (x < 0 || x >= kMenuTextureW || y < 0 || y >= kMenuTextureH) return;
    uint8_t* d = p + ((size_t)y * kMenuTextureW + x) * 4;
    d[0] = r; d[1] = g; d[2] = b; d[3] = a;
}

void fill_rect(uint8_t* p, int x0, int y0, int x1, int y1, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) put_pixel(p, x, y, r, g, b, a);
}

int text_width(const char* s, int scale) {
    return (int)std::strlen(s) * 6 * scale - scale;
}

void draw_text(uint8_t* p, int x, int y, int scale, const char* s, uint8_t r, uint8_t g, uint8_t b) {
    for (; *s; s++, x += 6 * scale) {
        const Glyph* gl = find_glyph(*s);
        for (int row = 0; row < 7; row++)
            for (int col = 0; col < 5; col++) {
                if ((gl->rows[row] & (0x10 >> col)) == 0) continue;
                for (int sy = 0; sy < scale; sy++)
                    for (int sx = 0; sx < scale; sx++) put_pixel(p, x + col * scale + sx, y + row * scale + sy, r, g, b, 255);
            }
    }
}

void draw_centered(uint8_t* p, int y, int scale, const char* s, uint8_t r, uint8_t g, uint8_t b) {
    draw_text(p, (kMenuTextureW - text_width(s, scale)) / 2, y, scale, s, r, g, b);
}

}  // namespace

MenuState& menu_state() {
    static MenuState s;
    return s;
}

const char* resolution_label(int index) {
    return index == 2 ? "1080P" : index == 1 ? "720P" : "480P";
}

void menu_load() {
    MenuState& s = menu_state();
    int fd = ::open(kSettingsPath, O_RDONLY);
    if (fd < 0) return;
    char buf[128];
    const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0) return;
    buf[n] = '\0';
    for (char* p = buf; *p; p++)
        if (*p == '\r' || *p == '\n') *p = ' ';
    char* r = std::strstr(buf, "resolution=");
    if (r) {
        const int v = std::atoi(r + 11);
        if (v >= 0 && v <= 2) s.resolution.store(v, std::memory_order_relaxed);
    }
    // Old "aspect=" and "widescreen=" keys are ignored.
}

void menu_save() {
    const MenuState& s = menu_state();
    char buf[64];
    const int n = std::snprintf(buf, sizeof(buf), "resolution=%d\n", s.resolution.load());
    if (n <= 0) return;
    int fd = ::open(kSettingsPath, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;
    (void)::write(fd, buf, (size_t)n);
    ::close(fd);
}

void menu_render_overlay(uint8_t* rgba) {
    std::memset(rgba, 0, (size_t)kMenuTextureW * kMenuTextureH * 4);
    // panel
    fill_rect(rgba, 14, 6, kMenuTextureW - 14, kMenuTextureH - 6, 20, 26, 40, 240);
    fill_rect(rgba, 14, 6, kMenuTextureW - 14, 8, 150, 170, 210, 255);
    fill_rect(rgba, 14, kMenuTextureH - 8, kMenuTextureW - 14, kMenuTextureH - 6, 150, 170, 210, 255);
    fill_rect(rgba, 14, 6, 16, kMenuTextureH - 6, 150, 170, 210, 255);
    fill_rect(rgba, kMenuTextureW - 16, 6, kMenuTextureW - 14, kMenuTextureH - 6, 150, 170, 210, 255);

    const MenuState& s = menu_state();
    const int res = s.resolution.load();

    draw_centered(rgba, 14, 2, "SETTINGS", 255, 224, 128);

    char line[64];
    std::snprintf(line, sizeof(line), "INTERNAL RESOLUTION: %s", resolution_label(res));
    fill_rect(rgba, 28, 50, kMenuTextureW - 28, 74, 52, 86, 150, 255);
    draw_text(rgba, 44, 56, 2, line, 255, 240, 160);

    draw_centered(rgba, 128, 2, "LEFT/RIGHT: RESOLUTION", 200, 210, 230);
    draw_centered(rgba, 156, 2, "MINUS: CLOSE", 200, 210, 230);
}

}  // namespace fepor_nx
