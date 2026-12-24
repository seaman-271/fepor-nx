// SPDX-License-Identifier: GPL-2.0-or-later
// Several memory cards, one in use at a time (Saves tab). Card 1 is the folder
// saves/ itself, so existing saves stay where they are; the others are the
// folders saves/card2 to saves/card6. Changing the card restarts the game.
#pragma once

#include <atomic>
#include <ctime>
#include <mutex>
#include <string>

namespace fepor_nx {

constexpr int kMaxCards = 6;

struct CardInfo {
    bool exists = false;
    int files = 0;    // saves of this game
    char date[24]{};  // of the newest one
};

class SaveCards {
public:
    std::atomic<int> wanted{0};   // settings.ini "card": used from the next start or reset
    std::atomic<int> mounted{0};  // the card the game has now
    std::atomic<int> shown{0};    // selected in the menu

    static std::string folder(int card);
    void scan();       // look at the folders again
    int add();         // make the next free card; -1 when there is none or the SD card refuses
    void step(int d);  // select the next or previous card
    CardInfo info(int card) const;

private:
    mutable std::mutex mutex_;
    CardInfo cards_[kMaxCards];
};

SaveCards& save_cards();

/// UTC seconds in the time zone of the console.
std::time_t local_time(std::time_t t);

}  // namespace fepor_nx
