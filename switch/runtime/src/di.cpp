// SPDX-License-Identifier: GPL-2.0-or-later
// Disc Interface (0xCC006000): the DVD drive, answered by reading the player's disc image directly
// (di.rs). Disc reads run on their own thread and complete with the drive's transfer interrupt, as on the
// console; every other command completes immediately. Only what the SDK uses is modelled: inquiry, read, seek,
// and the status/interrupt registers.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "fepor/port_hooks.h"
#include "fepor/disc_copy.h"
#include "fepor/rt.h"
#include "fepor/state_io.h"

namespace fepor::rt {
namespace {

constexpr uint32_t DISR = 0x00;
constexpr uint32_t DICVR = 0x04;
constexpr uint32_t DICMDBUF0 = 0x08;
constexpr uint32_t DICMDBUF1 = 0x0C;
constexpr uint32_t DICMDBUF2 = 0x10;
constexpr uint32_t DIMAR = 0x14;
constexpr uint32_t DILENGTH = 0x18;
constexpr uint32_t DICR = 0x1C;
constexpr uint32_t DIIMMBUF = 0x20;
constexpr uint32_t DICFG = 0x24;

constexpr uint32_t SR_BRKINT = 1 << 6;
constexpr uint32_t SR_TCINT = 1 << 4;
constexpr uint32_t SR_DEINT = 1 << 2;
// Interrupt flags clear when written with 1.
constexpr uint32_t SR_W1C = SR_BRKINT | SR_TCINT | SR_DEINT;
constexpr uint32_t CVR_INT = 1 << 2;

bool env_has(const char* key) {
    const char* env = std::getenv("FEPOR_TRACE");
    if (!env) return false;
    const std::string v(env);
    size_t pos = 0;
    while (pos <= v.size()) {
        const size_t comma = v.find(',', pos);
        std::string item = v.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        while (!item.empty() && item.front() == ' ') item.erase(item.begin());
        if (item == key || item == "all") return true;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return false;
}

}  // namespace

struct Di::Impl {
    Disc* disc = nullptr;
    uint32_t regs[10] = {};
    uint32_t status = 0;
    uint32_t cover = 0;
    bool trace = false;

    // One read in flight, like the drive. The guest thread cannot wait for the SD
    // access: it also mixes the sound.
    std::thread reader;
    std::mutex mu;
    std::condition_variable cv;
    bool stop = false, request = false;  // guarded by mu
    uint64_t rd_offset = 0;
    uint8_t* rd_dst = nullptr;
    size_t rd_len = 0;
    uint32_t rd_ticket = 0;  // graphics commands issued before the read
    // Reader thread only: the last blocks read from the SD card. The game loads with
    // hundreds of small reads, mostly in order. Small reads fetch their whole block,
    // and the blocks after a run of reads are fetched while the game works on what it has.
    static constexpr size_t kPart = 512 * 1024, kCacheBlock = 64 * 1024, kSlots = 48;
    struct Slot {
        uint64_t block = UINT64_MAX;
        uint32_t used = 0;
    };
    std::vector<uint8_t> bounce;  // kPart, then the slots
    Slot slots[kSlots];
    uint32_t clock = 0;
    uint64_t run_end = UINT64_MAX;      // end of the previous read
    uint64_t ahead = 0, ahead_end = 0;  // blocks still to fetch
    std::atomic<bool> done{false};
    bool ok = true;     // written before done
    bool busy = false;  // guest thread only

    ~Impl() {
        {
            std::lock_guard<std::mutex> lk(mu);
            stop = true;
        }
        cv.notify_all();
        if (reader.joinable()) reader.join();
    }

    // Never let the system read straight into guest RAM. While a file read
    // runs, the Switch takes the destination pages away from the program, and the
    // GX worker would fault on a display list there. It is also behind the guest:
    // the console's drive needs longer to seek than the GPU to finish, so let the
    // commands issued before the read finish before replacing data.
    bool read_to_ram() {
        if (bounce.empty()) bounce.resize(kPart + kSlots * kCacheBlock);
        // Close behind the previous read: the game skips padding between files.
        const bool run = rd_offset >= run_end && rd_offset - run_end < kCacheBlock;
        run_end = rd_offset + rd_len;
        ahead = (run_end + kCacheBlock - 1) / kCacheBlock;
        ahead_end = run ? ahead + 3 : ahead;
        for (size_t at = 0; at < rd_len;) {
            const uint64_t pos = rd_offset + at;
            const size_t in = (size_t)(pos % kCacheBlock);
            size_t n = std::min(kCacheBlock - in, rd_len - at);
            const uint8_t* from = find(pos / kCacheBlock);
            if (!from && rd_len < kCacheBlock) from = fetch(pos / kCacheBlock);
            if (from) {
                from += in;
            } else {
                // Large reads go straight through, up to the next block at hand.
                while (n < rd_len - at && n + kCacheBlock <= kPart && !find((pos + n) / kCacheBlock))
                    n = std::min(n + kCacheBlock, rd_len - at);
                if (!disc->read_at(pos, bounce.data(), n)) return false;
                from = bounce.data();
            }
            if (at == 0)
                for (int i = 0; i < 2000 && !machine().hw.gx_decoded(rd_ticket); i++)
                    std::this_thread::sleep_for(std::chrono::microseconds(250));
            std::memcpy(rd_dst + at, from, n);
            fepor::memory_written((uint32_t)(rd_dst + at - machine().ram_ptr()), (uint32_t)n);
            at += n;
        }
        return true;
    }

    const uint8_t* find(uint64_t block) {
        for (size_t i = 0; i < kSlots; i++)
            if (slots[i].block == block) {
                slots[i].used = ++clock;
                return bounce.data() + kPart + i * kCacheBlock;
            }
        return nullptr;
    }

    // Read a block into the slot unused for longest. Null at the end of the disc or on an error.
    const uint8_t* fetch(uint64_t block) {
        if ((block + 1) * kCacheBlock > disc->size()) return nullptr;
        size_t i = 0;
        for (size_t k = 1; k < kSlots; k++)
            if (slots[k].used < slots[i].used) i = k;
        uint8_t* const to = bounce.data() + kPart + i * kCacheBlock;
        slots[i].block = UINT64_MAX;
        if (!disc->read_at(block * kCacheBlock, to, kCacheBlock)) return nullptr;
        slots[i] = {block, ++clock};
        return to;
    }

    void reader_loop() {
        pin_thread("disc reader", 1, -1);
        std::unique_lock<std::mutex> lk(mu);
        for (;;) {
            // Nothing asked for: fetch ahead, one block at a time.
            while (!stop && !request && ahead < ahead_end) {
                lk.unlock();
                if (!find(ahead)) fetch(ahead);
                ++ahead;
                lk.lock();
            }
            cv.wait(lk, [&] { return stop || request; });
            if (stop) return;
            request = false;
            lk.unlock();
            const uint64_t begin = profile_ns();
            ok = read_to_ram();
            const uint32_t took = uint32_t((profile_ns() - begin) / 1000);
            g_disc_stats.reads.fetch_add(1, std::memory_order_relaxed);
            g_disc_stats.bytes.fetch_add(uint32_t(rd_len), std::memory_order_relaxed);
            g_disc_stats.microseconds.fetch_add(took, std::memory_order_relaxed);
            if (took > g_disc_stats.longest.load(std::memory_order_relaxed))
                g_disc_stats.longest.store(took, std::memory_order_relaxed);
            done.store(true, std::memory_order_release);
            done.notify_all();
            lk.lock();
        }
    }

    void start_read(uint64_t offset, uint8_t* dst, size_t n) {
        if (!reader.joinable()) reader = std::thread([this] { reader_loop(); });
        const uint32_t ticket = machine().hw.gx_ticket();
        {
            std::lock_guard<std::mutex> lk(mu);
            rd_offset = offset;
            rd_dst = dst;
            rd_len = n;
            rd_ticket = ticket;
            done.store(false, std::memory_order_relaxed);
            request = true;
        }
        busy = true;
        cv.notify_one();
    }

    // Guest thread: finish the command once its data is in RAM.
    void poll() {
        if (__builtin_expect(!busy, 1) || !done.load(std::memory_order_acquire)) return;
        busy = false;
        if (!ok) die("disc read at %#llx failed", (unsigned long long)rd_offset);
        finish(true);
    }

    void finish(bool dma) {
        if (dma) {
            // The driver measures how much was transferred from what remains.
            regs[DIMAR / 4] = regs[DIMAR / 4] + regs[DILENGTH / 4];
            regs[DILENGTH / 4] = 0;
        }
        regs[DIIMMBUF / 4] = 0;
        regs[DICR / 4] &= ~1u;
        status |= SR_TCINT;
    }

    void execute(uint32_t cr, uint8_t* ram) {
        const uint32_t cmd = regs[DICMDBUF0 / 4];
        const bool dma = (cr & 2) != 0;
        if ((cmd >> 24) == 0xA8) machine().trace.di_read(regs[DICMDBUF1 / 4]);
        const size_t mar = regs[DIMAR / 4] & 0x03FFFFE0u;
        const size_t len = regs[DILENGTH / 4];
        if (trace) {
            log_printf("di: cmd 0x%08x arg1 0x%x arg2 0x%x mar 0x%zx len 0x%zx dma %d\n", cmd, regs[DICMDBUF1 / 4],
                       regs[DICMDBUF2 / 4], mar, len, dma ? 1 : 0);
        }
        const size_t ram_len = (size_t)kRamSize + kRamSlack;
        switch (cmd >> 24) {
            case 0x12:
                // Inquiry: drive revision information.
                if (dma && mar + len <= ram_len) std::memset(ram + mar, 0, len);
                break;
            case 0xA8: {
                // Read: offset in words in CMDBUF1, length in CMDBUF2.
                const uint64_t offset = (uint64_t)regs[DICMDBUF1 / 4] * 4;
                const size_t n = regs[DICMDBUF2 / 4];
                if (disc && dma && mar + len <= ram_len && n <= len) {
                    start_read(offset, ram + mar, n);
                    return;
                }
                break;
            }
            default: break;  // seek, stop motor, audio streaming: nothing to do
        }
        finish(dma);
    }
};

Di::Di() : impl_(std::make_unique<Impl>()) { impl_->trace = env_has("di"); }
Di::~Di() = default;

void Di::attach(Disc* disc) { impl_->disc = disc; }

void Di::reset() {
    Impl& im = *impl_;
    if (im.busy) im.done.wait(false, std::memory_order_acquire);  // it writes into guest RAM
    im.busy = false;
    for (uint32_t& r : im.regs) r = 0;
    im.status = im.cover = 0;
}

bool Di::loading() const { return impl_->busy && !impl_->done.load(std::memory_order_acquire); }

bool Di::busy() const {
    impl_->poll();
    return impl_->busy;
}

void Di::state(StateIo& io) { io(impl_->regs, impl_->status, impl_->cover); }

bool Di::interrupt_pending() const {
    impl_->poll();
    const uint32_t status = impl_->status;
    const uint32_t cover = impl_->cover;
    const uint32_t mask = ((status >> 1 & 1) << 2) | ((status >> 3 & 1) << 4) | ((status >> 5 & 1) << 6);
    return (status & SR_W1C & mask) != 0 || ((cover & CVR_INT) != 0 && (cover & 2) != 0);
}

uint32_t Di::read(uint32_t off, uint32_t size) {
    (void)size;
    Impl& im = *impl_;
    im.poll();
    switch (off) {
        case DISR: return im.status;
        case DICVR: return im.cover;
        case DICFG: return 1;
        default:
            if (off <= DIIMMBUF) return im.regs[off / 4];
            return 0;
    }
}

void Di::write(uint32_t off, uint32_t value, uint8_t* ram) {
    Impl& im = *impl_;
    im.poll();
    switch (off) {
        case DISR:
            // Masks are plain storage; flags clear on write of 1.
            im.status = (value & ~SR_W1C) | (im.status & SR_W1C & ~(value & SR_W1C));
            break;
        case DICVR: im.cover = (value & 2) | (im.cover & CVR_INT & ~(value & CVR_INT)); break;
        case DICR:
            if ((value & 1) && im.busy) {
                // The SDK never does this; keep the order if something does.
                im.done.wait(false, std::memory_order_acquire);
                im.poll();
            }
            im.regs[DICR / 4] = value;
            if (value & 1) im.execute(value, ram);
            break;
        default:
            if (off <= DIIMMBUF) im.regs[off / 4] = value;
            break;
    }
}

}  // namespace fepor::rt
