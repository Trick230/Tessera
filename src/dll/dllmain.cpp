// SPDX-License-Identifier: GPL-3.0-or-later
// Nothing heavy here: loading the real DLL and all setup happen lazily on the
// first export call, outside the loader lock.
#include <windows.h>

#include "nvapi.h"
#include "osd.h"
#include "session.h"

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    // Before the game's code runs: it resolves NVAPI early. Safe mode keeps
    // the game's imports untouched as well.
    if (reason == DLL_PROCESS_ATTACH && !tessera::session_safe_mode()) tessera::nvapi_patch_imports();
    if (reason == DLL_PROCESS_DETACH) {
        tessera::session_shutdown();
        tessera::osd_shutdown();
    }
    return TRUE;
}
