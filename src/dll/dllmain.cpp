// SPDX-License-Identifier: GPL-3.0-or-later
// Nothing heavy here: loading the real DLL and all setup happen lazily on the
// first export call, outside the loader lock.
#include <windows.h>

#include "nvapi.h"
#include "osd.h"
#include "session.h"
#include "host.h"

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    // Before the game's code runs: it resolves NVAPI early. Safe mode keeps
    // the game's imports untouched as well.
    // A vulkan-1.dll satellite leaves the imports to its host (host.h): patched once.
#ifdef TESSERA_PROXY_VULKAN
    const bool host = reason == DLL_PROCESS_ATTACH && tessera::session_host_loaded();
#else
    const bool host = false;
    if (reason == DLL_PROCESS_ATTACH && !tessera::session_safe_mode()) tessera::session_enable_vk_layer();
#endif
    if (reason == DLL_PROCESS_ATTACH && !host && !tessera::session_safe_mode()) tessera::nvapi_patch_imports();
    if (reason == DLL_PROCESS_DETACH) {
        tessera::session_shutdown();
        tessera::osd_shutdown();
    }
    return TRUE;
}
