// SPDX-License-Identifier: GPL-3.0-or-later
// RTSS on-screen display slot (RTSSSharedMemoryV2, layout of the RTSS SDK's
// RTSSSharedMemory.h): signature 'RTSS', version >= 2.0, OSD entries of
// dwOSDEntrySize bytes at dwOSDArrOffset; entry 0 belongs to RTSS. An entry
// is szOSD[256], szOSDOwner[256] and, from version 2.7, szOSDEx[4096].
// Writing a slot is how monitoring tools put text in RTSS's overlay; nothing
// else of RTSS is touched. Twice a second, on the paced chain's present.
#include "osd.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>

#include "config.h"
#include "limiter.h"

namespace tessera {
namespace {
struct RtssHeader {
    DWORD signature, version, app_entry_size, app_arr_offset, app_arr_size;
    DWORD osd_entry_size, osd_arr_offset, osd_arr_size, osd_frame;
};
constexpr DWORD kSignature = 0x52545353;  // 'RTSS'
constexpr char kOwner[] = "Tessera";
constexpr size_t kOsd = 0, kOwnerAt = 256, kOsdEx = 512;

std::atomic<bool> g_busy{false};  // one present thread at a time; others skip
HANDLE g_map = nullptr;
uint8_t* g_mem = nullptr;
size_t g_size = 0;  // bytes mapped: the header and the OSD array only
int64_t g_freq = 0, g_next = 0, g_retry = 0;  // next update, next attempt to find RTSS
int64_t g_win_start = 0;
uint32_t g_win_frames = 0;
uint64_t g_win_wait = 0;

int64_t qpc() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

void unmap() {
    if (g_mem) UnmapViewOfFile(g_mem);
    if (g_map) CloseHandle(g_map);
    g_mem = nullptr;
    g_map = nullptr;
    g_size = 0;
}

// The section's size as far as the view reaches (whole pages).
size_t view_size(const void* p) {
    MEMORY_BASIC_INFORMATION mbi{};
    return VirtualQuery(p, &mbi, sizeof mbi) ? mbi.RegionSize : 0;
}

// Maps the header, then only up to the end of the OSD array (the section
// also holds the larger per-application array, megabytes in a 32-bit game).
bool map() {
    if (g_mem) return true;
    g_map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, L"RTSSSharedMemoryV2");
    if (!g_map) return false;
    auto* head = static_cast<uint8_t*>(MapViewOfFile(g_map, FILE_MAP_READ, 0, 0, sizeof(RtssHeader)));
    uint64_t need = 0;
    if (head && view_size(head) >= sizeof(RtssHeader)) {
        RtssHeader h;
        memcpy(&h, head, sizeof h);
        if (h.signature == kSignature)
            need = static_cast<uint64_t>(h.osd_arr_offset) + static_cast<uint64_t>(h.osd_arr_size) * h.osd_entry_size;
    }
    if (head) UnmapViewOfFile(head);
    if (need >= sizeof(RtssHeader) && need <= (64u << 20)) {
        g_mem = static_cast<uint8_t*>(MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(need)));
        g_size = g_mem ? static_cast<size_t>(need) : 0;
    }
    if (!g_mem || view_size(g_mem) < g_size) unmap();
    return g_mem != nullptr;
}

// Our slot (claimed on first use), or null when RTSS is gone or full.
uint8_t* slot(bool claim) {
    const auto* h = reinterpret_cast<const RtssHeader*>(g_mem);
    if (h->signature != kSignature || h->version < 0x00020000 || h->osd_entry_size < kOsdEx) return nullptr;
    // Never past the mapped view, whatever the header says now.
    if (static_cast<uint64_t>(h->osd_arr_offset) + static_cast<uint64_t>(h->osd_arr_size) * h->osd_entry_size > g_size)
        return nullptr;
    for (int pass = 0; pass < (claim ? 2 : 1); ++pass) {
        for (DWORD i = 1; i < h->osd_arr_size; ++i) {
            uint8_t* e = g_mem + h->osd_arr_offset + static_cast<size_t>(i) * h->osd_entry_size;
            char* owner = reinterpret_cast<char*>(e + kOwnerAt);
            if (pass && !owner[0]) strcpy_s(owner, 256, kOwner);
            if (!strcmp(owner, kOwner)) return e;
        }
    }
    return nullptr;
}

void write_text(const char* text) {
    const auto* h = reinterpret_cast<RtssHeader*>(g_mem);
    uint8_t* e = slot(true);
    if (!e) return;
    if (h->version >= 0x00020007 && h->osd_entry_size >= kOsdEx + 4096)
        strncpy_s(reinterpret_cast<char*>(e + kOsdEx), 4096, text, _TRUNCATE);
    else
        strncpy_s(reinterpret_cast<char*>(e + kOsd), 256, text, _TRUNCATE);
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&reinterpret_cast<RtssHeader*>(g_mem)->osd_frame));
}
}  // namespace

void osd_present(const void* chain, uint32_t waited_us) {
    if (!config().rtss_osd || limiter::primary() != chain) return;
    if (g_busy.exchange(true, std::memory_order_acquire)) return;
    if (!g_freq) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        g_freq = f.QuadPart;
    }
    const int64_t now = qpc();
    if (!g_win_start) g_win_start = now;
    ++g_win_frames;
    g_win_wait += waited_us;
    if (now >= g_next && (g_mem || now >= g_retry)) {
        g_next = now + g_freq / 2;
        if (!map()) {
            g_retry = now + 5 * g_freq;  // RTSS not running: look again in 5 s
        } else {
            const limiter::Stats s = limiter::stats();
            const double secs = static_cast<double>(now - g_win_start) / g_freq;
            const double fps = secs > 0 ? g_win_frames / secs : 0;
            char text[256];
            snprintf(text, sizeof text,
                     "Tessera %d.%01d cap %.1f fps | wait %.1f work %.1f margin %.1f ms%s%s",
                     s.rate_mhz / 1000, s.rate_mhz % 1000 / 100, fps,
                     g_win_frames ? g_win_wait / 1000.0 / g_win_frames : 0.0, s.work_us / 1000.0,
                     s.margin_us / 1000.0, s.gpu_bound ? " | GPU-bound" : "", s.tearline ? " | scan line" : s.vblank_locked ? " | vblank" : "");
            write_text(text);
            g_win_start = now;
            g_win_frames = 0;
            g_win_wait = 0;
        }
    }
    g_busy.store(false, std::memory_order_release);
}

void osd_shutdown() {
    if (!g_mem) return;
    if (uint8_t* e = slot(false)) {
        e[kOsd] = 0;
        if (reinterpret_cast<const RtssHeader*>(g_mem)->osd_entry_size >= kOsdEx + 4096) e[kOsdEx] = 0;
        memset(e + kOwnerAt, 0, 256);
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(&reinterpret_cast<RtssHeader*>(g_mem)->osd_frame));
    }
    unmap();
}
}  // namespace tessera
