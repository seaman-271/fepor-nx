// SPDX-License-Identifier: GPL-2.0-or-later
#include "fepor/disc_copy.h"

#include <fcntl.h>
#include <malloc.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <new>

#include "fepor/rt.h"

#ifdef __SWITCH__
extern "C" char *fake_heap_start, *fake_heap_end;
#endif

namespace fepor::rt {

DiscStats g_disc_stats;

namespace {

// Bytes that can still be allocated.
size_t spare_memory() {
#ifdef __SWITCH__
    const size_t heap = size_t(fake_heap_end - fake_heap_start), used = size_t(::mallinfo().uordblks);
    return heap > used ? heap - used : 0;
#else
    return size_t{4} << 30;
#endif
}

void nap(int milliseconds) { std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds)); }

}  // namespace

void DiscCopy::start(const std::string& path, std::vector<Part> parts, bool (*busy)()) {
    constexpr size_t kKeepFree = size_t{512} << 20;  // for everything else, such as custom textures
    if (thread_.joinable() || parts.empty()) return;
    size_t blocks = 0;
    for (const Part& p : parts) {
        parts_.push_back({p.from, p.to, blocks});
        blocks += size_t((p.to - p.from + kBlock - 1) / kBlock);
    }
    if (spare_memory() < blocks * kBlock + kKeepFree) {
        log_printf("disc: %zu MB of game files stay on the card, %zu MB of memory are free\n", blocks, spare_memory() >> 20);
        parts_.clear();
        return;
    }
    blocks_.resize(blocks);
    thread_ = std::thread([this, path, busy] { run(path, busy); });
}

void DiscCopy::stop() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
}

void DiscCopy::run(const std::string& path, bool (*busy)()) {
    constexpr size_t kPiece = 128u << 10;  // the game waits for one of them at most
    pin_thread("disc copy", 1, 0x3b);
    const uint64_t begin = profile_ns();
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return;
    bool ok = true;
    for (const Held& part : parts_) {
        size_t number = part.first;
        for (uint64_t at = part.from; ok && !stop_ && at < part.to; number++) {
            blocks_[number].reset(new (std::nothrow) uint8_t[kBlock]);
            uint8_t* const to = blocks_[number].get();
            const size_t size = size_t(std::min<uint64_t>(kBlock, part.to - at));
            ok = to && ::lseek(fd, (off_t)at, SEEK_SET) >= 0;
            for (size_t done = 0; ok && done < size && !stop_;) {
                for (int calm = 0; calm < 2 && !stop_;) {
                    calm = busy() ? 0 : calm + 1;
                    nap(2);
                }
                const ssize_t n = ::read(fd, to + done, std::min(kPiece, size - done));
                ok = n > 0;
                if (ok) done += size_t(n);
            }
            if (!ok || stop_) break;
            at += size;
            ready_.store(number + 1, std::memory_order_release);
        }
    }
    ::close(fd);
    if (!stop_)
        log_printf("disc: %zu of %zu MB of game files copied to memory in %u s\n", ready_.load(), blocks_.size(),
                   unsigned((profile_ns() - begin) / 1'000'000'000));
}

bool DiscCopy::read(uint64_t offset, uint8_t* buf, size_t len) const {
    const size_t ready = ready_.load(std::memory_order_acquire);
    if (!ready || !len) return false;
    const auto after = std::upper_bound(parts_.begin(), parts_.end(), offset,
                                        [](uint64_t at, const Held& p) { return at < p.from; });
    if (after == parts_.begin()) return false;
    const Held& part = *std::prev(after);
    if (offset + len > part.to || part.first + (offset + len - 1 - part.from) / kBlock >= ready) return false;
    for (uint64_t at = offset - part.from; len;) {
        const size_t in = size_t(at % kBlock), n = std::min(len, kBlock - in);
        std::memcpy(buf, blocks_[part.first + size_t(at / kBlock)].get() + in, n);
        buf += n;
        at += n;
        len -= n;
    }
    return true;
}

}  // namespace fepor::rt
