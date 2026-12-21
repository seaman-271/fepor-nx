// SPDX-License-Identifier: GPL-2.0-or-later
#include "log.h"

#include <switch.h>

#include <cstring>

namespace fepor_nx {

Logger log;

namespace {
unsigned long long g_boot_tick = 0;
}

void set_boot_tick(unsigned long long tick) {
    g_boot_tick = tick;
}

double now_ms() {
    return (double)armTicksToNs(armGetSystemTick() - g_boot_tick) / 1e6;
}

void Logger::open(const char* path) {
    flush();
    if (file_) std::fclose(file_);
    file_ = std::fopen(path, "wb");
}

void Logger::flush() {
    if (file_ && len_) {
        std::fwrite(buf_, 1, len_, file_);
        std::fflush(file_);
        len_ = 0;
    }
}

void Logger::close() {
    flush();
    if (file_) {
        std::fclose(file_);
        file_ = nullptr;
    }
}

void Logger::line(const char* fmt, ...) {
    char text[768];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    size_t count = (size_t)n;
    if (count >= sizeof(text)) count = sizeof(text) - 1;
    if (len_ + count + 32 > sizeof(buf_)) flush();
    if (len_ + count + 32 > sizeof(buf_)) return;  // open() failed
    len_ += (size_t)std::snprintf(buf_ + len_, sizeof(buf_) - len_, "[%9.1f ms] ", now_ms());
    std::memcpy(buf_ + len_, text, count);
    len_ += count;
    buf_[len_++] = '\n';
}

}  // namespace fepor_nx
