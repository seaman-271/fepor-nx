// SPDX-License-Identifier: GPL-2.0-or-later
// FEPoR-Switch bring-up shell: SD folder layout, buffered logs, applet checks
// and a deko3d swapchain with an orientation test pattern. It does not run the
// game yet; see docs/PORT_PLAN.md for the phases.
//
// Launch with title takeover (hold R on a game in the home menu). The expected
// test pattern is four quadrants: top-left red, top-right green, bottom-left
// blue, bottom-right white. PLUS exits; the log is in
// sdmc:/switch/FEPoR-Switch/logs/fepor.log and boot.txt proves main() ran.

#include <switch.h>
#include <deko3d.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>

#include "log.h"

namespace {

using fepor_nx::log;

constexpr const char* kAppDir   = "sdmc:/switch/FEPoR-Switch";
constexpr const char* kLogsDir  = "sdmc:/switch/FEPoR-Switch/logs";
constexpr const char* kBootFile = "sdmc:/switch/FEPoR-Switch/boot.txt";
constexpr const char* kLogFile  = "sdmc:/switch/FEPoR-Switch/logs/fepor.log";
constexpr const char* kStamp    = "fepor-nx " __DATE__ " " __TIME__;

constexpr unsigned kImageCount = 3;
constexpr u64 kFramePeriodNs = 16'666'667ULL;    // ~60 Hz
constexpr u64 kFpsWindowNs = 2'000'000'000ULL;   // log fps every 2 s

void make_dir(const char* path) {
    if (mkdir(path, 0777) != 0 && errno != EEXIST) {
        log.line("mkdir %s failed (errno %d)", path, errno);
    }
}

void write_boot_stamp() {
    FILE* f = std::fopen(kBootFile, "wb");
    if (!f) return;
    std::fprintf(f, "%s\n", kStamp);
    std::fclose(f);
}

// deko3d bring-up: device, graphics queue, command buffer, a three-image
// swapchain and one static test-pattern command list.
struct Gfx {
    DkDevice device = nullptr;
    DkQueue queue = nullptr;
    DkSwapchain swapchain = nullptr;
    DkCmdBuf cmdbuf = nullptr;
    DkMemBlock cmdmem = nullptr;
    DkMemBlock imgmem = nullptr;
    DkImage images[kImageCount]{};
    DkCmdList bind_lists[kImageCount]{};
    DkCmdList pattern_list = 0;
    u32 width = 0;
    u32 height = 0;

    bool ready() const { return swapchain != nullptr && pattern_list != 0; }

    bool create() {
        DkDeviceMaker dm;
        dkDeviceMakerDefaults(&dm);
        dm.flags = DkDeviceFlags_DepthZeroToOne | DkDeviceFlags_OriginUpperLeft;
        device = dkDeviceCreate(&dm);
        if (!device) {
            log.line("deko3d: dkDeviceCreate failed");
            return false;
        }

        DkQueueMaker qm;
        dkQueueMakerDefaults(&qm, device);
        qm.flags = DkQueueFlags_Graphics;
        queue = dkQueueCreate(&qm);
        if (!queue) {
            log.line("deko3d: dkQueueCreate failed");
            return false;
        }

        constexpr u32 kCmdMemSize = 64 * 1024;
        DkMemBlockMaker cm;
        dkMemBlockMakerDefaults(&cm, device, kCmdMemSize);
        cm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
        cmdmem = dkMemBlockCreate(&cm);
        if (!cmdmem) {
            log.line("deko3d: command memory allocation failed");
            return false;
        }

        DkCmdBufMaker bm;
        dkCmdBufMakerDefaults(&bm, device);
        cmdbuf = dkCmdBufCreate(&bm);
        if (!cmdbuf) {
            log.line("deko3d: dkCmdBufCreate failed");
            return false;
        }
        dkCmdBufAddMemory(cmdbuf, cmdmem, 0, kCmdMemSize);

        return create_swapchain();
    }

    bool create_swapchain() {
        NWindow* const nw = nwindowGetDefault();
        const AppletOperationMode mode = appletGetOperationMode();
        width = mode == AppletOperationMode_Console ? 1920 : 1280;
        height = mode == AppletOperationMode_Console ? 1080 : 720;
        // Set the window size first; this is refused while buffers are registered,
        // so a dock change destroys the swapchain before calling this.
        if (R_FAILED(nwindowSetDimensions(nw, width, height))) {
            log.line("nwindowSetDimensions(%ux%u) failed", (unsigned)width, (unsigned)height);
        }
        u32 ww = 0;
        u32 wh = 0;
        if (R_SUCCEEDED(nwindowGetDimensions(nw, &ww, &wh)) && ww && wh) {
            width = ww;
            height = wh;
        }

        DkImageLayoutMaker lm;
        dkImageLayoutMakerDefaults(&lm, device);
        lm.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_HwCompression;
        lm.format = DkImageFormat_RGBA8_Unorm;
        lm.dimensions[0] = width;
        lm.dimensions[1] = height;
        lm.dimensions[2] = 1;
        DkImageLayout layout;
        dkImageLayoutInitialize(&layout, &lm);
        const u32 size = (u32)dkImageLayoutGetSize(&layout);
        const u32 align = dkImageLayoutGetAlignment(&layout);
        const u32 stride = (size + align - 1) & ~(align - 1);

        DkMemBlockMaker im;
        dkMemBlockMakerDefaults(&im, device, stride * kImageCount);
        im.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
        imgmem = dkMemBlockCreate(&im);
        if (!imgmem) {
            log.line("deko3d: image memory allocation failed");
            return false;
        }

        DkImage const* ptrs[kImageCount];
        for (unsigned i = 0; i < kImageCount; i++) {
            dkImageInitialize(&images[i], &layout, imgmem, i * stride);
            ptrs[i] = &images[i];
        }

        DkSwapchainMaker sm;
        dkSwapchainMakerDefaults(&sm, device, nw, ptrs, kImageCount);
        swapchain = dkSwapchainCreate(&sm);
        if (!swapchain) {
            log.line("deko3d: dkSwapchainCreate failed");
            return false;
        }

        // One command list per framebuffer that binds it as render target.
        for (unsigned i = 0; i < kImageCount; i++) {
            DkImageView view;
            dkImageViewDefaults(&view, &images[i]);
            dkCmdBufBindRenderTarget(cmdbuf, &view, nullptr);
            bind_lists[i] = dkCmdBufFinishList(cmdbuf);
        }

        // Shared orientation test pattern (clears respect the scissor).
        DkScissor full{0, 0, width, height};
        dkCmdBufSetScissors(cmdbuf, 0, &full, 1);
        dkCmdBufClearColorFloat(cmdbuf, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);
        const u32 halfw = width / 2;
        const u32 halfh = height / 2;
        auto quad = [&](u32 x, u32 y, u32 w, u32 h, float r, float g, float b) {
            DkScissor s{x, y, w, h};
            dkCmdBufSetScissors(cmdbuf, 0, &s, 1);
            dkCmdBufClearColorFloat(cmdbuf, 0, DkColorMask_RGBA, r, g, b, 1.0f);
        };
        quad(0, 0, halfw, halfh, 1.0f, 0.0f, 0.0f);                            // top-left red
        quad(halfw, 0, width - halfw, halfh, 0.0f, 1.0f, 0.0f);                // top-right green
        quad(0, halfh, halfw, height - halfh, 0.0f, 0.0f, 1.0f);               // bottom-left blue
        quad(halfw, halfh, width - halfw, height - halfh, 1.0f, 1.0f, 1.0f);   // bottom-right white
        pattern_list = dkCmdBufFinishList(cmdbuf);

        if (dkQueueIsInErrorState(queue)) {
            log.line("deko3d: queue is in error state after setup");
            return false;
        }
        log.line("deko3d: ready, swapchain %ux%u, %u images", (unsigned)width, (unsigned)height, kImageCount);
        return true;
    }

    // Wait idle, drop the command lists and free everything the swapchain owns.
    void destroy_swapchain() {
        if (queue) dkQueueWaitIdle(queue);
        if (cmdbuf) dkCmdBufClear(cmdbuf);
        if (swapchain) {
            dkSwapchainDestroy(swapchain);
            swapchain = nullptr;
        }
        if (imgmem) {
            dkMemBlockDestroy(imgmem);
            imgmem = nullptr;
        }
        pattern_list = 0;
        for (auto& list : bind_lists) list = 0;
    }

    bool resize() {
        if (!device || !cmdbuf) return false;
        destroy_swapchain();
        return create_swapchain();
    }

    bool frame() {
        if (!ready() || dkQueueIsInErrorState(queue)) return false;
        const int slot = dkQueueAcquireImage(queue, swapchain);
        if (slot < 0) {
            log.line("deko3d: acquire failed (%d)", slot);
            return false;
        }
        if (dkQueueIsInErrorState(queue)) {
            log.line("deko3d: queue error after acquire");
            return false;
        }
        dkQueueSubmitCommands(queue, bind_lists[slot]);
        dkQueueSubmitCommands(queue, pattern_list);
        if (dkQueueIsInErrorState(queue)) {
            log.line("deko3d: queue error after submit");
            return false;
        }
        dkQueuePresentImage(queue, swapchain, slot);
        if (dkQueueIsInErrorState(queue)) {
            log.line("deko3d: queue error after present");
            return false;
        }
        return true;
    }

    // Free every GPU resource (a leaked heap or queue breaks the return to
    // hbmenu: "unexpected error" with no crash report).
    void destroy() {
        destroy_swapchain();
        if (cmdbuf) {
            dkCmdBufDestroy(cmdbuf);
            cmdbuf = nullptr;
        }
        if (cmdmem) {
            dkMemBlockDestroy(cmdmem);
            cmdmem = nullptr;
        }
        if (queue) {
            dkQueueDestroy(queue);
            queue = nullptr;
        }
        if (device) {
            dkDeviceDestroy(device);
            device = nullptr;
        }
    }
};

}  // namespace

#ifdef FEPOR_AOT_PROBE
extern "C" int fepor_aot_probe();
#endif

int main(int, char**) {
    fepor_nx::set_boot_tick(armGetSystemTick());
    (void)fsdevMountSdmc();  // normally already mounted by libnx at launch

    make_dir("sdmc:/switch");
    make_dir(kAppDir);
    make_dir(kLogsDir);
    make_dir("sdmc:/switch/FEPoR-Switch/config");
    make_dir("sdmc:/switch/FEPoR-Switch/saves");
    write_boot_stamp();

    log.open(kLogFile);
    log.line("boot: %s", kStamp);
    const AppletType applet = appletGetAppletType();
    log.line("applet type %d, operation mode %d", (int)applet, (int)appletGetOperationMode());
    if (applet != AppletType_Application) {
        log.line("warning: not in title takeover (applet mode has less memory; hold R on a game)");
    }

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

#ifdef FEPOR_AOT_PROBE
    const int probe = fepor_aot_probe();
    log.line("aot probe: %s (code %d)", probe == 0 ? "ok" : "FAILED", probe);
#endif

    Gfx gfx;
    if (!gfx.create()) {
        log.line("gfx: bring-up failed, exiting");
        gfx.destroy();
        // Show the failure on screen. All deko3d resources are freed first, so
        // the libnx console can use the window for this message.
        consoleInit(nullptr);
        std::printf("FEPoR-Switch: deko3d bring-up failed.\n");
        std::printf("See sdmc:/switch/FEPoR-Switch/logs/fepor.log\n\n");
        std::printf("Press + to exit.\n");
        consoleUpdate(nullptr);
        while (appletMainLoop()) {
            padUpdate(&pad);
            if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
            svcSleepThread(50'000'000ULL);
        }
        consoleExit(nullptr);
    } else {
        u64 frames = 0;
        u32 fps_frames = 0;
        u64 fps_tick = armGetSystemTick();
        AppletOperationMode mode = appletGetOperationMode();

        while (appletMainLoop()) {
            padUpdate(&pad);
            if (padGetButtonsDown(&pad) & HidNpadButton_Plus) {
                log.line("Plus pressed: exit");
                break;
            }

            const AppletOperationMode now = appletGetOperationMode();
            if (now != mode) {
                mode = now;
                log.line("operation mode -> %s", mode == AppletOperationMode_Console ? "docked" : "handheld");
                if (!gfx.resize()) {
                    log.line("gfx: swapchain recreate failed, exiting");
                    break;
                }
            }

            if (!gfx.frame()) {
                log.line("gfx: frame failed, exiting");
                break;
            }
            frames++;
            fps_frames++;

            const u64 elapsed = armTicksToNs(armGetSystemTick() - fps_tick);
            if (elapsed >= kFpsWindowNs) {
                log.line("fps %.1f over %u frames (total %llu)", fps_frames * 1e9 / (double)elapsed,
                         (unsigned)fps_frames, (unsigned long long)frames);
                fps_tick = armGetSystemTick();
                fps_frames = 0;
            }
            svcSleepThread(kFramePeriodNs);
        }

        gfx.destroy();
        log.line("exit: %llu frames, resources freed", (unsigned long long)frames);
    }

    log.close();
    return 0;
}
