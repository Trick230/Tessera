// SPDX-License-Identifier: GPL-3.0-or-later
// D6 on-screen display figures other than frame times: GPU busy (the graphics
// engine of the NVIDIA GPU the game uses, from the driver; unknown elsewhere), CPU busy
// (the whole system) and the game's local video memory use against its
// budget. Read once a second, one call each, on a thread of their own (started by the first
// start() call), never on the frame's path.
#pragma once
#include <cstdint>

namespace tessera {
namespace sysstats {
struct Stats {
    int gpu = -1, cpu = -1;              // percent, -1 unknown
    uint32_t vram_mb = 0, budget_mb = 0;  // 0 unknown
};
void start();
Stats get();
}  // namespace sysstats
}  // namespace tessera
