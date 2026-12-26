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

#include <vector>

#include "fepor/rt.h"

namespace fepor_nx {
namespace {
constexpr const char* kSaves = "sdmc:/switch/fepor-nx/saves";

bool g_card1_in_root = false;  // its folder could not be made or filled

constexpr std::time_t kYear2000 = 946684800;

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

// The console's clock setting; file times are in UTC.
std::time_t local_time(std::time_t t) {
    TimeCalendarTime calendar{};
    TimeCalendarAdditionalInfo info{};
    return R_SUCCEEDED(timeToCalendarTimeWithMyRule(u64(t), &calendar, &info)) ? t + info.offset : t;
}

SaveCards& save_cards() {
    static SaveCards cards;
    return cards;
}

std::string SaveCards::folder(int card) {
    if (card == 0 && g_card1_in_root) return kSaves;
    return std::string(kSaves) + "/card" + std::to_string(card + 1);
}

void SaveCards::move_old_saves() {
    const std::string root = kSaves, card1 = folder(0);
    const auto exists = [](const std::string& path) {
        struct stat st{};
        return ::stat(path.c_str(), &st) == 0;
    };
    if (!exists(card1) && ::mkdir(card1.c_str(), 0777) != 0) {
        fepor::rt::log_printf("card: cannot make %s\n", card1.c_str());
        g_card1_in_root = true;
        return;
    }
    // A .bak is a save whose replacement was cut short; opening the card repairs it.
    std::vector<std::string> names;
    if (DIR* dir = ::opendir(kSaves)) {
        while (const dirent* e = ::readdir(dir)) {
            const std::string name = e->d_name;
            const size_t dot = name.rfind('.');
            if (name[0] == '.' || dot == std::string::npos) continue;
            const bool bak = name.size() > 8 && !::strcasecmp(name.c_str() + name.size() - 8, ".gci.bak");
            if (!bak && ::strcasecmp(name.c_str() + dot, ".gci")) continue;
            const std::string save = bak ? name.substr(0, dot) : name;
            if (exists(card1 + "/" + save) || exists(card1 + "/" + save + ".bak")) {
                fepor::rt::log_printf("card: %s/%s stays there: card 1 has a save of that name\n", kSaves, name.c_str());
                continue;
            }
            names.push_back(name);
        }
        ::closedir(dir);
    }
    for (size_t i = 0; i < names.size(); i++) {
        if (std::rename((root + "/" + names[i]).c_str(), (card1 + "/" + names[i]).c_str()) == 0) {
            fepor::rt::log_printf("card: %s moved to %s\n", names[i].c_str(), card1.c_str());
            continue;
        }
        // All or none, or some of the saves would seem to be gone.
        fepor::rt::log_printf("card: cannot move %s to %s\n", names[i].c_str(), card1.c_str());
        while (i--) std::rename((card1 + "/" + names[i]).c_str(), (root + "/" + names[i]).c_str());
        g_card1_in_root = true;
        return;
    }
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
