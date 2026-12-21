// SPDX-License-Identifier: GPL-2.0-or-later
// Development tracing, selected with FEPOR_TRACE=hw,calls,irq,vi,di,switch,gxstats
// (trace.rs). The ring and first-seen list feed crash and watchdog reports.
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "fepor/rt.h"

#include <cstdarg>
#include <cstdio>
#include <mutex>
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

void log_printf(const char* fmt, ...) {
    static std::mutex mu;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    const size_t len = (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1;
    std::lock_guard<std::mutex> lk(mu);
    size_t off = 0;
    while (off < len) {
        const ssize_t w = ::write(2, buf + off, len - off);
        if (w <= 0) break;
        off += (size_t)w;
    }
}

}  // namespace fepor::rt
