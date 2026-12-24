// SPDX-License-Identifier: GPL-2.0-or-later
// Save states: the whole running game, to go on from later, also after a restart or
// with a newer build. Memory cards are not part of a state.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "fepor/ppc.h"

namespace fepor::rt {

/// RGBA pixels, w * h * 4 bytes.
struct StatePicture {
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> rgba;
};

/// The part only the renderer has: what the game copied out of its framebuffer and
/// may still draw with. Saving: the list comes with empty pictures and the renderer
/// fills them in. Loading: the other way round.
struct StateShot {
    struct Copy {
        int64_t id = 0;
        float guestX = 0, guestY = 0, guestW = 0, guestH = 0;  // the part of the framebuffer it was copied from
        StatePicture picture;
    };
    std::vector<Copy> copies;
    StatePicture screen;  // saving only: what the player saw

    void finish();              // the renderer is done with it
    bool wait(int milliseconds);  // until it is

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool done_ = false;
};

struct SavedState {
    std::vector<uint8_t> guest;  // memory, threads and devices
    std::shared_ptr<StateShot> shot;
};

/// Both wait for a moment at which the game can be stopped, and give up after a few
/// seconds. One at a time, not on the guest's or the renderer's thread.
std::shared_ptr<SavedState> state_save();
enum class StateLoad { Done, Busy, Bad };
StateLoad state_load(std::shared_ptr<SavedState> state);

/// The guest shows a picture: whether the renderer keeps it for StateShot::screen.
bool state_wants_picture();

// ---- For hle.cpp and intr.cpp, on the guest's thread
extern std::atomic<int> g_state_request;  // 0: nothing to do
void state_try_save(const fepor::Context& c);  // in OSSaveContext
void state_try_load();                                          // where interrupts are looked for
[[noreturn]] void state_enter();                                // on the guest's first stack

}  // namespace fepor::rt
