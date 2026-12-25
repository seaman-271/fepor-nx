// SPDX-License-Identifier: GPL-2.0-or-later
// Save states for the PC programs: tests and profiles begin in the middle of the game.
//   FEPOR_LOAD_STATE=<path>            load <path>.state right after the start
//                                      several, by commas: the next one every FEPOR_STATE_EVERY pictures (300)
//   FEPOR_SAVE_STATE=<frame>:<path>[,...]   save when that many pictures were shown
//   FEPOR_RAM_OUT=<frame>:<path>        write the first 24 MB of the guest's memory at that picture
//   FEPOR_POKE=<frame>:<address>:<byte>, both hexadecimal: change one byte at that picture
#pragma once

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <thread>

#include "fepor/rt.h"
#include "fepor/state.h"
#include "fepor/state_file.h"

inline void state_env_start() {
    using namespace fepor::rt;
    if (const char* ram = std::getenv("FEPOR_RAM_OUT"))  // <frame>:<path>  the guest's memory at that picture
        new std::thread([ram] {
            const uint64_t frame = std::strtoull(ram, nullptr, 10);
            while (g_stats.game_frames < frame) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            if (std::FILE* f = std::fopen(std::strchr(ram, ':') + 1, "wb")) {
                std::fwrite(machine().ram_ptr(), 1, 24u << 20, f);
                std::fclose(f);
            }
        });
    if (const char* poke = std::getenv("FEPOR_POKE"))
        new std::thread([poke] {
            unsigned frame = 0, at = 0, value = 0;
            if (std::sscanf(poke, "%u:%x:%x", &frame, &at, &value) != 3) return;
            while (g_stats.game_frames < frame) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            machine().ram_ptr()[at & 0x1FFFFFF] = (uint8_t)value;
        });
    const char* load = std::getenv("FEPOR_LOAD_STATE");
    const char* save = std::getenv("FEPOR_SAVE_STATE");
    if (!load && !save) return;
    // Never detached: the console's threads cannot be.
    new std::thread([load, saves = std::string(save ? save : "")] {
        const auto until = [](uint64_t frame) {
            while (g_stats.game_frames < frame) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        };
        const char* every = std::getenv("FEPOR_STATE_EVERY");
        for (const char* at = load; at && *at;) {
            const size_t n = std::strcspn(at, ",");
            const std::string path(at, n);
            until(at == load ? 30 : g_stats.game_frames + (every ? std::atoi(every) : 300));
            at += n + (at[n] == ',');
            const auto state = state_read(path);
            const int got = state ? (int)state_load(state) : -1;
            log_printf("host: state %s: %s, retrace %llu\n", path.c_str(), got == 0 ? "loaded" : "NOT loaded",
                         (unsigned long long)machine().hw.retraces());
            if (got != 0) std::_Exit(3);
        }
        for (size_t at = 0; at < saves.size();) {
            const size_t end = std::min(saves.find(',', at), saves.size()), colon = saves.find(':', at);
            until(std::strtoull(saves.c_str() + at, nullptr, 10));
            const std::string path = saves.substr(colon + 1, end - colon - 1);
            const auto state = state_save();
            const bool ok = state && state_write(path, *state, std::time(nullptr));
            log_printf("host: state %s: %s, retrace %llu\n", path.c_str(), ok ? "saved" : "NOT saved",
                         (unsigned long long)machine().hw.retraces());
            at = end + 1;
        }
    });
}
