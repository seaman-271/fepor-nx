// SPDX-License-Identifier: GPL-2.0-or-later
#include "save_cards.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>
#include <switch.h>

namespace fepor_nx {
namespace {
constexpr const char* kSaves = "sdmc:/switch/fepor-nx/saves";

constexpr std::time_t kYear2000 = 946684800;

// The console's clock setting; file times are in UTC.
std::time_t local_time(std::time_t t) {
    TimeCalendarTime calendar{};
    TimeCalendarAdditionalInfo info{};
    return R_SUCCEEDED(timeToCalendarTimeWithMyRule(u64(t), &calendar, &info)) ? t + info.offset : t;
}

// The first bytes of a .gci file are the save's directory entry: the game's ID,
// and at 0x28 the time it was written, in seconds since 2000. The clock of this
// port starts at 0, so its own saves have no real time there: use the file's.
bool read_entry(const std::string& path, std::time_t& written) {
    uint8_t entry[0x2C];
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    const bool good = std::fread(entry, 1, sizeof entry, f) == sizeof entry && !std::memcmp(entry, "GFEE", 4);
    std::fclose(f);
    if (!good) return false;
    const uint32_t seconds =
        uint32_t(entry[0x28]) << 24 | uint32_t(entry[0x29]) << 16 | uint32_t(entry[0x2A]) << 8 | entry[0x2B];
    struct stat st{};
    constexpr uint32_t kFiveYears = 5u * 365 * 86400;  // the game came out in 2005
    if (seconds > kFiveYears) written = kYear2000 + std::time_t(seconds);
    else written = ::stat(path.c_str(), &st) == 0 ? local_time(st.st_mtime) : 0;
    return true;
}

CardInfo look_at(int card) {
    CardInfo info;
    info.exists = card == 0;
    const std::string folder = SaveCards::folder(card);
    DIR* dir = ::opendir(folder.c_str());
    if (!dir) return info;
    info.exists = true;
    std::time_t newest = 0;
    while (const dirent* e = ::readdir(dir)) {
        const size_t n = std::strlen(e->d_name);
        std::time_t written = 0;
        if (n < 5 || e->d_name[0] == '.' || ::strcasecmp(e->d_name + n - 4, ".gci")) continue;
        if (!read_entry(folder + "/" + e->d_name, written)) continue;
        info.files++;
        if (written > newest) newest = written;
    }
    ::closedir(dir);
    if (newest) {
        std::tm tm{};
        ::gmtime_r(&newest, &tm);
        std::strftime(info.date, sizeof info.date, "%b %d, %Y  %H:%M", &tm);
    }
    return info;
}
}  // namespace

SaveCards& save_cards() {
    static SaveCards cards;
    return cards;
}

std::string SaveCards::folder(int card) {
    return card > 0 ? std::string(kSaves) + "/card" + std::to_string(card + 1) : std::string(kSaves);
}

void SaveCards::scan() {
    for (int i = 0; i < kMaxCards; i++) {
        const CardInfo info = look_at(i);
        std::lock_guard<std::mutex> lock(mutex_);
        cards_[i] = info;
    }
}

int SaveCards::add() {
    for (int i = 1; i < kMaxCards; i++) {
        if (info(i).exists) continue;
        if (::mkdir(folder(i).c_str(), 0777) != 0) return -1;
        scan();
        shown = i;
        return i;
    }
    return -1;
}

void SaveCards::step(int d) {
    int card = shown.load();
    do card = (card + d + kMaxCards) % kMaxCards;
    while (card && !info(card).exists);
    shown = card;
}

CardInfo SaveCards::info(int card) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cards_[card];
}

}  // namespace fepor_nx
