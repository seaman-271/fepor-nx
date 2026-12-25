// SPDX-License-Identifier: GPL-2.0-or-later
// Maniac, the Japanese version's hardest difficulty, as a fourth choice for a new game. The USA
// disc still has its shops, its events and most of its code; its units come from the player's
// Japanese disc (maniac_unit_file). The rest follows Ralf's code "Replace Hard Difficulty With
// Maniac Difficulty v2.b" for the European version (gc-forever.com) and the table on the
// Japanese disc. The hooks are in port_edits.txt.
#include <algorithm>
#include <cstring>

#include "fepor/port_hooks.h"
#include "fepor/rt.h"

void f_8000e0e4(fepor::Context& __restrict c);  // text by its name, r3 -> r3
void f_80010b78(fepor::Context& __restrict c);  // width of a text: r3, r4 letters or -1, f1 scale -> r3
void f_8001003c(fepor::Context& __restrict c);  // draw a text: r3 x, r4 y, r5 colour, r8 text, f1, f2 scale

namespace fepor {
namespace {
constexpr uint32_t kDifficulty = 0x803307aeu;  // of the running game
constexpr uint32_t kNormal = 0, kHard = 1, kManiac = 2;

// Free on every GameCube, below the program (cheat codes live there).
constexpr uint32_t kTextAt = 0x80001800u;
constexpr uint32_t kTextRoom = 256;

// Offsets in a menu window. The choices lie side by side; each has x and y.
constexpr uint32_t kKind = 4, kLeft = 6, kWidth = 10, kChoices = 14, kSelected = 488;
constexpr int kKindDifficulty = 1, kRows = 4;
constexpr int kScreen = 608, kGap = 26;
constexpr uint32_t kScaleX = 0xffffaad0u, kScaleY = 0xffffaad4u;  // from r2: the menu's text size
constexpr uint32_t kColour = 1, kColourSelected = 7;

uint32_t phys(uint32_t ea) { return ea & 0x01ffffffu; }
uint32_t get8(const uint8_t* m, uint32_t ea) { return m[phys(ea)]; }
int get16(const uint8_t* m, uint32_t ea) { return (int16_t)(get8(m, ea) << 8 | get8(m, ea + 1)); }

uint32_t put_text(uint8_t* m, const char* text, size_t n) {
    n = std::min<size_t>(n, kTextRoom - 1);
    std::memcpy(m + phys(kTextAt), text, n);
    m[phys(kTextAt) + n] = 0;
    return kTextAt;
}
uint32_t put_name(uint8_t* m) { return put_text(m, "Maniac", 6); }

// The hooks call the game's own functions from the middle of another one: put back what
// such a call may change.
struct Registers {
    explicit Registers(Context& c) : c_(c), lr_(c.lr), ctr_(c.ctr), xer_(c.xer) {
        std::copy(c.r, c.r + 13, r_);
        std::copy(c.f, c.f + 14, f_);
        std::copy(c.cr, c.cr + 8, cr_);
    }
    ~Registers() {
        std::copy(r_, r_ + 13, c_.r);
        std::copy(f_, f_ + 14, c_.f);
        std::copy(cr_, cr_ + 8, c_.cr);
        c_.lr = lr_;
        c_.ctr = ctr_;
        c_.xer = xer_;
    }
    Registers(const Registers&) = delete;
    Registers& operator=(const Registers&) = delete;

private:
    Context& c_;
    uint32_t r_[13], lr_, ctr_;
    std::remove_reference_t<decltype(Context::f[0])> f_[14];
    CRF cr_[8];
    Xer xer_;
};

int text_width(Context& c, uint32_t text) {
    c.r[3] = text;
    c.r[4] = 0xffffffffu;
    c.f[1] = fill(ldfs(c.ram, c.r[2] + kScaleX));
    f_80010b78(c);
    return (int)c.r[3];
}
}  // namespace

uint32_t fog_difficulty(uint32_t difficulty) { return difficulty == kManiac ? kHard : difficulty; }

uint32_t cleared_difficulty(uint32_t difficulty) { return difficulty == kManiac ? kHard : difficulty; }

// Outside Japan Easy took the place of Maniac, and with it Maniac's files: a map's dispos_m.bin
// holds the units of Easy. The installer puts the Japanese one next to it (tools/japan.py), with
// the same names in it, so only one of the two may be loaded.
bool maniac_available = false;

uint32_t maniac_unit_file(uint8_t* m, uint32_t name) {
    if (!maniac_available || get8(m, kDifficulty) != kManiac) return name;
    return put_text(m, "dispos_j.bin", 12);
}

uint32_t difficulty_value(const uint8_t* m, uint32_t row, uint32_t at) {
    if (get8(m, kDifficulty) != kManiac) return get8(m, at);
    switch (row) {
        case 0: return 10;   // the difficulty's part of the experience
        case 12: return 20;  // experience for a boss
        case 24: return 0;  // the crit bonus of berserkers, snipers and swordmasters
        case 20: return 16;
        case 4:
        case 16: return get8(m, at - kManiac + kHard);
        default: return get8(m, at);
    }
}

void difficulty_layout(Context& c) {
    if (!maniac_available) return;
    const Registers keep(c);
    uint8_t* const m = c.ram;
    const uint32_t window = c.r[31];
    int width[kRows], sum = 0;
    const char* const names[] = {"FM_NORMAL", "FM_HARD", "FM_MANIAC"};
    for (int i = 0; i < kRows; i++) {
        uint32_t text;
        if (i < 3) {
            c.r[3] = put_text(m, names[i], std::strlen(names[i]));
            f_8000e0e4(c);
            text = c.r[3];
        } else {
            text = put_name(m);
        }
        sum += width[i] = text_width(c, text);
    }
    const int box = std::max(get16(m, window + kWidth), sum + (kRows + 1) * kGap);
    const int left = (kScreen - box) / 2, gap = (box - sum) / (kRows + 1);
    st16(m, window + kWidth, (uint16_t)box);
    st16(m, window + kLeft, (uint16_t)left);
    int x = left + gap;
    for (int i = 0; i < kRows; i++) {
        st16(m, window + kChoices + 4 * i, (uint16_t)x);
        x += width[i] + gap;
    }
    st16(m, window + kChoices + 4 * 3 + 2, ld16(m, window + kChoices + 2));
}

void difficulty_draw(Context& c) {
    if (!maniac_available) return;
    const Registers keep(c);
    uint8_t* const m = c.ram;
    const uint32_t window = c.r[27];
    // As the game does it for the other three.
    const int x = (int)c.r[30] + get16(m, window + kChoices + 12) - get16(m, window + kLeft);
    const int y = (int)(c.r[29] + c.r[31]) + get16(m, window + kChoices + 14) - get16(m, window + kLeft + 2);
    c.r[8] = put_name(m);
    c.r[3] = (uint32_t)(int32_t)(int16_t)x;
    c.r[4] = (uint32_t)(int32_t)(int16_t)y;
    c.r[5] = get8(m, window + kSelected) == 3 ? kColourSelected : kColour;
    c.r[6] = 1;
    c.r[7] = 0;
    c.f[1] = fill(ldfs(m, c.r[2] + kScaleX));
    c.f[2] = fill(ldfs(m, c.r[2] + kScaleY));
    f_8001003c(c);
}

uint32_t difficulty_text(uint8_t* m, uint32_t window, uint32_t text) {
    if (get16(m, window + kKind) != kKindDifficulty || get8(m, window + kSelected) != 3) return text;
    // The first line of the text for Difficult ("Difficulty: ***"), with one star more.
    const char* const other = (const char*)m + phys(text);
    const char* const end = (const char*)std::memchr(other, '\n', 64);
    char all[kTextRoom] = "";
    size_t n = 0;
    if (end && end - other > 2) {
        n = size_t(end - other);
        std::memcpy(all, other, n);
        std::memcpy(all + n, end - 2, 2);  // a star has two bytes
        n += 2;
        all[n++] = '\n';
    }
    static constexpr char kMore[] = "The hardest setting, from the\nJapanese version of the game.";
    std::memcpy(all + n, kMore, sizeof kMore - 1);
    return put_text(m, all, n + sizeof kMore - 1);
}

}  // namespace fepor
