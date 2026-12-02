// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

namespace tessera {
// D4 (rtss_osd=1): the limiter's numbers in RivaTuner Statistics Server's
// on-screen display, through its public shared memory (one OSD slot owned by
// "Tessera"). Only when RTSS runs; nothing is drawn by the layer itself.
// Called by the outermost present hook after the limiter's wait.
void osd_present(const void* chain, uint32_t waited_us);
// Process exit: frees the slot, so the text does not stay in other games.
void osd_shutdown();
}  // namespace tessera
