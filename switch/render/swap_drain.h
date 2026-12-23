// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

namespace fepor_nx {

// Watches how full the display queue is. The game clock is steered to keep a
// short wait for the display (display_next_vi), so that one finished image stays
// in reserve. A swap is only skipped when the queue stays full for most of a
// second in spite of that: skipping sooner would use up the reserve, and the
// next slightly late frame would miss its refresh.
class SwapDrain {
public:
    // cpuTicks: wait for the image on the CPU. gpuNs: wait for it on the GPU a
    // frame or two ago, which is where a small reserve shows up.
    // Returns 1 when the queue is too full, -1 when it has no reserve, else 0.
    int waited(uint64_t cpuTicks, uint64_t gpuNs) {
        full_ = cpuTicks >= 3 * kMillisecond ? full_ + 1 : 0;
        thin_ = cpuTicks < kMillisecond && gpuNs < 2000000 ? thin_ + 1 : 0;
        stuck_ = cpuTicks >= 6 * kMillisecond ? stuck_ + 1 : 0;
        return full_ >= 3 ? 1 : thin_ >= 3 ? -1 : 0;  // one frame is only jitter
    }
    bool skip() {
        if (stuck_ < 60) return false;
        stuck_ = 0;
        return true;
    }

private:
    static constexpr uint64_t kMillisecond = 19200;  // system ticks
    unsigned full_ = 0, thin_ = 0, stuck_ = 0;       // consecutive frames
};

}  // namespace fepor_nx
