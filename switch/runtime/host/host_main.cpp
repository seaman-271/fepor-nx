// SPDX-License-Identifier: GPL-2.0-or-later
// Headless PC harness for the portable runtime (phase P2/P3): loads a GameCube ISO
// (out/game.iso), boots the recompiled game and runs it for a time limit.
// Mirrors the reference game binary's environment knobs where they apply:
//   --iso PATH        disc image (default: $FEPOR_ISO or out/game.iso)
//   --card PATH       memory card .raw for slot A (default: $FEPOR_MEMCARD_A; "none" = no card)
//   --seconds N       run time limit (default: $FEPOR_SECONDS or 20)
//   --frames N        stop after N game frames (default: $FEPOR_FRAMES, 0 = off)
//   FEPOR_TRACE=hw,calls,irq,vi,di,switch,gxstats
//   FEPOR_WATCHDOG=N  after N s print where the guest is and exit 124
//   FEPOR_PAD=...     pad script (handled inside Si, by retrace count;
//                     FEPOR_PAD_CLOCK=frames counts presented game frames)
//   FEPOR_RENDER=off  use the counting GX sink only (default: software renderer)
//   FEPOR_DUMP_FRAMES=dir, FEPOR_DUMP_EVERY=n  PPM frame dumps from the renderer
//   FEPOR_DUMP_TEV=dir  dump each TEV -> GLSL shader variant (frag_<key>.glsl,
//                     vert_<n_uv>.glsl) for tools/tev-check.sh; works with or
//                     without the software renderer (with FEPOR_RENDER=off the
//                     run is fast: draws are only counted and dumped)
#include <pthread.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "tev_dump_sink.h"

#include "fepor/dispatch.h"
#include "fepor/rt.h"

namespace {

fepor::rt::Disc g_disc;
std::atomic<bool> g_done{false};

std::string env_or(const char* name, const char* fallback) {
    const char* v = std::getenv(name);
    return (v && *v) ? v : fallback;
}

[[noreturn]] void finish(int code, const char* why) {
    bool expected = false;
    if (!g_done.compare_exchange_strong(expected, true)) {
        // Another reporter is already printing; wait until it exits the process.
        for (;;) std::this_thread::sleep_for(std::chrono::seconds(10));
    }
    const fepor::rt::Machine& m = fepor::rt::machine();
    const fepor::rt::GxStats gx = m.hw.gx_stats();
    std::fprintf(stderr,
                 "host: %s after %.2f s: retraces=%llu game_frames=%llu switches=%llu draws=%llu copies=%llu unknown=%llu\n",
                 why, (double)fepor::rt::now_ns() / 1e9, (unsigned long long)fepor::rt::g_stats.retraces,
                 (unsigned long long)fepor::rt::g_stats.game_frames,
                 (unsigned long long)fepor::rt::g_stats.switches, (unsigned long long)gx.draws,
                 (unsigned long long)gx.copies, (unsigned long long)gx.unknown);
    std::fflush(nullptr);
    std::_Exit(code);
}

void write_first_seen() {
    const char* path = std::getenv("FEPOR_FIRST_SEEN");
    if (!path || !*path) return;
    if (FILE* f = std::fopen(path, "w")) {
        for (uint32_t a : fepor::rt::machine().trace.first_seen) std::fprintf(f, "%08x\n", a);
        std::fclose(f);
    }
}

void print_guest_state(bool full) {
    fepor::rt::Machine& m = fepor::rt::machine();
    if (fepor::Context* c = fepor::rt::abi_current()) {
        std::fprintf(stderr, "  r1=%08x lr=%08x ctr=%08x r3=%08x msr=%04x\n", c->r[1], c->lr, c->ctr, c->r[3], c->msr);
        std::fprintf(stderr, "  r2=%08x r13=%08x\n", c->r[2], c->r[13]);
    }
    const auto recent = m.trace.recent(32);
    if (!recent.empty()) {
        std::fprintf(stderr, "  recent calls (oldest first):");
        for (uint32_t a : recent) std::fprintf(stderr, " %08x", a);
        std::fprintf(stderr, "\n");
    }
    if (full && !m.trace.first_seen.empty()) {
        const size_t n = m.trace.first_seen.size();
        const size_t from = n > 120 ? n - 120 : 0;
        std::fprintf(stderr, "  newest functions (%zu of %zu):", n - from, n);
        for (size_t i = from; i < n; i++) std::fprintf(stderr, " %08x", m.trace.first_seen[i]);
        std::fprintf(stderr, "\n");
    }
}

void watchdog_thread(int secs) {
    std::this_thread::sleep_for(std::chrono::seconds(secs));
    if (g_done.load()) return;
    const char* recent_env = std::getenv("FEPOR_RECENT");
    std::fprintf(stderr, "fepor: watchdog: guest still running after %ds\n", secs);
    print_guest_state(true);
    if (recent_env && *recent_env) {
        const auto all = fepor::rt::machine().trace.recent(4096);
        std::fprintf(stderr, "  last %zu calls:", all.size());
        for (uint32_t a : all) std::fprintf(stderr, " %08x", a);
        std::fprintf(stderr, "\n");
    }
    write_first_seen();
    std::fflush(nullptr);
    std::_Exit(124);
}

void* guest_thread(void* arg) {
    const uint32_t entry = *(const uint32_t*)arg;
    fepor::HostFn start = fepor::rt::abi_find_function(entry);
    if (!start) {
        std::fprintf(stderr, "host: entry point %08x has no generated function\n", entry);
        finish(2, "no entry");
    }
    auto ctx = std::make_unique<fepor::Context>();
    *ctx = {};
    ctx->ram = fepor::rt::machine().ram_ptr();
    ctx->spr[287] = 0x00083214u;  // Gekko PVR
    fepor::Context* raw = ctx.get();
    fepor::rt::sched_init(raw);
    fepor::rt::hle_run(start, raw);
    if (fepor::rt::sched_unwinding()) fepor::rt::sched_serve_boot();
    std::fprintf(stderr, "host: the entry point %08x returned\n", entry);
    finish(0, "entry returned");
}

}  // namespace

int main(int argc, char** argv) {
    std::string iso = env_or("FEPOR_ISO", "out/game.iso");
    std::string card = env_or("FEPOR_MEMCARD_A", "");
    int seconds = std::atoi(env_or("FEPOR_SECONDS", "20").c_str());
    int max_frames = std::atoi(env_or("FEPOR_FRAMES", "0").c_str());
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "host: %s needs a value\n", a.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--iso" || a == "--disc") {
            iso = next();
        } else if (a == "--card") {
            card = next();
        } else if (a == "--seconds") {
            seconds = std::atoi(next().c_str());
        } else if (a == "--frames") {
            max_frames = std::atoi(next().c_str());
        } else {
            std::fprintf(stderr, "usage: %s [--iso PATH] [--card PATH|none] [--seconds N] [--frames N]\n", argv[0]);
            return 2;
        }
    }

    fepor::rt::Machine& m = fepor::rt::machine();
    std::string err;
    if (!g_disc.open(iso, &err)) {
        std::fprintf(stderr, "host: %s\n", err.c_str());
        return 2;
    }
    std::fprintf(stderr, "host: disc %s, %llu bytes (%s)\n", g_disc.game_id().c_str(), (unsigned long long)g_disc.size(),
                 iso.c_str());

    if (!card.empty() && card != "none") {
        // Never write to the supplied card: work on a copy under out/ (git-ignored).
        const std::string work = "out/cards/work.raw";
        std::error_code ec;
        std::filesystem::create_directories("out/cards", ec);
        if (std::filesystem::exists(card)) {
            std::filesystem::copy_file(card, work, std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                std::fprintf(stderr, "host: cannot copy memory card %s to %s: %s\n", card.c_str(), work.c_str(),
                             ec.message().c_str());
                return 2;
            }
            std::fprintf(stderr, "host: memory card %s copied to %s (the source is not modified)\n", card.c_str(),
                         work.c_str());
        } else {
            std::error_code rm;
            std::filesystem::remove(work, rm);
            std::fprintf(stderr, "host: memory card %s not found; using a new blank card at %s\n", card.c_str(),
                         work.c_str());
        }
        fepor::rt::MemCard mc;
        if (!mc.open(work, 16, &err)) {
            std::fprintf(stderr, "host: memory card %s: %s\n", work.c_str(), err.c_str());
            return 2;
        }
        m.hw.insert_card(0, std::move(mc));
        std::fprintf(stderr, "host: memory card in slot A: %s\n", work.c_str());
    }

    const std::string render = env_or("FEPOR_RENDER", "on");
    std::unique_ptr<fepor::rt::GxSink> sink;
    if (render != "off" && render != "0" && render != "none") {
        sink = fepor::rt::make_software_renderer();
        std::fprintf(stderr, "host: GX software renderer on (EFB 640x528)\n");
    }
    if (const char* dump = std::getenv("FEPOR_DUMP_TEV"); dump && *dump) {
        std::error_code ec;
        std::filesystem::create_directories(dump, ec);
        if (ec) {
            std::fprintf(stderr, "host: cannot create TEV dump folder %s: %s\n", dump, ec.message().c_str());
            return 2;
        }
        sink = fepor::rt::make_tev_dump_sink(dump, std::move(sink));
        std::fprintf(stderr, "host: TEV shader dump to %s\n", dump);
    }
    if (sink) m.hw.set_sink(std::move(sink));

    uint32_t entry = 0;
    if (!fepor::rt::boot_machine(m, g_disc, &entry, &err)) {
        std::fprintf(stderr, "host: boot: %s\n", err.c_str());
        return 2;
    }
    std::fprintf(stderr, "host: boot ok, entry %08x, code ready for %zu functions\n", entry, fepor_dispatch_count);

    if (const char* wd = std::getenv("FEPOR_WATCHDOG"); wd && std::atoi(wd) > 0)
        std::thread(watchdog_thread, std::atoi(wd)).detach();

    // Time and frame limits (reported from a small poller thread).
    std::thread([seconds, max_frames] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (seconds > 0 && fepor::rt::now_ns() >= (uint64_t)seconds * 1000000000ull) finish(0, "time limit");
            if (max_frames > 0 && fepor::rt::g_stats.game_frames >= (uint64_t)max_frames) finish(0, "frame limit");
        }
    }).detach();

    // The guest nests host frames deeply: give its thread a large stack (the reference uses 256 MiB).
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, (size_t)256 << 20);
    pthread_t th;
    if (pthread_create(&th, &attr, guest_thread, &entry) != 0) {
        std::fprintf(stderr, "host: cannot start the guest thread\n");
        return 2;
    }
    pthread_join(th, nullptr);
    std::fprintf(stderr, "host: guest thread ended\n");
    return 0;
}
