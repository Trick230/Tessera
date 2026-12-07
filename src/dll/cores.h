// SPDX-License-Identifier: GPL-3.0-or-later
// P8 core partition (core_partition): as a console gives its game dedicated
// cores, the game's critical threads each get a physical performance core of
// their own (both of its logical processors, so no other thread of the game
// shares it through SMT), and the rest of the process runs on the other CPUs.
// Critical: the thread that presents (always, the weakest other reservation
// gives way), then the busiest threads of the game's own code (exe, engine
// module or C runtime start; not middleware DLLs' own entry points, though a
// DLL that starts threads through the C runtime counts) that keep a core 35% busy two
// seconds in a row; a third of the performance cores at most (up to three).
// Found while the game runs (no earlier session needed), re-checked every
// second; a reserved thread keeps its core while 15% busy, or until a thread
// 20 points busier takes it. Only this process's CPU sets: nothing outside it
// changes, and only what is still ours is undone. Off when the game manages
// CPU sets or pins its threads itself, on CPUs with fewer than six physical
// performance cores, with more than one processor group, or with the
// performance cores under more than one last-level cache (dual-die CPUs).
#pragma once

namespace tessera {
// From the session's writer thread, once a second.
void core_partition_tick();
}  // namespace tessera
