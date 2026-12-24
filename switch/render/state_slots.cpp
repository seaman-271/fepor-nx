// SPDX-License-Identifier: GPL-2.0-or-later
#include "state_slots.h"

#include <cstdio>
#include <ctime>
#include <new>
#include <sys/stat.h>

#include "fepor/rt.h"
#include "fepor/state_file.h"
#include "menu.h"
#include "save_cards.h"

namespace fepor_nx {
namespace {
constexpr const char* kFolder = "sdmc:/switch/fepor-nx/states";
std::string slot_path(int slot) { return std::string(kFolder) + "/slot" + std::to_string(slot + 1); }
}  // namespace

StateSlots& state_slots() {
    static StateSlots slots;
    return slots;
}

bool StateSlots::start(Job job, int slot) {
    Job none = Job::None;
    if (!job_.compare_exchange_strong(none, job)) return false;
    if (thread_.joinable()) thread_.join();  // has ended
    slot_ = slot;
    clear_message();
    thread_ = std::thread([this, job, slot] {
        // Beside the renderer, which only has to wake up in time.
        fepor::rt::pin_thread("save states", 2, 0x3b);
        try {
            run(job, slot);
        } catch (const std::bad_alloc&) {
            say("Not enough memory.");
        }
        job_ = Job::None;
        ++menu_state().revision;
    });
    return true;
}

void StateSlots::finish() {
    if (thread_.joinable()) thread_.join();
}

std::string StateSlots::message() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return message_;
}

void StateSlots::clear_message() {
    std::lock_guard<std::mutex> lock(mutex_);
    message_.clear();
}

void StateSlots::say(const char* text) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        message_ = text;
    }
    ++menu_state().revision;
}

void StateSlots::read_slot(int slot) {
    StateSlot now;
    const std::string path = slot_path(slot);
    int64_t made = 0;
    now.exists = fepor::rt::state_peek(path, made);
    if (now.exists) {
        const std::time_t t = local_time(std::time_t(made));
        std::tm tm{};
        ::gmtime_r(&t, &tm);
        std::strftime(now.date, sizeof now.date, "%b %d, %Y", &tm);
        std::strftime(now.time, sizeof now.time, "%H:%M", &tm);
        fepor::rt::StatePicture picture;
        if (fepor::rt::state_preview(path, picture)) {
            now.w = picture.w;
            now.h = picture.h;
            now.rgba = std::move(picture.rgba);
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        slots_[slot] = std::move(now);
    }
    ++menu_state().revision;
}

void StateSlots::run(Job job, int slot) {
    using fepor::rt::log_printf;
    const uint64_t start = fepor::rt::profile_ns();
    const auto ms = [&] { return (unsigned long long)((fepor::rt::profile_ns() - start) / 1000000); };
    if (job == Job::Scan) {
        for (int i = 0; i < kStateSlots; i++) read_slot(i);
    } else if (job == Job::Delete) {
        const bool ok = fepor::rt::state_remove(slot_path(slot));
        read_slot(slot);
        say(ok ? "Deleted." : "The SD card refused to delete it.");
    } else if (job == Job::Save) {
        const auto state = fepor::rt::state_save();
        if (!state) return say("The game is busy right now. Try again in a moment.");
        log_printf("state: taken after %llu ms\n", ms());
        ::mkdir(kFolder, 0777);
        const bool ok = fepor::rt::state_write(slot_path(slot), *state, int64_t(std::time(nullptr)));
        read_slot(slot);
        log_printf("state: slot %d %s after %llu ms\n", slot + 1, ok ? "written" : "NOT written", ms());
        say(ok ? "Saved." : "Could not write to the SD card. Is it full?");
    } else if (job == Job::Load) {
        auto state = fepor::rt::state_read(slot_path(slot));
        if (!state) return say("This state is damaged or from another version.");
        log_printf("state: slot %d read after %llu ms\n", slot + 1, ms());
        const auto result = fepor::rt::state_load(std::move(state));
        if (result == fepor::rt::StateLoad::Bad) return say("This state is from another version.");
        if (result == fepor::rt::StateLoad::Busy) return say("The game is busy right now. Try again in a moment.");
        menu_state().open = false;
    }
}

}  // namespace fepor_nx
