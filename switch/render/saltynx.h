// SPDX-License-Identifier: GPL-2.0-or-later
// Optional SaltyNX publisher: fills the NX-FPS shared-memory block that SaltyNX
// and Status Monitor Overlay read, so the overlay shows this app's frame rate
// and picture resolution. SaltyNX is not required: without the sysmodule the
// renderer runs unchanged and the publisher retries the connection once a second.
#pragma once

namespace fepor_nx {

// Start / stop the background publisher (renderer thread).
// Call once before creating worker threads. False means SM restoration failed.
bool saltynx_prepare();
void saltynx_start();
void saltynx_stop();

// Record one presented frame with its scaled internal picture size (renderer thread,
// after the frame is queued for display). It only takes a short lock and
// never talks to the service.
void saltynx_present(unsigned width, unsigned height);

}  // namespace fepor_nx
