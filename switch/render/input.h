// SPDX-License-Identifier: GPL-2.0-or-later
// Switch HID input -> GameCube controller state for the emulated SI port 1.
#pragma once

#include <memory>

namespace fepor_nx {

// Owns the libnx PadState on a dedicated thread. The thread samples the
// controller at 500 Hz, maps buttons/sticks to the GameCube PadState and sends
// every change to the runtime. Button changes must hold for 8 ms before they
// are sent (a Switch press can bounce through a short release, which the 60 Hz
// guest SI poll would see as two presses); stick values go out immediately.
// The guest SI port latches the latest state once per retrace (60 Hz), so short
// taps are not stretched. MINUS opens/closes the settings menu and is not sent
// to the guest; while the menu is open, game input is held at neutral.
class Input {
public:
    Input();
    ~Input();
    Input(const Input&) = delete;
    Input& operator=(const Input&) = delete;

    bool start();
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace fepor_nx
