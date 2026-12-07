// SPDX-License-Identifier: GPL-3.0-or-later
// D6: the layer's own on-screen display (osd=1): frame rate, frame time and
// a frame time graph in a small opaque box with rounded corners. The box is
// drawn on the CPU (Segoe UI glyphs made once with GDI) and copied into the
// back buffer right before the real present: GPU copies only, no shaders, no
// change to the game's pipeline state, never a wait (a frame whose copy is
// still busy goes without it).
#pragma once
#include <cstddef>
#include <cstdint>

#include <dxgi.h>

namespace tessera {
namespace overlay {
enum PixelKind { kNone, kRGBA8, kBGRA8, kRGB10A2, kRGBA16F };

struct Box {
    int x, y, w, h;  // in back buffer pixels
};
struct Rect {
    int x, y, w, h;  // inside the box
};

// `api`: the chain's graphics API ("D3D11", "D3D12", "Vulkan"), a string
// literal, shown as the first row's label.
// Once per present of the main chain, before drawing: polls the toggle
// key and takes in the frame times present_mark() saw. True when the box is
// to be drawn this frame on a `width` x `height` back buffer (`box` filled;
// it fits inside). The picture is redone at most 60 times a second (the
// graph scrolls; text and scale twice a second); in between the last one is
// copied again.
bool frame(int width, int height, const char* api, Box& box);

// Right before the real present, after the limiter's wait: the frame's
// present time. `index`: the session's frame index (0 untraced); `flags`:
// TESSERA_FRAME_* (V-Sync); `gpu`: its GPU finish will come to gpu_done().
// The graph shows each frame once its time on screen is estimated (a frame
// or two later): it shows once the GPU finished it and, with V-Sync, no
// sooner than its sync interval of refreshes after the frame before.
void present_mark(uint64_t index, uint32_t flags, bool gpu);

// Right after the real present of a DXGI chain: its present count (`count`,
// GetLastPresentCount) and the display's frame statistics, the last present
// on screen and the refresh it came on (0, 0: none). While these come, the
// graph shows the display's own times, not the estimate.
// tear: the limiter places tearing presents at a point of the refresh (scan line
// sync); their flip is the present itself, so the graph takes present to present.
void display_stats(uint32_t count, uint32_t shown_count, int64_t shown_qpc, uint32_t shown_refresh, bool tear);

// The frame trace's waiter thread: frame `index` finished on the GPU at
// `qpc` (`exact`: timed as it finished).
void gpu_done(uint64_t index, int64_t qpc, bool exact);

// The display's refresh rate in mHz (0 unknown).
void set_refresh(int mhz);

// Changes whenever the picture does (never 0): write() it again only then.
uint32_t version();

// Writes the box in `kind`'s pixel format, rows `pitch` bytes apart. `pq`:
// a 10-bit HDR10 (ST.2084) target, the colours encoded at about 200 nits.
void write(PixelKind kind, void* dst, size_t pitch, bool pq = false);

// The parts of the box to copy (rounded corners leave the game's pixels):
// at most kMaxRects, returns how many. Valid after frame() returned true.
constexpr int kMaxRects = 48;
int rects(Rect* out);

// Largest box in bytes at 8 bytes a pixel (scale 2.5).
constexpr size_t kMaxBytes = 692 * 320 * 8;
}  // namespace overlay

// DXGI (D3D11 and D3D12 swap chains): draws the box into the back buffer
// about to be presented. Call in the outermost Present of the main chain,
// before the limiter's wait. GPU objects live in the swap chain's private
// data and go with it.
void overlay_present_dxgi(IDXGISwapChain* sc);
}  // namespace tessera
