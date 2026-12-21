// SPDX-License-Identifier: GPL-2.0-or-later
// Switch deko3d renderer for FEPoR-Switch. The renderer runs on the main
// thread (core 0): it owns every deko3d object, drains the GX event queue,
// records one command list per frame into an RGBA8 EFB with a Z24S8 depth
// buffer (640x528 guest pixels, scaled 1x/2x/3x with the menu resolution
// setting), and presents XFB copies to the swapchain fitted with their aspect
// ratio. Input goes to the runtime's Serial Interface through Hw::set_pad().
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>

namespace fepor::rt {
class FrameQueue;
}

namespace fepor_nx {

// Progress counters for the crash report and watchdog in runtime_main.cpp.
// Relaxed atomics: lock-free loads from the exception handler and watchdog.
// phase: 0 none, 1 waiting for the frame fence, 2 acquiring a swapchain
// image, 3 presenting, 5 waiting for all fences in reset_textures().
extern std::atomic<uint64_t> g_render_events;
extern std::atomic<uint64_t> g_render_presents;
extern std::atomic<int> g_render_last_kind;
extern std::atomic<uint32_t> g_render_last_stages;
extern std::atomic<uint32_t> g_render_last_shader;
extern std::atomic<int> g_render_phase;

// Run the renderer and input loop until the applet ends. MINUS opens the
// settings menu overlay. Frees all deko3d resources before returning. `queue` stays alive (the
// frame sink keeps a shared_ptr and drops events after stop()). `on_tick` is
// called on every loop pass (the audio output feeds the sound card there).
bool run_renderer(std::shared_ptr<fepor::rt::FrameQueue> queue, void (*on_ready)() = nullptr,
                  void (*on_tick)() = nullptr);

}  // namespace fepor_nx
