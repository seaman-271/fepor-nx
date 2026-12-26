// SPDX-License-Identifier: GPL-2.0-or-later
// FEPoR-Switch game front end (phase P3): boots the disc image from the SD
// card, runs the recompiled game on guest threads and presents its frames with
// the deko3d renderer on the main thread.
//
// SD card layout (sdmc:/switch/fepor-nx/):
//   *.iso or *.rvz                   GameCube USA disc image (GFEE01), any name
//   japan.dat                        optional: Maniac and Japanese voices, made by the installer
//   textures/                        optional: custom textures, see render/texture_pack.h
//   saves/card1/*.gci                memory card 1, one file per save (as in Dolphin's GCI folder); up to card6
//   logs/game.log                    run log (overwritten each run)
// Controls: A = A, B = B, X = X, Y = Y, Plus = START, ZL = L, ZR = R, R = Z,
// left stick = main stick, right stick = C stick, D-pad. Hold MINUS for a second:
// settings menu. L + R + Plus: soft reset.
// Launch with title takeover (hold R on a game in the home menu).
#include <switch.h>
#include <switch/services/apm.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include <dirent.h>
#include <fcntl.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <pthread.h>

#include "fepor/dispatch.h"
#include "fepor/rt.h"
#include "audio_out.h"
#include "forecast_panel.h"
#include "side_border.h"
#include "frame_queue.h"
#include "menu.h"
#include "render_dk.h"
#include "save_cards.h"
#include "texture_pack.h"

// ---- Crash diagnostics ----
// libnx calls this weak hook from its crt0 exception entry with a register
// dump when a user-mode CPU exception (data abort, illegal instruction, bad
// SVC, ...) kills the process. Without it the app dies with no log line, so
// write one compact report to the game log (fd 2) before exiting. The handler
// runs on its own stack and uses only stack buffers and raw write().
// libnx's init.o has weak fallbacks (1 KiB stack): define all three in a
// linkage block so they are real definitions that override the weak ones.
extern "C" {
extern u32 __nx_applet_exit_mode;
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
        svcSleepThread(2'000'000'000LL);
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

void* watchdog_entry(void*) {
    watchdog_main();
    return nullptr;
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
    fepor::rt::log_crash_dump();  // lines the log thread has not written yet
    write_log(buf, (size_t)(p - buf));
    svcSleepThread(1'000'000'000LL);  // the card writer is still running: let a save finish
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
    // Kernel view of the faulting page and of the guest RAM buffer (only
    // runs after a crash): which memory regions cover it, their type and
    // permissions. A hole or a locked range inside guest RAM shows here.
    {
        const uint64_t ram0 = (uint64_t)(uintptr_t)fepor::rt::machine().ram.data();
        const uint64_t ram1 = ram0 + fepor::rt::machine().ram.size();
        p = crash_str(p, end, "\ncrash: guest ram ");
        p = crash_hex(p, end, ram0);
        p = crash_str(p, end, "..");
        p = crash_hex(p, end, ram1);
        if (ctx->far.x >= ram0 && ctx->far.x < ram1) {
            p = crash_str(p, end, " far offset ");
            p = crash_hex(p, end, ctx->far.x - ram0);
        }
        auto region = [&](uint64_t at) {
            MemoryInfo mi{};
            u32 pi = 0;
            if (R_FAILED(svcQueryMemory(&mi, &pi, at))) return (uint64_t)0;
            p = crash_str(p, end, "\ncrash: mem ");
            p = crash_hex(p, end, mi.addr);
            p = crash_str(p, end, " size ");
            p = crash_hex(p, end, mi.size);
            p = crash_str(p, end, " type ");
            p = crash_hex(p, end, mi.type);
            p = crash_str(p, end, " attr ");
            p = crash_hex(p, end, mi.attr);
            p = crash_str(p, end, " perm ");
            p = crash_hex(p, end, mi.perm);
            return mi.addr + mi.size;
        };
        region(ctx->far.x);
        uint64_t at = ram0;
        for (int i = 0; i < 12 && at < ram1; i++) {
            const uint64_t next = region(at);
            if (next <= at) break;
            at = next;
        }
    }
    p = crash_str(p, end, "\n=== end crash ===\n");
    *p = 0;
    fepor::rt::log_crash_dump();  // lines the log thread has not written yet
    write_log(buf, (size_t)(p - buf));
    svcSleepThread(1'000'000'000LL);  // the card writer is still running: let a save finish
    svcExitProcess();
}

namespace {

using fepor::rt::Disc;
using fepor::rt::FrameQueue;
using fepor::rt::Machine;
using fepor::rt::MemCard;

constexpr const char* kAppDir = "sdmc:/switch/fepor-nx";
constexpr const char* kLogsDir = "sdmc:/switch/fepor-nx/logs";
constexpr const char* kSavesDir = "sdmc:/switch/fepor-nx/saves";
constexpr const char* kLogFile = "sdmc:/switch/fepor-nx/logs/game.log";
constexpr const char* kTexturesDir = "sdmc:/switch/fepor-nx/textures";
constexpr const char* kJapanFile = "sdmc:/switch/fepor-nx/japan.dat";
constexpr const char* kStamp = "fepor-nx-game " __DATE__ " " __TIME__;

void make_dir(const char* path) {
    if (mkdir(path, 0777) != 0 && errno != EEXIST) {
        fepor::rt::log_printf("setup: mkdir %s failed (errno %d)\n", path, errno);
    }
}

Disc g_disc;

// Open the game's disc image, whatever its file is called. Others, such as the
// Japanese disc or another game, may lie beside it. Returns its path, or
// nothing and what was wrong with the files.
std::string open_disc_image(std::string* problems) {
    std::vector<std::string> names;
    if (DIR* dir = ::opendir(kAppDir)) {
        while (const dirent* entry = ::readdir(dir)) {
            const std::string name = entry->d_name;
            if (name.size() < 5 || name[0] == '.') continue;  // "._x.iso" is a Mac's note about x.iso
            const char* end = name.c_str() + name.size() - 4;
            if (::strcasecmp(end, ".iso") == 0 || ::strcasecmp(end, ".rvz") == 0) names.push_back(name);
        }
        ::closedir(dir);
    }
    std::sort(names.begin(), names.end());
    problems->clear();
    for (const std::string& name : names) {
        const std::string path = std::string(kAppDir) + "/" + name;
        std::string err;
        if (g_disc.open(path, &err)) {
            if (g_disc.game_id() == "GFEE01") return path;
            err = "is disc " + g_disc.game_id() + ", not GFEE01";
        }
        fepor::rt::log_printf("boot: %s: %s\n", path.c_str(), err.c_str());
        *problems += name + ": " + err + "\n";
    }
    if (names.empty()) *problems = "Put your GameCube disc image there.";
    return {};
}

void console_message(const char* line1, const char* line2) {
    fepor::rt::log_flush();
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


// Put the card chosen in the menu into slot A.
void insert_card() {
    fepor_nx::SaveCards& cards = fepor_nx::save_cards();
    const int card = cards.wanted.load();
    const std::string folder = fepor_nx::SaveCards::folder(card);
    MemCard mc;
    std::string err;
    if (mc.open_folder(folder, "GFEE", &err)) {
        fepor::rt::machine().hw.insert_card(0, std::move(mc));
        cards.mounted = card;
        cards.shown = card;
        fepor::rt::log_printf("boot: memory card in slot A: .gci files in %s\n", folder.c_str());
    } else {
        fepor::rt::log_printf("boot: no memory card: %s\n", err.c_str());
    }
}

// Soft reset: the settings that apply at boot are read again.
uint32_t reboot() {
    Machine& m = fepor::rt::machine();
    uint32_t entry = 0;
    std::string err;
    fepor::rt::g_wide_wanted = fepor_nx::menu_state().aspect.load() == 0;
    if (!fepor::rt::reboot_machine(m, g_disc, &entry, &err)) {
        fepor::rt::log_printf("boot: %s\n", err.c_str());
        return 0;
    }
    if (fepor_nx::menu_state().skiplogos.load()) fepor::rt::skip_logos(m);
    if (fepor_nx::save_cards().wanted.load() != fepor_nx::save_cards().mounted.load()) {
        fepor::rt::card_flush();
        insert_card();
    }
    return entry;
}

void* guest_thread(void* arg) {
    fepor::rt::pin_thread("guest", 0, -1);
    try {
        fepor::rt::guest_run(*static_cast<const uint32_t*>(arg), reboot);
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

// "Exit game": let the system end the whole process and show the HOME Menu. A
// normal exit would close the SD card first, under the guest and log threads,
// and then unload this program from the homebrew menu's process.
void exit_to_home() {
    __nx_applet_exit_mode = 1;
    const auto before = envGetExitFuncPtr();
    // Drop libnx's references; the last one installs its process-exit function.
    for (int i = 0; i < 8 && envGetExitFuncPtr() == before; i++) appletExit();
    const auto leave = envGetExitFuncPtr();
    if (leave != before && leave) leave(0);
}

bool start_guest() {
    // The guest nests host frames deeply: give the boot thread a large stack.
    // Fall back to smaller stacks if the heap refuses the big one.
    const size_t sizes[] = {256u << 20, 64u << 20, 16u << 20};
    for (size_t sz : sizes) {
        fepor::rt::log_printf("guest: creating boot thread (%u MiB stack)...\n", (unsigned)(sz >> 20));
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, sz);
        pthread_t th;
        const int rc = pthread_create(&th, &attr, guest_thread, &g_entry);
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
    fepor::rt::log_async_start();
    fepor::rt::log_printf("boot: %s (watchdog pthread fix)\n", kStamp);
    pthread_t watchdog;
    const int watchdog_rc = pthread_create(&watchdog, nullptr, watchdog_entry, nullptr);
    if (watchdog_rc == 0) {
        const int detach_rc = pthread_detach(watchdog);
        fepor::rt::log_printf("boot: watchdog started (detach rc %d)\n", detach_rc);
    } else {
        fepor::rt::log_printf("boot: watchdog unavailable (pthread rc %d); continuing\n", watchdog_rc);
    }
    const AppletType applet = appletGetAppletType();
    fepor::rt::log_printf("boot: applet type %d, operation mode %d\n", (int)applet, (int)appletGetOperationMode());
    if (applet != AppletType_Application) {
        fepor::rt::log_printf("boot: warning: not in title takeover (applet mode has less memory)\n");
    }
    if (applet == AppletType_Application && appletGetOperationMode() == AppletOperationMode_Handheld) {
        const Result rc = apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, 0x00020004u);
        fepor::rt::log_printf("boot: handheld 384 MHz GPU profile request rc=0x%08x\n", (unsigned)rc);
    } else {
        fepor::rt::log_printf("boot: system-managed clocks (no profile requests)\n");
    }

    fepor::rt::log_printf("boot: initializing machine\n");
    Machine& m = fepor::rt::machine();
    fepor::rt::log_printf("boot: machine initialized\n");
    std::string err;
    const std::string discFile = open_disc_image(&err);
    if (discFile.empty()) {
        console_message("No American disc image (.iso or .rvz) in sdmc:/switch/fepor-nx.", err.c_str());
        return 1;
    }
    fepor::rt::log_printf("boot: disc %s, %llu bytes (%s)\n", g_disc.game_id().c_str(),
                          (unsigned long long)g_disc.size(), discFile.c_str());

    if (::access(kJapanFile, F_OK) == 0 && !g_disc.add_japan(kJapanFile, &err)) {
        fepor::rt::log_printf("boot: %s: %s\n", kJapanFile, err.c_str());
        console_message((std::string("Cannot use ") + kJapanFile + ":").c_str(),
                        (err + ".\nMake it again with the installer, or delete it to play without it.").c_str());
        return 1;
    }

    fepor_nx::SaveCards::move_old_saves();
    insert_card();

    auto queue = std::make_shared<FrameQueue>();
    m.hw.set_sink(fepor::rt::make_frame_sink(queue));
    fepor_nx::AudioOut audio;
    g_audio = &audio;
    m.hw.set_audio_sink(&audio);

    uint32_t entry = 0;
    fepor::rt::g_wide_wanted = fepor_nx::menu_state().aspect.load() == 0;
    if (!fepor::rt::boot_machine(m, g_disc, &entry, &err)) {
        fepor::rt::log_printf("boot: %s\n", err.c_str());
        console_message("The disc image could not be booted.", "See logs/game.log on the SD card.");
        return 1;
    }
    fepor::rt::log_printf("boot: entry %08x, %zu generated functions\n", entry, (size_t)fepor_dispatch_count);

    if (fepor_nx::menu_state().skiplogos.load()) fepor::rt::skip_logos(m);
    if (!fepor_nx::forecast_load(g_disc)) fepor::rt::log_printf("boot: battle forecast artwork not found\n");
    if (!fepor_nx::border_load(g_disc)) fepor::rt::log_printf("boot: side border artwork not found\n");

    fepor_nx::texture_pack().open(kTexturesDir);
    if (fepor_nx::menu_state().custom.load() && fepor_nx::menu_state().precache.load()) fepor_nx::texture_pack().precache(true);

    g_entry = entry;
    fepor::rt::log_printf("boot: starting renderer (guest starts after the renderer is ready)\n");
    bool ok = false;
    try {
        ok = fepor_nx::run_renderer(
            queue,
            [] {
                if (!start_guest()) {
                    fepor::rt::log_printf("guest: cannot start the boot thread\n");
                    return;
                }
                g_guest_started = true;
                g_disc.start_copy();
            },
            audio_tick);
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
    g_disc.stop_copy();
    fepor_nx::texture_pack().stop();
    audio.shutdown();
    g_audio = nullptr;
    const fepor::rt::GxStats gx = m.hw.gx_stats();
    fepor::rt::log_printf(
        "exit: %s after %.1f s: retraces=%llu game_frames=%llu switches=%llu draws=%llu copies=%llu "
        "unknown=%llu\n",
        ok ? "user exit" : "renderer failure", (double)fepor::rt::now_ns() / 1e9,
        (unsigned long long)fepor::rt::g_stats.retraces, (unsigned long long)fepor::rt::g_stats.game_frames,
        (unsigned long long)fepor::rt::g_stats.switches, (unsigned long long)gx.draws, (unsigned long long)gx.copies,
        (unsigned long long)gx.unknown);
    // The guest threads are still alive and detached: skip atexit/static
    // destructors and stdio teardown that they could race against.
    fepor::rt::card_flush();
    fepor::rt::log_flush();
    if (fepor_nx::menu_state().quit.load()) exit_to_home();
    std::_Exit(ok ? 0 : 1);
}
