// SPDX-License-Identifier: GPL-2.0-or-later
// The save states of the States tab: slots in the folder states/, and the thread that
// saves, loads and deletes them while the game and the menu go on.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fepor_nx {

constexpr int kStateSlots = 6;

struct StateSlot {
    bool exists = false;
    char date[24]{}, time[8]{};
    uint32_t w = 0, h = 0;      // of the preview, 0: none
    std::vector<uint8_t> rgba;
};

class StateSlots {
public:
    enum class Job { None, Scan, Save, Load, Delete };

    /// False while the one before is not done.
    bool start(Job job, int slot = 0);
    void scan() {
        if (!scanned_.exchange(true)) start(Job::Scan);
    }
    bool busy() const { return job_.load() != Job::None; }
    Job job() const { return job_.load(); }
    int slot() const { return slot_.load(); }  // of the job
    /// What happened last, "" if there is nothing to say.
    std::string message() const;
    void clear_message();
    void finish();  // wait for the job; before the program ends

    template <class F>
    void look(int slot, F&& f) const {
        std::lock_guard<std::mutex> lock(mutex_);
        f(slots_[slot]);
    }

private:
    void run(Job job, int slot);
    void read_slot(int slot);
    void say(const char* text);

    mutable std::mutex mutex_;
    StateSlot slots_[kStateSlots];
    std::string message_;
    std::thread thread_;
    std::atomic<Job> job_{Job::None};
    std::atomic<int> slot_{0};
    std::atomic<bool> scanned_{false};
};

StateSlots& state_slots();

}  // namespace fepor_nx
