// SPDX-License-Identifier: GPL-2.0-or-later
// FEPOR_DUMP_TEV sink for the PC harness (tools/tev-check.sh): writes each new
// TEV -> GLSL shader variant once to DIR. Host-only: the generator itself is
// fepor/tev_glsl.h (portable, no file or sink code).
#pragma once

#include <memory>
#include <string>

#include "fepor/rt.h"

namespace fepor::rt {

// Writes frag_<key>.glsl and vert_<n_uv>.glsl for each new variant, and keeps
// summary.txt ("frag N / vert M") current. inner may be null; XFB copies are
// then counted like CountingSink so the pad frame clock still advances.
std::unique_ptr<GxSink> make_tev_dump_sink(const std::string& dir, std::unique_ptr<GxSink> inner);

}  // namespace fepor::rt
