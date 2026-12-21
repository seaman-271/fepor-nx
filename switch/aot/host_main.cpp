// SPDX-License-Identifier: GPL-2.0-or-later
// Host-side runner for the AOT probe (make test-host).
#include <cstdio>

extern "C" int fepor_aot_probe();

int main() {
    const int rc = fepor_aot_probe();
    std::printf("aot probe: %s (code %d)\n", rc == 0 ? "ok" : "FAILED", rc);
    return rc;
}
