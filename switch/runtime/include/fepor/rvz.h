// SPDX-License-Identifier: GPL-2.0-or-later
// Reads GameCube discs in Dolphin's .rvz format as if they were plain images. The format:
// https://github.com/dolphin-emu/dolphin/blob/master/docs/WiaAndRvz.md
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace fepor::rt {

class Rvz {
public:
    /// Reads exactly `len` bytes of the file; false when it cannot.
    using ReadFile = std::function<bool(uint64_t offset, uint8_t* buf, size_t len)>;

    static bool is_rvz(const uint8_t (&head)[4]);
    bool open(ReadFile file, std::string* err);
    uint64_t size() const { return size_; }  // of the disc
    /// Any thread.
    bool read_at(uint64_t offset, uint8_t* buf, size_t len);
    /// Which bytes of the file a part of the disc is made of: adds (from, to) for each chunk.
    void where(uint64_t offset, uint64_t len, std::vector<std::pair<uint64_t, uint64_t>>& out) const;

private:
    // The disc is cut into chunks that are packed one by one. A run is a part of the
    // disc whose chunks follow each other in the list.
    struct Run {
        uint64_t offset, size;
        uint32_t first, count;
    };
    struct Chunk {
        uint32_t at;      // in the file, in units of 4 bytes
        uint32_t stored;  // bytes there; bit 31: compressed
        uint32_t packed;  // not 0: size before the disc's padding is filled in
    };
    struct Kept {
        uint32_t chunk = UINT32_MAX;
        uint64_t used = 0;
        std::vector<uint8_t> data;
    };
    bool unpack(bool compressed, const std::vector<uint8_t>& in, size_t size, std::vector<uint8_t>& out, size_t room);
    bool table(uint64_t at, uint32_t stored, size_t size, std::vector<uint8_t>& out);
    const uint8_t* chunk(uint32_t number, uint64_t offset, size_t len);

    ReadFile file_;
    uint64_t size_ = 0;
    uint32_t chunkSize_ = 0;
    bool zstd_ = false;
    uint8_t head_[0x80] = {};  // the start of the disc is kept in the file's own header
    std::vector<Run> runs_;
    std::vector<Chunk> chunks_;

    std::mutex mu_;
    std::vector<Kept> kept_;
    uint64_t clock_ = 0;
    std::vector<uint8_t> raw_, packed_;
};

}  // namespace fepor::rt
