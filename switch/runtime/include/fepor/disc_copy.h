// SPDX-License-Identifier: GPL-2.0-or-later
// Loading a chapter takes dozens of small reads from all over the disc image, and the SD card
// needs long for each. So a thread copies the parts with the game's files into spare memory
// while the game runs. Movies and music stay on the card: they are read from front to back.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace fepor::rt {

class DiscCopy {
public:
    struct Part {
        uint64_t from, to;  // of the image file
    };
    ~DiscCopy() { stop(); }

    /// Start copying. busy: whether the game waits for the disc now.
    void start(const std::string& path, std::vector<Part> parts, bool (*busy)());
    void stop();
    /// Whether all of these bytes are in memory; if so, they are copied to buf. Any thread.
    bool read(uint64_t offset, uint8_t* buf, size_t len) const;

private:
    static constexpr size_t kBlock = 1u << 20;
    struct Held {
        uint64_t from, to;
        size_t first;  // of blocks_
    };
    void run(const std::string& path, bool (*busy)());

    std::vector<Held> parts_;                          // by offset
    std::vector<std::unique_ptr<uint8_t[]>> blocks_;   // not resized once the thread runs
    std::atomic<size_t> ready_{0};                     // blocks from the first one on
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

/// What the game's reads cost since the last call, for the log.
struct DiscStats {
    std::atomic<uint32_t> reads{0}, bytes{0}, microseconds{0}, longest{0};
};
extern DiscStats g_disc_stats;

}  // namespace fepor::rt
