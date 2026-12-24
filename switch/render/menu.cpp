// SPDX-License-Identifier: GPL-2.0-or-later
#include "menu.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "controls.h"
#include "fepor/rt.h"
#include "menu_font.h"
#include "save_cards.h"

namespace fepor_nx {
namespace {

constexpr const char* kSettingsPath = "sdmc:/switch/fepor-nx/settings.ini";
constexpr const char* kTemp = "sdmc:/switch/fepor-nx/settings.ini.tmp";
constexpr const char* kBackup = "sdmc:/switch/fepor-nx/settings.ini.bak";

// ---- Drawing: a software canvas with 1:1 screen pixels, Dear ImGui's dark colours ----
struct Color {
    uint8_t r, g, b, a = 255;
};
constexpr Color kText{255, 255, 255}, kDim{140, 140, 140}, kWindow{15, 15, 15, 240}, kTitle{41, 74, 122},
    kBorder{66, 66, 78}, kFrame{29, 47, 73}, kFrameHot{39, 73, 117}, kArrow{38, 82, 138}, kAccent{66, 150, 250},
    kButton{35, 69, 109}, kDanger{122, 38, 38}, kRow{27, 34, 44}, kGood{140, 220, 160};

struct Canvas {
    uint8_t* p;
    int w, h, big;  // big: 1080p sizes

    int s(int v) const { return big ? v + v / 2 : v; }  // 720p units to pixels
    void rect(int x0, int y0, int x1, int y1, Color c) const {
        x0 = std::max(x0, 0), y0 = std::max(y0, 0), x1 = std::min(x1, w), y1 = std::min(y1, h);
        if (x0 >= x1 || y0 >= y1) return;
        uint32_t v;
        std::memcpy(&v, &c, 4);
        for (int y = y0; y < y1; y++) {
            auto* row = reinterpret_cast<uint32_t*>(p) + size_t(y) * w;
            std::fill(row + x0, row + x1, v);
        }
    }
    void frame(int x0, int y0, int x1, int y1, int t, Color c) const {
        rect(x0, y0, x1, y0 + t, c);
        rect(x0, y1 - t, x1, y1, c);
        rect(x0, y0, x0 + t, y1, c);
        rect(x1 - t, y0, x1, y1, c);
    }
    const MenuGlyph& glyph(char c) const {
        const int i = c >= 32 && c < 127 ? c - 32 : 0;
        return big ? kMenuFont30[i] : kMenuFont20[i];
    }
    int font_height() const { return big ? kMenuFont30Height : kMenuFont20Height; }
    int width(const char* t) const {
        int n = 0;
        for (; *t; t++) n += glyph(*t).advance;
        return n;
    }
    // Text is always drawn over an already filled area: blend colour, keep alpha.
    void text(int x, int y, const char* t, Color c) const {
        for (; *t; t++) {
            const MenuGlyph& g = glyph(*t);
            const uint8_t* src = (big ? kMenuFont30Data : kMenuFont20Data) + g.offset;
            for (int gy = 0; gy < g.h; gy++, src += (g.w + 1) / 2)
                for (int gx = 0; gx < g.w; gx++) {
                    const int a = src[gx / 2] >> (gx & 1 ? 4 : 0) & 15;
                    const int px = x + g.x + gx, py = y + g.y + gy;
                    if (!a || px < 0 || py < 0 || px >= w || py >= h) continue;
                    uint8_t* d = p + (size_t(py) * w + px) * 4;
                    d[0] = uint8_t(d[0] + (c.r - d[0]) * a / 15);
                    d[1] = uint8_t(d[1] + (c.g - d[1]) * a / 15);
                    d[2] = uint8_t(d[2] + (c.b - d[2]) * a / 15);
                }
            x += g.advance;
        }
    }
    void check(int x, int y, int n, Color c) const {  // tick mark in an n x n box
        const int t = std::max(2, n / 7);
        for (int i = 0; i < n * 5 / 8; i++) {
            const int px = x + n * 3 / 16 + i, down = n * 7 / 32;
            const int py = y + n / 2 + (i < down ? i : 2 * down - i);
            rect(px, py - t / 2, px + t, py - t / 2 + t, c);
        }
    }
    void arrow(int x, int y, int n, int dir, Color c) const {  // triangle, dir -1 left, 1 right
        for (int i = 0; i < n; i++) {
            const int half = dir > 0 ? n - 1 - i : i;
            rect(x + i, y - half, x + i + 1, y + half + 1, c);
        }
    }
};

}  // namespace

Controls& controls() {
    static Controls c;
    return c;
}

MenuState& menu_state() {
    static MenuState s;
    return s;
}

const char* resolution_label(int index) { return index == 2 ? "1080P" : index == 1 ? "720P" : "480P"; }

namespace {
enum class Kind { Check, Combo, Reset, Exit, Button, Flip, ResetControls, Card, UseCard, NewCard };
struct Item {
    Kind kind;
    int tab;
    const char* label;
    const char* help;
    const char* key;  // settings.ini
    int count, def;   // def: the default; for Button and Flip, which one
    std::atomic<int> MenuState::* value;
    const char* names[5];
};
constexpr const char* kTabs[] = {"Display", "Game", "Controls", "Saves", "System"};
constexpr int kTabCount = int(std::size(kTabs));
// Rows of one tab follow each other.
constexpr Item kItems[] = {
    {Kind::Combo,
     0,
     "Text filter",
     "How letters and numbers are scaled.",
     "text",
     3,
     0,
     &MenuState::text,
     {"Area", "Nearest", "Bilinear"}},
    {Kind::Combo,
     0,
     "Portrait and icon filter",
     "How portraits, icons and frames are scaled.",
     "ui",
     3,
     0,
     &MenuState::ui,
     {"Area", "Nearest", "Bilinear"}},
    {Kind::Combo,
     0,
     "Movies",
     "4:3, stretched to 16:9, or zoomed (cuts top and bottom).",
     "movie",
     3,
     0,
     &MenuState::movie,
     {"Original", "Stretched", "Zoom"}},
    {Kind::Check,
     0,
     "Deinterlace movies",
     "Removes the lines around moving things in movies.",
     "film",
     2,
     1,
     &MenuState::film,
     {}},
    {Kind::Check,
     0,
     "Side borders",
     "Carved stone instead of black beside 4:3 scenes.",
     "border",
     2,
     1,
     &MenuState::border,
     {}},
    {Kind::Check,
     0,
     "60 FPS spells",
     "Adds pictures in between to big spells. The game runs them at 30.",
     "spells",
     2,
     1,
     &MenuState::spells,
     {}},
    {Kind::Check,
     0,
     "SMAA",
     "Smooths jagged edges in 3D scenes. Text and menus stay sharp.",
     "smaa",
     2,
     0,
     &MenuState::smaa,
     {}},
    {Kind::Combo,
     0,
     "Anisotropic filtering",
     "Keeps the ground sharp where it is seen at a flat angle.",
     "anisotropy",
     5,
     2,
     &MenuState::aniso,
     {"Off", "2x", "4x", "8x", "16x"}},
    {Kind::Combo,
     0,
     "CRT filter",
     "Scanlines, or a whole tube with curved glass.",
     "crt",
     3,
     0,
     &MenuState::crt,
     {"Off", "Scanlines", "Tube"}},
    {Kind::Check,
     0,
     "Docked settings in handheld",
     "Draws at 1080p in handheld. No effect in the dock.",
     "docked",
     2,
     0,
     &MenuState::docked,
     {}},
    {Kind::Check, 0, "Show FPS", "Frame counter in the top left corner.", "counter", 2, 0, &MenuState::counter, {}},
    {Kind::Check,
     1,
     "Battle forecast",
     "Shows hit, damage and crit between the HP bars.",
     "forecast",
     2,
     1,
     &MenuState::forecast,
     {}},
    {Kind::Check,
     1,
     "Skip intro logos",
     "From the next start or soft reset (L + R + Plus).",
     "skiplogos",
     2,
     0,
     &MenuState::skiplogos,
     {}},
    {Kind::Combo,
     1,
     "Custom textures",
     "Load replacements, or dump originals (this session only).",
     "custom",
     3,
     0,
     &MenuState::custom,
     {"Off", "Load", "Dump"}},
    {Kind::Button, 2, "A: select", "Press A, then the button you want.", nullptr, 0, kPadA, nullptr, {}},
    {Kind::Button, 2, "B: back, cancel", "Press A, then the button you want.", nullptr, 0, kPadB, nullptr, {}},
    {Kind::Button, 2, "X: next unit", "Press A, then the button you want.", nullptr, 0, kPadX, nullptr, {}},
    {Kind::Button, 2, "Y: status, help", "Press A, then the button you want.", nullptr, 0, kPadY, nullptr, {}},
    {Kind::Button, 2, "Z: map menu", "Press A, then the button you want.", nullptr, 0, kPadZ, nullptr, {}},
    {Kind::Button, 2, "L: zoom", "Press A, then the button you want.", nullptr, 0, kPadL, nullptr, {}},
    {Kind::Button, 2, "R", "Press A, then the button you want.", nullptr, 0, kPadR, nullptr, {}},
    {Kind::Button,
     2,
     "Start: conditions, skip",
     "Press A, then the button you want.",
     nullptr,
     0,
     kPadStart,
     nullptr,
     {}},
    {Kind::Button,
     2,
     "Enemy range",
     "On the map, on your turn. Darker red: more enemies can attack.",
     nullptr,
     0,
     kPadRange,
     nullptr,
     {}},
    {Kind::Flip, 2, "Invert C stick left / right", "Turns the camera the other way.", nullptr, 2, 0, nullptr, {}},
    {Kind::Flip, 2, "Invert C stick up / down", "Tilts the camera the other way.", nullptr, 2, 1, nullptr, {}},
    {Kind::ResetControls, 2, "Reset controls", "Only the buttons and the C stick.", nullptr, 0, 0, nullptr, {}},
    {Kind::Card, 3, "Memory card", "Each card has its own saves.", nullptr, 0, 0, nullptr, {}},
    {Kind::UseCard,
     3,
     "Use this card",
     "Restarts the game. Save first: unsaved progress is lost.",
     nullptr,
     0,
     0,
     nullptr,
     {}},
    {Kind::NewCard, 3, "New empty card", "Adds a card. The others stay as they are.", nullptr, 0, 0, nullptr, {}},
    {Kind::Combo,
     4,
     "Open this menu with Minus",
     "Press: opens at once. Hold: after half a second.",
     "menuhold",
     2,
     1,
     &MenuState::menuhold,
     {"Press", "Hold"}},
    {Kind::Reset, 4, "Restore defaults", "Sets every option in all tabs back.", nullptr, 0, 0, nullptr, {}},
    {Kind::Exit, 4, "Exit game", "To the HOME Menu. Unsaved progress is lost.", nullptr, 0, 0, nullptr, {}},
};
constexpr int kItemCount = int(std::size(kItems));

constexpr int tab_first(int tab) {
    int i = 0;
    while (kItems[i].tab != tab) i++;
    return i;
}
constexpr int tab_rows(int tab) {
    int n = 0;
    for (const Item& it : kItems) n += it.tab == tab;
    return n;
}
constexpr int kSavesTab = 3;
constexpr int kMaxRows = [] {
    int n = tab_rows(kSavesTab) + 1 + kMaxCards;  // a list of the cards follows the rows
    for (int t = 0; t < kTabCount; t++) n = std::max(n, tab_rows(t));
    return n;
}();

std::atomic<int>& value(const Item& it) { return menu_state().*it.value; }
std::atomic<int>& flip(const Item& it) { return it.def ? controls().flipY : controls().flipX; }

// settings.ini names of the buttons, in the order of GcButton.
constexpr const char* kButtonKeys[kPadButtons] = {"btna", "btnb",     "btnx",    "btny", "btnz",
                                                    "btnl", "btnr", "btnstart", "btnrange"};

void load_controls(const char* key, int v) {
    Controls& c = controls();
    for (int i = 0; i < kPadButtons; i++)
        if (!std::strcmp(key, kButtonKeys[i]) && v >= 0 && v < kSwitchButtonCount) c.button[i] = v;
    if (!std::strcmp(key, "flipx")) c.flipX = v == 1;
    if (!std::strcmp(key, "flipy")) c.flipY = v == 1;
}
}  // namespace

void menu_load() {
    FILE* f = std::fopen(kSettingsPath, "r");
    const bool migrate = !f && ::access(kSettingsPath, F_OK) != 0;
    if (!f && !migrate) return;
    if (!f) f = std::fopen(kBackup, "r");
    if (!f) f = std::fopen("sdmc:/switch/fepor-nx/wide-settings.cfg", "r");
    if (!f) f = std::fopen("sdmc:/switch/fepor-nx/settings.cfg", "r");
    if (f) {
        char line[128], key[24];
        int v;
        while (std::fgets(line, sizeof line, f)) {
            if (std::sscanf(line, " %23[a-z] = %9d", key, &v) != 2) continue;
            if (!std::strcmp(key, "mips") && (v == 0 || v == 1)) menu_state().mips = v;
            if (!std::strcmp(key, "efbcomp") && (v == 0 || v == 1)) menu_state().efbcomp = v;
            if (!std::strcmp(key, "chunk") && (v == 0 || v == 1)) menu_state().chunk = v;
            if (!std::strcmp(key, "spec") && (v == 0 || v == 1)) menu_state().spec = v;
            load_controls(key, v);
            if (!std::strcmp(key, "card") && v >= 0 && v < kMaxCards) save_cards().wanted = v;
            for (const Item& it : kItems)
                if (it.key && !std::strcmp(key, it.key) && v >= 0 && v < it.count)
                    value(it) = (it.value == &MenuState::custom && v == 2) ? 0 : v;
        }
        std::fclose(f);
        controls().free_range_button();
    }
    if (migrate) menu_save();
}
void menu_save() {
    FILE* f = std::fopen(kTemp, "w");
    if (!f) {
        std::perror("settings.ini write");
        return;
    }
    std::fputs(
        "[display]\n; text/ui: 0 area, 1 nearest, 2 bilinear\n"
        "; movie: 0 original, 1 stretched, 2 zoom\n; custom: 1 load\n; anisotropy: 0 off, 1 2x, 2 4x, 3 8x, 4 16x\n; crt: 0 off, 1 scanlines, 2 tube\n; menuhold: 0 press, 1 hold. All others: 1 on, 0 "
        "off\n",
        f);
    for (const Item& it : kItems) {
        if (!it.key) continue;
        const int v = value(it).load();
        std::fprintf(f, "%s=%d\n", it.key, (it.value == &MenuState::custom && v == 2) ? 0 : v);
    }
    std::fprintf(f, "card=%d\n", save_cards().wanted.load());
    std::fprintf(f, "; buttons: 0 A, 1 B, 2 X, 3 Y, 4 L, 5 R, 6 ZL, 7 ZR, 8 Plus, 9 left stick, 10 right stick\n");
    for (int i = 0; i < kPadButtons; i++) std::fprintf(f, "%s=%d\n", kButtonKeys[i], controls().button[i].load());
    std::fprintf(f, "flipx=%d\nflipy=%d\n", controls().flipX.load(), controls().flipY.load());
    std::fprintf(f, "mips=%d\n", menu_state().mips.load());
    std::fprintf(f, "efbcomp=%d\n", menu_state().efbcomp.load());
    bool failed = std::ferror(f);
    if (std::fclose(f) != 0 || failed) {
        std::perror("settings.ini flush");
        return;
    }
    const bool exists = ::access(kSettingsPath, F_OK) == 0;
    if (exists) {
        std::remove(kBackup);
        if (std::rename(kSettingsPath, kBackup)) {
            std::perror("settings.ini backup");
            return;
        }
    }
    if (std::rename(kTemp, kSettingsPath)) {
        std::perror("settings.ini replace");
        if (exists) std::rename(kBackup, kSettingsPath);
    } else std::remove(kBackup);
}
void menu_action(int move, int change, bool accept) {
    auto& s = menu_state();
    const int i = s.row.load();
    const Item& it = kItems[i];
    if (move) {
        const int first = tab_first(it.tab), rows = tab_rows(it.tab);
        s.row = first + (i - first + move + rows) % rows;
        s.confirm = false;
    } else if (it.value) {
        if (change || accept) value(it) = (value(it).load() + it.count + (change ? change : 1)) % it.count;
    } else if (it.kind == Kind::Button) {
        if (accept) controls().waiting = it.def;
    } else if (it.kind == Kind::Flip) {
        if (change || accept) flip(it) = !flip(it).load();
    } else if (it.kind == Kind::Card) {
        if (change || accept) save_cards().step(change ? change : 1);
    } else if (it.kind == Kind::NewCard) {
        if (accept) save_cards().add();
    } else if (it.kind == Kind::UseCard && save_cards().shown.load() == save_cards().mounted.load()) {
        // already in use
    } else if (accept && !s.confirm.exchange(!s.confirm.load())) {
        // first press: ask again
    } else if (accept) {
        if (it.kind == Kind::Exit) {
            s.save = true;
            s.quit = true;
        } else if (it.kind == Kind::UseCard) {
            save_cards().wanted = save_cards().shown.load();
            s.save = true;
            s.open = false;
            fepor::rt::request_soft_reset();
        } else {
            controls().reset();
            if (it.kind == Kind::Reset)
                for (const Item& d : kItems)
                    if (d.value) value(d) = d.def;
        }
    }
    ++s.revision;
}
void menu_tab(int step) {
    auto& s = menu_state();
    const int tab = (kItems[s.row.load()].tab + step + kTabCount) % kTabCount;
    if (tab == kSavesTab) save_cards().scan();
    s.row = tab_first(tab);
    s.confirm = false;
    ++s.revision;
}
// Full RGBA8 snapshots, only on cold uploads. Movie planes never enter here.
void menu_texture(unsigned char* p, unsigned w, unsigned h, int mode) {
    if (!mode || !w || !h || w > 2048 || h > 2048) return;
    size_t n = size_t(w) * h * 4;
    uint64_t id = 14695981039346656037ull;
    for (size_t i = 0; i < n; ++i) id = (id ^ p[i]) * 1099511628211ull;
    char path[160];
    std::snprintf(path, sizeof path, "sdmc:/switch/fepor-nx/%s/%ux%u-%016llx.rgba", mode == 2 ? "dump" : "textures", w,
                  h, (unsigned long long)id);
    if (mode == 2) {
        static size_t total = 0;
        if (total + n > 64u * 1024 * 1024 || ::access(path, F_OK) == 0) return;
        ::mkdir("sdmc:/switch/fepor-nx/dump", 0777);
        FILE* f = std::fopen(path, "wb");
        if (f) {
            total += std::fwrite(p, 1, n, f);
            std::fclose(f);
        }
        return;
    }
    FILE* f = std::fopen(path, "rb");
    if (!f) return;
    std::vector<unsigned char> buf(n);
    if (std::fread(buf.data(), 1, n, f) == n && std::fgetc(f) == EOF && !std::ferror(f)) {
        std::memcpy(p, buf.data(), n);
        ++menu_state().loaded;
    }
    std::fclose(f);
}
MenuImage menu_render(uint8_t* pixels, bool open, bool big, bool docked) {
    auto& s = menu_state();
    char fps[32];
    std::snprintf(fps, sizeof fps, "%u FPS", s.fps.load());
    Canvas c{pixels, 0, 0, big};
    if (!open) {
        c.w = c.s(88), c.h = c.s(30);
        c.rect(0, 0, c.w, c.h, kWindow);
        c.text((c.w - c.width(fps)) / 2, (c.h - c.font_height()) / 2, fps, kGood);
        return {c.w, c.h};
    }
    const int line = c.s(34), head = c.s(32), pad = c.s(14), box = c.s(26), thin = c.s(2) / 2;
    const int widgets = c.s(210);  // combo and button width; labels follow, as in Dear ImGui
    const int bar = c.s(36);
    c.w = c.s(700);
    c.h = head + c.s(8) + bar + c.s(6) + kMaxRows * line + c.s(6) + 2 * line + c.s(8);  // one size for all tabs
    const int textDy = (box - c.font_height()) / 2;
    auto centred = [&](int x0, int x1, int y, const char* t, Color col) {
        c.text((x0 + x1 - c.width(t)) / 2, y, t, col);
    };
    c.rect(0, 0, c.w, c.h, kWindow);
    c.rect(0, 0, c.w, head, kTitle);
    c.text(pad, (head - c.font_height()) / 2, "Settings", kText);
    c.text(c.w - pad - c.width(fps), (head - c.font_height()) / 2, fps, kGood);
    const int cur = s.row.load();
    const bool confirm = s.confirm.load();
    int y = head + c.s(8);
    {  // tab bar: L and R at its ends, the open tab joined to the line below
        const int tabW = c.s(116), gap = c.s(4), key = c.s(28), h = bar - c.s(4), dy = (h - c.font_height()) / 2;
        int x = (c.w - kTabCount * tabW - (kTabCount - 1) * gap) / 2;
        for (const bool right : {false, true}) {
            const int kx = right ? c.w - pad - key : pad, ky = y + (h - c.s(24)) / 2;
            c.rect(kx, ky, kx + key, ky + c.s(24), kFrame);
            centred(kx, kx + key, ky + (c.s(24) - c.font_height()) / 2, right ? "R" : "L", kText);
        }
        for (int i = 0; i < kTabCount; i++, x += tabW + gap) {
            const bool on = i == kItems[cur].tab;
            c.rect(x, y, x + tabW, y + h, on ? kArrow : kFrame);
            if (on) c.rect(x, y, x + tabW, y + c.s(2), kAccent);
            centred(x, x + tabW, y + dy, kTabs[i], on ? kText : kDim);
        }
        c.rect(pad, y + h, c.w - pad, y + h + c.s(2), kArrow);
        y += bar + c.s(6);
    }
    const int rowsEnd = y + kMaxRows * line;
    for (int i = 0; i < kItemCount; i++) {
        const Item& it = kItems[i];
        const bool hot = i == cur;
        if (it.tab != kItems[cur].tab) continue;
        const int top = y + (line - box) / 2;
        const bool isButton = it.kind == Kind::Button, isCard = it.kind == Kind::Card, isFlip = it.kind == Kind::Flip;
        if (!it.value && !isButton && !isCard && !isFlip) {
            const bool exit = it.kind == Kind::Exit;
            const int by = top, bx = pad, bw = widgets;
            c.rect(bx, by, bx + bw, by + box, hot ? (exit || confirm ? kDanger : kAccent) : kButton);
            if (hot) c.frame(bx - thin, by - thin, bx + bw + thin, by + box + thin, c.s(2), kText);
            centred(bx, bx + bw, by + textDy, hot && confirm ? "Press A again" : it.label, kText);
            y += line;
            continue;
        }
        if (hot) c.rect(c.s(4), y, c.w - c.s(4), y + line, kRow);
        int x = pad;
        char cardName[16];
        const char* shown = nullptr;  // the text in the box
        bool on = false;
        if (isButton) {
            const bool waiting = controls().waiting.load() == it.def;
            shown = waiting ? "Press a button" : kSwitchButtons[controls().button[it.def].load()];
        } else if (isCard) {
            std::snprintf(cardName, sizeof cardName, "Card %d", save_cards().shown.load() + 1);
            shown = cardName;
        } else {
            const int v = isFlip ? flip(it).load() : value(it).load();
            on = v != 0;
            if (it.kind == Kind::Combo) shown = it.names[v];
        }
        if (!shown) {
            c.rect(x, top, x + box, top + box, hot ? kFrameHot : kFrame);
            if (on) c.check(x, top, box, kAccent);
            if (hot) c.frame(x, top, x + box, top + box, c.s(2), kAccent);
            x += box;
        } else {
            const int ab = isButton ? 0 : box, mid = top + box / 2, n = c.s(6);
            c.rect(x, top, x + widgets, top + box, hot ? kFrameHot : kFrame);
            c.rect(x, top, x + ab, top + box, kArrow);
            c.rect(x + widgets - ab, top, x + widgets, top + box, kArrow);
            if (!isButton) {
                c.arrow(x + (ab - n) / 2, mid, n, -1, kText);
                c.arrow(x + widgets - ab + (ab - n) / 2, mid, n, 1, kText);
            }
            centred(x + ab, x + widgets - ab, top + textDy, shown, kText);
            if (hot) c.frame(x, top, x + widgets, top + box, c.s(2), kAccent);
            x += widgets;
        }
        const bool off = docked && it.value == &MenuState::docked;
        c.text(x + c.s(10), top + textDy, it.label, off ? kDim : kText);
        y += line;
    }
    if (kItems[cur].tab == kSavesTab) {
        const SaveCards& cards = save_cards();
        c.text(pad, y + (line - c.font_height()) / 2, "Cards", kDim);
        for (int i = 0; i < kMaxCards; i++) {
            const CardInfo info = cards.info(i);
            if (!info.exists) continue;
            y += line;
            const bool picked = i == cards.shown.load();
            const Color col = picked ? kText : kDim;
            const int ty = y + (line - c.font_height()) / 2;
            if (picked) c.rect(pad, y, c.w - pad, y + line, kFrame);
            char t[32];
            std::snprintf(t, sizeof t, "Card %d", i + 1);
            c.text(pad + c.s(12), ty, t, col);
            std::snprintf(t, sizeof t, info.files == 1 ? "%d save file" : "%d save files", info.files);
            c.text(pad + c.s(130), ty, info.files ? t : "empty", col);
            c.text(pad + c.s(280), ty, info.date, col);
            if (i == cards.mounted.load()) c.text(c.w - pad - c.s(12) - c.width("in use"), ty, "in use", kGood);
        }
    }
    const char* help = kItems[cur].help;
    if (controls().waiting.load() >= 0) help = "Press the new button, or Minus to cancel.";
    else if (kItems[cur].kind == Kind::UseCard && save_cards().shown.load() == save_cards().mounted.load())
        help = "The game already uses this card. Pick another one above.";
    y = rowsEnd + c.s(4);
    c.rect(pad, y + c.s(3), c.w - pad, y + c.s(3) + thin * 2, kBorder);
    c.text(pad, y + c.s(8), help, kText);
    c.text(pad, y + c.s(8) + c.s(29), "L/R: tab     D-pad: move, change     A: select     B: save, close", kDim);
    c.frame(0, 0, c.w, c.h, thin * 2, kBorder);
    return {c.w, c.h};
}
}  // namespace fepor_nx
