// SPDX-License-Identifier: GPL-2.0-or-later
// Buffered logger for the Switch front end (and, later, the runtime).
#pragma once

#include <cstdarg>
#include <cstddef>
#include <cstdio>

namespace fepor_nx {

// SD card writes can stall for about a quarter of a second, so lines stay in a
// RAM buffer and go to the card in chunks.
class Logger {
public:
    void open(const char* path);
    void close();
    void flush();
    void line(const char* fmt, ...) __attribute__((format(printf, 2, 3)));

private:
    FILE* file_ = nullptr;
    size_t len_ = 0;
    char buf_[32 * 1024]{};
};

extern Logger log;

// Milliseconds since the boot tick (for log line prefixes).
void set_boot_tick(unsigned long long tick);
double now_ms();

}  // namespace fepor_nx
