// SPDX-License-Identifier: GPL-3.0-or-later
// P7 console clock (console_clock, with a cap): the game's modules read a
// clock that advances by exactly the present cadence from one frame start to
// the next, as on a console with a locked frame rate. Each frame start the
// limiter releases (after the present returns, after its start hold, or in the
// game's own frame start call) maps to the frame's present target minus two
// intervals, so the game's frame time matches the interval between the
// frames' targets (their time on screen) instead of the jitter of when the
// frame happened to start. Between frame starts the clock runs at the real
// rate (waits and timings in the game stay right), never goes backwards on a
// thread and stays within three intervals of real time.
#pragma once

#include <cstdint>

namespace tessera {
// Whether a game module's import of `name` should go through
// clock_import_hook (once activate_clock_imports ran).
bool clock_import_wanted(const char* name);
// For a game module's import of `name` once active: our wrapper when `name`
// is QueryPerformanceCounter bound to the system's (ntdll, kernel32,
// kernelbase), else nullptr; another tool's wrapper turns the console clock
// off for good.
void* clock_import_hook(const char* name, void* p);
// From session start, when console_clock is on with a cap (modes 0 and 1):
// patches the clock imports of the game exe and its engine module (nvapi.cpp;
// not third-party middleware, which compares its clock with the display's
// and the driver's) and gives the limiter its frame start callback.
void clock_activate();
// Writes the frame starts seen and the current offset to the log.
void clock_report();
}  // namespace tessera
