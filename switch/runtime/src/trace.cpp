// SPDX-License-Identifier: GPL-2.0-or-later
// Development tracing, selected with FEPOR_TRACE=hw,calls,irq,vi,di,switch,gxstats
// (trace.rs). The ring and first-seen list feed crash and watchdog reports.
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "fepor/rt.h"

#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <mutex>
#include <thread>
#include <unistd.h>

namespace fepor::rt {

bool Trace::want(const char* key) const {
    if (hw && std::strcmp(key, "hw") == 0) return true;
    if (calls && std::strcmp(key, "calls") == 0) return true;
    if (irq && std::strcmp(key, "irq") == 0) return true;
    if (vi && std::strcmp(key, "vi") == 0) return true;
    if (di && std::strcmp(key, "di") == 0) return true;
    if (gxstats && std::strcmp(key, "gxstats") == 0) return true;
    if (switch_log && std::strcmp(key, "switch") == 0) return true;
    return false;
}

void Trace::enter(uint32_t addr) {
    if (has_mark && after_mark.size() < 6000) after_mark.push_back(addr);
    if (seen.insert(addr).second) first_seen.push_back(addr);
    ring[next % kRing] = addr;
    next += 1;
}

std::vector<uint32_t> Trace::recent(size_t n) const {
    size_t count = n;
    if (count > next) count = (size_t)next;
    if (count > kRing) count = kRing;
    std::vector<uint32_t> out;
    out.reserve(count);
    for (uint64_t i = next - count; i < next; i++) out.push_back(ring[i % kRing]);
    return out;
}

void Trace::di_read(uint32_t word_offset) {
    if (!has_mark && has_mark_di && word_offset >= mark_di) {
        has_mark = true;
        mark = first_seen.size();
    }
}

void trace_init(Trace& t) {
    const char* env = std::getenv("FEPOR_TRACE");
    const std::string v = env ? env : "";
    auto has = [&v](const char* key) {
        size_t pos = 0;
        while (pos <= v.size()) {
            size_t comma = v.find(',', pos);
            std::string item = v.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
            while (!item.empty() && item.front() == ' ') item.erase(item.begin());
            if (item == key || item == "all") return true;
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
        return false;
    };
    t.hw = has("hw");
    t.calls = has("calls");
    t.irq = has("irq");
    t.vi = has("vi");
    t.di = has("di");
    t.gxstats = has("gxstats");
    t.switch_log = has("switch");
    if (const char* m = std::getenv("FEPOR_MARK_DI")) {
        t.has_mark_di = true;
        t.mark_di = (uint32_t)std::strtoul(m, nullptr, 16);
    }
}

// V29: background log.
// Each log line used to be one write() to the SD card on the thread that logged
// it. The renderer prints about 25 lines every two seconds and the GX worker
// prints its own, and while the game loads from the same card one write can take
// over a second: the frame queue filled, the GX worker stopped and the game's
// GPU watchdog aborted the frame (the V28 freezes). After log_async_start() the
// lines go to a memory ring and a low-priority thread writes them in batches.
namespace {
constexpr size_t kLogRing = 256 * 1024;
constexpr size_t kLogBatch = 32 * 1024;
constexpr uint32_t kLogPeriodMs = 4000;
std::mutex g_log_mutex;        // ring bookkeeping; never held during I/O
std::mutex g_log_io;           // one writer at a time
char g_log_ring[kLogRing];
std::atomic<uint64_t> g_log_head{0}, g_log_tail{0};  // bytes appended / written
uint64_t g_log_lost = 0;       // lines dropped because the ring was full
uint64_t g_log_slowest = 0;    // longest batch write since the last report, ns
std::atomic<bool> g_log_async{false};

void write_all(const char* p, size_t len) {
    while (len) {
        const ssize_t w = ::write(2, p, len);
        if (w <= 0) break;
        p += w;
        len -= (size_t)w;
    }
}

bool log_append(const char* p, size_t len) {
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const uint64_t head = g_log_head.load(std::memory_order_relaxed);
    if (head + len - g_log_tail.load(std::memory_order_acquire) > kLogRing) {
        ++g_log_lost;
        return false;
    }
    const size_t at = (size_t)(head % kLogRing);
    const size_t first = std::min(len, kLogRing - at);
    std::memcpy(g_log_ring + at, p, first);
    std::memcpy(g_log_ring, p + first, len - first);
    g_log_head.store(head + len, std::memory_order_release);
    return true;
}

void* log_writer(void*) {
    pin_thread("log writer", 2, 0x3b);  // below the renderer on its core
    for (;;) {
        // Short sleeps so a burst cannot fill the ring; one write per period.
        for (uint32_t ms = 0; ms < kLogPeriodMs; ms += 250) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            if (g_log_head.load(std::memory_order_acquire) - g_log_tail.load(std::memory_order_relaxed) >= kLogBatch) break;
        }
        const uint64_t t0 = profile_ns();
        log_flush();
        const uint64_t took = profile_ns() - t0;
        uint64_t lost;
        {
            std::lock_guard<std::mutex> lk(g_log_mutex);
            lost = g_log_lost;
            g_log_lost = 0;
        }
        g_log_slowest = std::max(g_log_slowest, took);
        if (g_log_slowest >= 50000000ull || lost) {
            log_printf("log: SD write took %.0f ms in the background, %llu lines lost\n",
                       (double)g_log_slowest / 1e6, (unsigned long long)lost);
            g_log_slowest = 0;
        }
    }
    return nullptr;
}
}  // namespace

void log_flush() {
    std::lock_guard<std::mutex> io(g_log_io);
    const uint64_t head = g_log_head.load(std::memory_order_acquire);
    uint64_t tail = g_log_tail.load(std::memory_order_relaxed);
    while (tail != head) {
        const size_t at = (size_t)(tail % kLogRing);
        const size_t n = (size_t)std::min<uint64_t>(head - tail, kLogRing - at);
        write_all(g_log_ring + at, n);
        tail += n;
        // Released after the write, so a crash report can still print these bytes.
        g_log_tail.store(tail, std::memory_order_release);
    }
}

void log_crash_dump() {
    // Crash handler only: no locks, because the crashed thread may hold them. A
    // batch that was being written may appear twice.
    const uint64_t head = g_log_head.load(std::memory_order_acquire);
    uint64_t tail = g_log_tail.load(std::memory_order_acquire);
    if (head - tail > kLogRing) return;
    while (tail != head) {
        const size_t at = (size_t)(tail % kLogRing);
        const size_t n = (size_t)std::min<uint64_t>(head - tail, kLogRing - at);
        write_all(g_log_ring + at, n);
        tail += n;
    }
}

void log_async_start() {
    pthread_t th;
    if (pthread_create(&th, nullptr, log_writer, nullptr) != 0) return;  // keep direct writes
    pthread_detach(th);
    g_log_async.store(true, std::memory_order_release);
}

void log_printf(const char* fmt, ...) {
    static std::mutex mu;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    const size_t len = (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1;
    if (g_log_async.load(std::memory_order_acquire)) {
        log_append(buf, len);
        return;
    }
    std::lock_guard<std::mutex> lk(mu);
    write_all(buf, len);
}

}  // namespace fepor::rt
