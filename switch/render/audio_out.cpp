// SPDX-License-Identifier: GPL-2.0-or-later
#include "audio_out.h"

#include <switch.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "fepor/rt.h"

namespace fepor_nx {
namespace {

constexpr uint32_t kOutFrames = 512;            // ~10.7 ms at 48 kHz
constexpr uint32_t kBufBytes = kOutFrames * 4;  // stereo s16
constexpr uint32_t kBufStorage = (kBufBytes + 0xFFF) & ~0xFFFu;
constexpr uint32_t kFade = 96;   // 2 ms: ramps around a gap instead of clicks
constexpr int kOutBufCount = 6;  // ~64 ms of queued audio (fewer underruns)

struct OutBuf {
    AudioOutBuffer b;
    alignas(0x1000) uint8_t data[kBufStorage];
};

}  // namespace

AudioOut::~AudioOut() { shutdown(); }

bool AudioOut::open_output() {
    Result rc = audoutInitialize();
    if (R_FAILED(rc)) {
        fepor::rt::log_printf("audio: audoutInitialize failed (0x%08x); no sound\n", (unsigned)rc);
        return false;
    }
    rc = audoutStartAudioOut();
    if (R_FAILED(rc)) {
        fepor::rt::log_printf("audio: audoutStartAudioOut failed (0x%08x); no sound\n", (unsigned)rc);
        audoutExit();
        return false;
    }
    out_rate_ = audoutGetSampleRate();
    const u32 channels = audoutGetChannelCount();
    const PcmFormat fmt = audoutGetPcmFormat();
    if (out_rate_ == 0 || channels != 2 || fmt != PcmFormat_Int16) {
        fepor::rt::log_printf("audio: unsupported output (%u Hz, %u ch, format %d); no sound\n", (unsigned)out_rate_,
                              (unsigned)channels, (int)fmt);
        audoutStopAudioOut();
        audoutExit();
        return false;
    }
    for (int i = 0; i < kOutBufCount; i++) {
        auto* ob = new OutBuf();
        std::memset(ob, 0, sizeof *ob);
        ob->b.next = nullptr;
        ob->b.buffer = ob->data;
        ob->b.buffer_size = sizeof(ob->data);
        ob->b.data_size = kBufBytes;
        ob->b.data_offset = 0;
        bufs_[i] = ob;
        busy_[i] = false;
    }
    fepor::rt::log_printf("audio: audout ready, %u Hz, %u ch, Int16\n", (unsigned)out_rate_, (unsigned)channels);
    return true;
}

void AudioOut::trim_locked() {
    if (ring_pos_ > 16384) {
        ring_.erase(ring_.begin(), ring_.begin() + (ptrdiff_t)(ring_pos_ * 2));
        ring_pos_ = 0;
    }
}

void AudioOut::push(uint32_t rate, const int16_t* samples, size_t count) {
    if (!samples || count < 2) return;
    if (rate == 0) rate = 32000;
    const size_t frames = count / 2;
    std::lock_guard<std::mutex> lk(mu_);
    pushes_++;
    frames_in_ += frames;
    src_rate_ = rate;
    ring_.insert(ring_.end(), samples, samples + frames * 2);
    // Cap the backlog at about half a second: drop the oldest frames.
    const size_t cap = (size_t)rate / 2;
    const size_t have = ring_.size() / 2 - ring_pos_;
    if (have > cap) {
        const size_t drop = have - cap;
        ring_pos_ += drop;
        cursor_ = std::max(0.0, cursor_ - (double)drop);
    }
    trim_locked();
}

void* AudioOut::pump_thread(void* self) {
    AudioOut* a = (AudioOut*)self;
    fepor::rt::pin_thread("audio pump", 1, 0x2c);
    while (!a->stop_.load(std::memory_order_acquire)) {
        a->pump_once();
        svcSleepThread(2'000'000ULL);  // 2 ms: well below the 10.7 ms output buffer
    }
    return nullptr;
}

void AudioOut::pump() {
    // The renderer thread can block for tens of milliseconds on SD log writes or
    // a wait for frame events; feeding audout from there left gaps in the queued
    // output (menu music crackle). Keep the pump on its own thread instead.
    if (thread_started_) return;
    thread_started_ = true;
    if (pthread_create(&thread_, nullptr, &AudioOut::pump_thread, this) != 0) {
        thread_started_ = false;
        fepor::rt::log_printf("audio: pump thread create failed\n");
    }
}

void AudioOut::pump_once() {
    if (failed_) return;
    if (!opened_) {
        if (!open_output()) {
            failed_ = true;
            return;
        }
        opened_ = true;
    }
    // Reclaim buffers the audio service has finished playing.
    for (;;) {
        AudioOutBuffer* rel = nullptr;
        u32 n = 0;
        const Result rc = audoutGetReleasedAudioOutBuffer(&rel, &n);
        if (R_FAILED(rc) || n == 0 || !rel) break;
        for (int i = 0; i < kOutBufCount; i++) {
            const OutBuf* ob = (const OutBuf*)bufs_[i];
            if (bufs_[i] == rel || (ob && rel && ob->data == rel->buffer)) busy_[i] = false;
        }
    }
    int queued = 0;
    for (bool busy : busy_) queued += busy;
    for (int i = 0; i < kOutBufCount; i++) {
        if (busy_[i]) continue;
        auto* ob = (OutBuf*)bufs_[i];
        int16_t* out = (int16_t*)ob->data;
        std::unique_lock<std::mutex> lk(mu_);
        const size_t avail = ring_.size() / 2 - ring_pos_;
        const double step = (double)src_rate_ / (double)out_rate_;
        auto needed = [&](unsigned blocks) { return size_t(cursor_ + (blocks * kOutFrames - 1) * step) + 2; };
        // Build ~43 ms of real PCM after a drain. Allow short clips to
        // start after 50 ms, and never queue silence before the first push.
        if (priming_) {
            if (avail < 2) return;
            const uint64_t now = armGetSystemTick();
            if (!prime_tick_) prime_tick_ = now;
            if (avail < needed(4) && armTicksToNs(now - prime_tick_) < 50000000ull) return;
            priming_ = false;
            prime_tick_ = 0;
            fade_in_ = true;
        }
        if (avail < needed(1)) {
            // Too little for a block. Wait for more while the last one plays, but
            // send what there is before it ends, so the sound can fade out.
            if (queued > 1) return;
            const uint64_t now = armGetSystemTick();
            if (!low_tick_) low_tick_ = now;
            if (queued == 1 && armTicksToNs(now - low_tick_) < 8000000ull) return;
            if (avail < 2 && !last_[0] && !last_[1]) {
                ++underruns_;
                priming_ = true;
                low_tick_ = 0;
                return;
            }
        }
        low_tick_ = 0;
        const int16_t* src = ring_.empty() ? nullptr : ring_.data() + ring_pos_ * 2;
        bool short_of_data = false;
        uint32_t real = kOutFrames;  // frames with sound
        for (uint32_t k = 0; k < kOutFrames; k++) {
            const size_t idx = (size_t)cursor_;
            if (src && idx + 1 < avail) {
                const float f = (float)(cursor_ - (double)idx);
                const float l = (float)src[idx * 2] + ((float)src[(idx + 1) * 2] - (float)src[idx * 2]) * f;
                const float r = (float)src[idx * 2 + 1] + ((float)src[(idx + 1) * 2 + 1] - (float)src[idx * 2 + 1]) * f;
                out[k * 2] = (int16_t)std::clamp<int32_t>((int32_t)std::lround(l), -32768, 32767);
                out[k * 2 + 1] = (int16_t)std::clamp<int32_t>((int32_t)std::lround(r), -32768, 32767);
                cursor_ += step;
            } else {
                if (!short_of_data) real = k;
                short_of_data = true;
                // Let the last value die away.
                const int32_t left = k - real < kFade ? (int32_t)(kFade - 1 - (k - real)) : 0;
                for (int ch = 0; ch < 2; ch++) {
                    const int32_t from = real ? out[(real - 1) * 2 + ch] : last_[ch];
                    out[k * 2 + ch] = (int16_t)(from * left / (int32_t)kFade);
                }
            }
        }
        if (fade_in_ && real) {
            for (uint32_t k = 0; k < std::min(kFade, real); k++)
                for (int ch = 0; ch < 2; ch++)
                    out[k * 2 + ch] = (int16_t)(out[k * 2 + ch] * (int32_t)k / (int32_t)kFade);
            fade_in_ = false;
        }
        last_[0] = out[kOutFrames * 2 - 2];
        last_[1] = out[kOutFrames * 2 - 1];
        if (short_of_data) {
            ++underruns_;
            priming_ = true;
        }
        // Consume the source frames behind the cursor, keeping one look-ahead frame.
        if (avail >= 2) {
            size_t adv = (size_t)cursor_;
            if (adv > avail - 1) adv = avail - 1;
            ring_pos_ += adv;
            cursor_ -= (double)adv;
            trim_locked();
        } else if (avail == 0) {
            cursor_ = 0.0;
            ring_.clear();
            ring_pos_ = 0;
        }
        frames_out_ += kOutFrames;
        for (uint32_t k = 0; k < kOutFrames * 2; k++) {
            const int32_t a = out[k] < 0 ? -(int32_t)out[k] : (int32_t)out[k];
            if ((uint64_t)a > peak_) peak_ = (uint64_t)a;
        }
        // Neither service calls nor SD writes may block the producer mutex.
        const bool report = pushes_ - logged_pushes_ >= 400;
        const auto pushes = pushes_, input = frames_in_;
        const auto rate = src_rate_;
        if (report) logged_pushes_ = pushes;
        lk.unlock();
        ob->b.next = nullptr;
        ob->b.data_size = kBufBytes;
        ob->b.data_offset = 0;
        const Result rc = audoutAppendAudioOutBuffer(&ob->b);
        if (R_FAILED(rc)) {
            fepor::rt::log_printf("audio: audoutAppendAudioOutBuffer failed (0x%08x)\n", (unsigned)rc);
            failed_ = true;
            busy_[i] = false;
            return;
        }
        busy_[i] = true;
        ++queued;
        if (report) {
            fepor::rt::log_printf(
                "audio: pushes %llu, in frames %llu, out frames %llu, src %u Hz, out %u Hz, peak %llu, starvation "
                "events %llu\n",
                (unsigned long long)pushes, (unsigned long long)input, (unsigned long long)frames_out_, (unsigned)rate,
                (unsigned)out_rate_, (unsigned long long)peak_, (unsigned long long)underruns_);
        }
        if (short_of_data) return;
    }
}

void AudioOut::shutdown() {
    stop_.store(true, std::memory_order_release);
    if (thread_started_) {
        pthread_join(thread_, nullptr);
        thread_started_ = false;
    }
    if (!opened_) return;
    opened_ = false;
    audoutStopAudioOut();
    audoutExit();
    for (int i = 0; i < kOutBufCount; i++) {
        if (bufs_[i]) {
            delete (OutBuf*)bufs_[i];
            bufs_[i] = nullptr;
        }
        busy_[i] = false;
    }
}

}  // namespace fepor_nx
