// SPDX-License-Identifier: GPL-2.0-or-later
// FEPoR-Switch game front end (phase P3): boots the disc image from the SD
// card, runs the recompiled game on guest threads and presents its frames with
// the deko3d renderer on the main thread.
//
// SD card layout (sdmc:/switch/FEPoR-Switch/):
//   game.iso                         GameCube USA disc image (GFEE01)
//   saves/MemoryCardA.USA.raw        memory card slot A (optional; blank card when missing)
//   shaders/*.dksh                   compiled shader cache (uam/DKSH, written at boot)
//   logs/game.log                    run log (overwritten each run)
// Controls: A = A, B = B, X = X, Y = Y, Plus = START, ZL or L = L, ZR = R,
// R = Z, left stick = main stick, right stick = C stick, D-pad. MINUS opens
// the settings menu (internal resolution).
// Launch with title takeover (hold R on a game in the home menu).
#include <switch.h>
#include <switch/services/apm.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <pthread.h>

#include "fepor/dispatch.h"
#include "fepor/rt.h"
#include "audio_out.h"
#include "frame_queue.h"
#include "menu.h"
#include "render_dk.h"

// ---- Crash diagnostics ----
// libnx calls this weak hook from its crt0 exception entry with a register
// dump when a user-mode CPU exception (data abort, illegal instruction, bad
// SVC, ...) kills the process. Without it the app dies with no log line, so
// write one compact report to the game log (fd 2) before exiting. The handler
// runs on its own stack and uses only stack buffers and raw write().
// libnx's init.o has weak fallbacks (1 KiB stack): define all three in a
// linkage block so they are real definitions that override the weak ones.
extern "C" {
alignas(16) u8 __nx_exception_stack[0x8000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);
u32 __nx_exception_ignoredebug = 1;
}

namespace {

char* crash_str(char* p, char* end, const char* s) {
    while (*s && p + 1 < end) *p++ = *s++;
    return p;
}

char* crash_hex(char* p, char* end, uint64_t v) {
    static const char digits[] = "0123456789abcdef";
    if (p + 18 >= end) return p;
    *p++ = '0';
    *p++ = 'x';
    for (int i = 15; i >= 0; i--) *p++ = digits[(v >> (i * 4)) & 15];
    return p;
}

char* crash_dec(char* p, char* end, uint64_t v) {
    char tmp[24];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v && n < (int)sizeof tmp);
    if (p + n + 1 >= end) return p;
    while (n) *p++ = tmp[--n];
    return p;
}

char* crash_sint(char* p, char* end, int64_t v) {
    if (v < 0) {
        if (p + 1 >= end) return p;
        *p++ = '-';
        return crash_dec(p, end, (uint64_t)(-(v + 1)) + 1);
    }
    return crash_dec(p, end, (uint64_t)v);
}

void write_log(const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        const ssize_t n = ::write(2, data + off, len - off);
        if (n <= 0) break;
        off += (size_t)n;
    }
}

// Stall watchdog: if the renderer handles no event for 8 s (a hang rather than
// a CPU fault), write one line with the progress counters and renderer phase
// so the log does not just stop. Runs on its own libnx pthread and only reads
// the relaxed atomic progress counters.
void watchdog_main() {
    uint64_t last_ev = fepor_nx::g_render_events.load(std::memory_order_relaxed);
    uint64_t last_pr = fepor_nx::g_render_presents.load(std::memory_order_relaxed);
    uint64_t last_ns = fepor::rt::now_ns();
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        const uint64_t ev = fepor_nx::g_render_events.load(std::memory_order_relaxed);
        const uint64_t pr = fepor_nx::g_render_presents.load(std::memory_order_relaxed);
        const uint64_t t = fepor::rt::now_ns();
        if (ev != last_ev || pr != last_pr) {
            last_ev = ev;
            last_pr = pr;
            last_ns = t;
            continue;
        }
        if (t - last_ns >= 8000000000ull) {
            fepor::rt::log_printf(
                "watchdog: no progress for %.1f s: events %llu presents %llu last_kind %d phase %d stages %u "
                "shader %u\n",
                (double)(t - last_ns) / 1e9, (unsigned long long)ev, (unsigned long long)pr,
                fepor_nx::g_render_last_kind.load(std::memory_order_relaxed),
                fepor_nx::g_render_phase.load(std::memory_order_relaxed),
                (unsigned)fepor_nx::g_render_last_stages.load(std::memory_order_relaxed),
                (unsigned)fepor_nx::g_render_last_shader.load(std::memory_order_relaxed));
            last_ns = t;
        }
    }
}

void terminate_report() {
    char buf[768];
    char* p = buf;
    char* end = buf + sizeof(buf) - 2;
    p = crash_str(p, end, "crash: std::terminate (uncaught C++ exception)\n");
    try {
        throw;
    } catch (const std::exception& e) {
        p = crash_str(p, end, "crash: what: ");
        p = crash_str(p, end, e.what());
        p = crash_str(p, end, "\n");
    } catch (...) {
        p = crash_str(p, end, "crash: unknown exception type\n");
    }
    p = crash_str(p, end, "=== end crash ===\n");
    *p = 0;
    write_log(buf, (size_t)(p - buf));
    svcExitProcess();
}

}  // namespace

extern "C" void __libnx_exception_handler(ThreadExceptionDump* ctx) {
    char buf[4096];
    char* p = buf;
    char* end = buf + sizeof(buf) - 64;
    const uint64_t handler = (uint64_t)(uintptr_t)&__libnx_exception_handler;
    p = crash_str(p, end, "=== CRASH ===\n");
    p = crash_str(p, end, "crash: desc ");
    p = crash_hex(p, end, ctx->error_desc);
    p = crash_str(p, end, " esr ");
    p = crash_hex(p, end, ctx->esr);
    p = crash_str(p, end, " far ");
    p = crash_hex(p, end, ctx->far.x);
    p = crash_str(p, end, " pstate ");
    p = crash_hex(p, end, ctx->pstate);
    p = crash_str(p, end, " afsr ");
    p = crash_hex(p, end, ctx->afsr0);
    p = crash_str(p, end, "/");
    p = crash_hex(p, end, ctx->afsr1);
    p = crash_str(p, end, "\ncrash: pc ");
    p = crash_hex(p, end, ctx->pc.x);
    p = crash_str(p, end, " lr ");
    p = crash_hex(p, end, ctx->lr.x);
    p = crash_str(p, end, " sp ");
    p = crash_hex(p, end, ctx->sp.x);
    p = crash_str(p, end, " fp ");
    p = crash_hex(p, end, ctx->fp.x);
    p = crash_str(p, end, "\ncrash: handler ");
    p = crash_hex(p, end, handler);
    p = crash_str(p, end, " pc_rel ");
    p = crash_hex(p, end, ctx->pc.x - handler);
    p = crash_str(p, end, " lr_rel ");
    p = crash_hex(p, end, ctx->lr.x - handler);
    p = crash_str(p, end, "\n");
    for (int i = 0; i < 29; i++) {
        p = crash_str(p, end, (i % 2 == 0) ? "crash: x" : " ");
        if (i < 10) p = crash_str(p, end, "0");
        p = crash_dec(p, end, (uint64_t)i);
        p = crash_str(p, end, " ");
        p = crash_hex(p, end, ctx->cpu_gprs[i].x);
        if (i % 2 == 1 || i == 28) p = crash_str(p, end, "\n");
    }
    p = crash_str(p, end, "crash: game_frames ");
    p = crash_dec(p, end, fepor::rt::g_stats.game_frames);
    p = crash_str(p, end, " retraces ");
    p = crash_dec(p, end, fepor::rt::g_stats.retraces);
    p = crash_str(p, end, " switches ");
    p = crash_dec(p, end, fepor::rt::sched_switches());
    p = crash_str(p, end, "\ncrash: render events ");
    p = crash_dec(p, end, fepor_nx::g_render_events.load(std::memory_order_relaxed));
    p = crash_str(p, end, " presents ");
    p = crash_dec(p, end, fepor_nx::g_render_presents.load(std::memory_order_relaxed));
    p = crash_str(p, end, " last_kind ");
    p = crash_sint(p, end, (int64_t)fepor_nx::g_render_last_kind.load(std::memory_order_relaxed));
    p = crash_str(p, end, " phase ");
    p = crash_dec(p, end, (uint64_t)fepor_nx::g_render_phase.load(std::memory_order_relaxed));
    p = crash_str(p, end, " stages ");
    p = crash_dec(p, end, fepor_nx::g_render_last_stages.load(std::memory_order_relaxed));
    p = crash_str(p, end, " shader ");
    p = crash_dec(p, end, fepor_nx::g_render_last_shader.load(std::memory_order_relaxed));
    p = crash_str(p, end, "\n=== end crash ===\n");
    *p = 0;
    write_log(buf, (size_t)(p - buf));
    svcExitProcess();
}

namespace {

using fepor::rt::Disc;
using fepor::rt::FrameQueue;
using fepor::rt::MemCard;
using fepor::rt::Machine;

constexpr const char* kAppDir = "sdmc:/switch/FEPoR-Switch";
constexpr const char* kLogsDir = "sdmc:/switch/FEPoR-Switch/logs";
constexpr const char* kSavesDir = "sdmc:/switch/FEPoR-Switch/saves";
constexpr const char* kShadersDir = "sdmc:/switch/FEPoR-Switch/shaders";
constexpr const char* kLogFile = "sdmc:/switch/FEPoR-Switch/logs/game.log";
constexpr const char* kIsoFile = "sdmc:/switch/FEPoR-Switch/game.iso";
constexpr const char* kCardFile = "sdmc:/switch/FEPoR-Switch/saves/MemoryCardA.USA.raw";
constexpr const char* kStamp = "fepor-nx-game " __DATE__ " " __TIME__;

void make_dir(const char* path) {
    if (mkdir(path, 0777) != 0 && errno != EEXIST) {
        fepor::rt::log_printf("setup: mkdir %s failed (errno %d)\n", path, errno);
    }
}

// Ask for the official high-GPU performance configuration of the current mode.
// Homebrew starts on the low handheld profile (GPU 307 MHz, memory 1331 MHz);
// 0x92220007 (handheld) and 0x00010001 (docked) are official profiles with the
// highest GPU clock (460.8 / 768 MHz) and 1600 MHz memory. The CPU clock stays
// at 1020 MHz in both. If the system rejects a config it keeps its current one.
void apply_perf_config(AppletType applet) {
    if (applet != AppletType_Application) {
        // libnx only initialises apm for title-takeover applications.
        fepor::rt::log_printf("boot: perf config skipped (not in title takeover)\n");
        return;
    }
    const bool docked = appletGetOperationMode() == AppletOperationMode_Console;
    const ApmPerformanceMode cur = docked ? ApmPerformanceMode_Boost : ApmPerformanceMode_Normal;
    const u32 cfg = docked ? 0x00010001u : 0x92220007u;
    const u32 fallback = docked ? 0x00010000u : 0x00020004u;
    Result rc = apmSetPerformanceConfiguration(cur, cfg);
    if (R_FAILED(rc)) rc = apmSetPerformanceConfiguration(cur, fallback);
    // Also store the config for the other mode so a dock/undock keeps it; it
    // can be refused harmlessly when that config is not allowed in this mode.
    apmSetPerformanceConfiguration(docked ? ApmPerformanceMode_Normal : ApmPerformanceMode_Boost,
                                   docked ? 0x92220007u : 0x00010001u);
    fepor::rt::log_printf("boot: perf config mode %d -> %08x (%s)\n", (int)cur, (unsigned)rc,
                          R_SUCCEEDED(rc) ? "accepted" : "not accepted, system default kept");
}

void console_message(const char* line1, const char* line2) {
    consoleInit(nullptr);
    std::printf("FEPoR-Switch\n\n%s\n%s\n\nPress A to close.\n", line1, line2);
    consoleUpdate(nullptr);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    ::PadState pad;
    padInitializeDefault(&pad);
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_A) break;
        svcSleepThread(50'000'000ULL);
    }
    consoleExit(nullptr);
}

struct GuestArg {
    uint32_t entry = 0;
};

void* guest_thread(void* arg) {
    const uint32_t entry = ((GuestArg*)arg)->entry;
    fepor::rt::log_printf("guest: thread entered (entry %08x)\n", entry);
    try {
        fepor::HostFn start = fepor::rt::abi_find_function(entry);
        if (!start) {
            fepor::rt::log_printf("guest: entry point %08x has no generated function\n", entry);
            return nullptr;
        }
        auto ctx = std::make_unique<fepor::Context>();
        *ctx = {};
        ctx->ram = fepor::rt::machine().ram_ptr();
        ctx->spr[287] = 0x00083214u;  // Gekko PVR
        fepor::Context* raw = ctx.get();
        fepor::rt::log_printf("guest: scheduler init\n");
        fepor::rt::sched_init(raw);
        fepor::rt::log_printf("guest: running entry %08x\n", entry);
        fepor::rt::hle_run(start, raw);
        if (fepor::rt::sched_unwinding()) {
            fepor::rt::log_printf("guest: boot thread unwound; serving the other guest threads\n");
            fepor::rt::sched_serve_boot();
        }
        fepor::rt::log_printf("guest: the entry point %08x returned\n", entry);
    } catch (const std::exception& e) {
        fepor::rt::log_printf("guest: C++ exception: %s\n", e.what());
    } catch (...) {
        fepor::rt::log_printf("guest: unknown C++ exception\n");
    }
    return nullptr;
}

uint32_t g_entry = 0;
bool g_guest_started = false;
fepor_nx::AudioOut* g_audio = nullptr;

void audio_tick() {
    if (g_audio) g_audio->pump();
}

bool start_guest(uint32_t entry) {
    static GuestArg arg;
    arg.entry = entry;
    // The guest nests host frames deeply: give the boot thread a large stack.
    // Fall back to smaller stacks if the heap refuses the big one.
    const size_t sizes[] = {256u << 20, 64u << 20, 16u << 20};
    for (size_t sz : sizes) {
        fepor::rt::log_printf("guest: creating boot thread (%u MiB stack)...\n", (unsigned)(sz >> 20));
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, sz);
        pthread_t th;
        const int rc = pthread_create(&th, &attr, guest_thread, &arg);
        pthread_attr_destroy(&attr);
        if (rc == 0) {
            pthread_detach(th);
            fepor::rt::log_printf("guest: boot thread started (%u MiB stack)\n", (unsigned)(sz >> 20));
            return true;
        }
        fepor::rt::log_printf("guest: pthread_create with %u MiB stack failed (rc %d)\n", (unsigned)(sz >> 20), rc);
    }
    return false;
}

}  // namespace

int main(int, char**) {
    (void)fsdevMountSdmc();
    make_dir("sdmc:/switch");
    make_dir(kAppDir);
    make_dir(kLogsDir);
    make_dir(kSavesDir);
    make_dir(kShadersDir);
    fepor_nx::menu_load();

    // All runtime and renderer messages go to the log file through the
    // thread-safe raw-write logger (fepor::rt::log_printf), file descriptor 2.
    {
        const int logfd = ::open(kLogFile, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (logfd >= 0) {
            ::dup2(logfd, 2);
            if (logfd != 2) ::close(logfd);
        }
    }
    std::set_terminate(terminate_report);
    std::thread(watchdog_main).detach();
    fepor::rt::log_printf("boot: %s\n", kStamp);
    const AppletType applet = appletGetAppletType();
    fepor::rt::log_printf("boot: applet type %d, operation mode %d\n", (int)applet,
                 (int)appletGetOperationMode());
    if (applet != AppletType_Application) {
        fepor::rt::log_printf("boot: warning: not in title takeover (applet mode has less memory)\n");
    }
    apply_perf_config(applet);

    Machine& m = fepor::rt::machine();
    Disc disc;
    std::string err;
    if (!disc.open(kIsoFile, &err)) {
        fepor::rt::log_printf("boot: %s\n", err.c_str());
        console_message("Cannot open sdmc:/switch/FEPoR-Switch/game.iso", "Put the GameCube USA disc image there.");
        return 1;
    }
    fepor::rt::log_printf("boot: disc %s, %llu bytes (%s)\n", disc.game_id().c_str(),
                 (unsigned long long)disc.size(), kIsoFile);
    if (disc.game_id() != std::string("GFEE01")) {
        fepor::rt::log_printf("boot: warning: disc id %s is not GFEE01 (Fire Emblem: Path of Radiance USA)\n",
                     disc.game_id().c_str());
    }

    {
        MemCard mc;
        if (mc.open(kCardFile, 16, &err)) {
            m.hw.insert_card(0, std::move(mc));
            fepor::rt::log_printf("boot: memory card in slot A: %s\n", kCardFile);
        } else {
            fepor::rt::log_printf("boot: no memory card (%s): %s\n", kCardFile, err.c_str());
        }
    }

    auto queue = std::make_shared<FrameQueue>();
    m.hw.set_sink(fepor::rt::make_frame_sink(queue));
    fepor_nx::AudioOut audio;
    g_audio = &audio;
    m.hw.set_audio_sink(&audio);

    uint32_t entry = 0;
    if (!fepor::rt::boot_machine(m, disc, &entry, &err)) {
        fepor::rt::log_printf("boot: %s\n", err.c_str());
        console_message("The disc image could not be booted.", "See logs/game.log on the SD card.");
        return 1;
    }
    fepor::rt::log_printf("boot: entry %08x, %zu generated functions\n", entry, (size_t)fepor_dispatch_count);

    g_entry = entry;
    fepor::rt::log_printf("boot: starting renderer (guest starts after the renderer is ready)\n");
    bool ok = false;
    try {
        ok = fepor_nx::run_renderer(queue, [] {
            if (!start_guest(g_entry)) {
                fepor::rt::log_printf("guest: cannot start the boot thread\n");
                return;
            }
            g_guest_started = true;
        }, audio_tick);
    } catch (const std::exception& e) {
        fepor::rt::log_printf("render: C++ exception: %s\n", e.what());
    } catch (...) {
        fepor::rt::log_printf("render: unknown C++ exception\n");
    }
    if (!ok) {
        fepor::rt::log_printf("render: renderer stopped with an error\n");
        console_message("The renderer stopped with an error.", "See logs/game.log on the SD card.");
    } else if (!g_guest_started) {
        console_message("Cannot start the guest thread.", "See logs/game.log on the SD card.");
    }
    queue->stop();
    audio.shutdown();
    g_audio = nullptr;
    const fepor::rt::GxStats gx = m.hw.gx_stats();
    std::fprintf(stderr,
                 "exit: %s after %.1f s: retraces=%llu game_frames=%llu switches=%llu draws=%llu copies=%llu "
                 "unknown=%llu\n",
                 ok ? "user exit" : "renderer failure", (double)fepor::rt::now_ns() / 1e9,
                 (unsigned long long)fepor::rt::g_stats.retraces,
                 (unsigned long long)fepor::rt::g_stats.game_frames,
                 (unsigned long long)fepor::rt::g_stats.switches, (unsigned long long)gx.draws,
                 (unsigned long long)gx.copies, (unsigned long long)gx.unknown);
    // The guest threads are still alive and detached: skip atexit/static
    // destructors and stdio teardown that they could race against.
    std::_Exit(ok ? 0 : 1);
}
