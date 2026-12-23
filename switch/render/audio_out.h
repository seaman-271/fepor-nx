// SPDX-License-Identifier: GPL-2.0-or-later
// Switch audio output for FEPoR-Switch. The runtime's DSP/AI/AX emulation calls
// push() from guest threads with stereo s16 samples at the GameCube AI rate
// (usually 32000 Hz). pump() starts a dedicated thread that owns every libnx
// audout call, resamples to the Switch output rate and keeps a few small
// buffers playing, independent of renderer stalls.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <pthread.h>
#include <vector>

#include "fepor/rt.h"

namespace fepor_nx {

class AudioOut final : public fepor::rt::AudioSink {
public:
    AudioOut() = default;
    ~AudioOut() override;
    AudioOut(const AudioOut&) = delete;
    AudioOut& operator=(const AudioOut&) = delete;

    // Guest threads: queue stereo samples (count is a number of int16 values, L R L R ...).
    void push(uint32_t rate, const int16_t* samples, size_t count) override;
    // Renderer thread: open the output on first use and feed free buffers.
    void pump();
    // Main thread at exit.
    void shutdown();

private:
    bool open_output();
    void trim_locked();  // compaction of the consumed part of the ring (mu_ held)
    void pump_once();    // one pass on the audio thread
    static void* pump_thread(void* self);

    std::mutex mu_;
    std::vector<int16_t> ring_;  // stereo frames
    size_t ring_pos_ = 0;        // first live frame
    uint32_t src_rate_ = 32000;
    double cursor_ = 0.0;  // resampler position in frames from ring_pos_

    // Audio thread only. Re-prime after a complete drain, never on a short push.
    bool priming_ = true;
    uint64_t prime_tick_ = 0;
    uint64_t low_tick_ = 0;  // since when the next block is short
    bool fade_in_ = false;
    int16_t last_[2] = {};  // last sample queued
    bool opened_ = false;
    bool failed_ = false;
    bool thread_started_ = false;
    std::atomic<bool> stop_{false};
    pthread_t thread_{};
    uint32_t out_rate_ = 48000;
    void* bufs_[6] = {};  // opaque OutBuf storage
    bool busy_[6] = {};

    // Counters, all guarded by mu_.
    uint64_t pushes_ = 0, frames_in_ = 0, frames_out_ = 0, underruns_ = 0, peak_ = 0;
    uint64_t logged_pushes_ = 0;
};

}  // namespace fepor_nx
