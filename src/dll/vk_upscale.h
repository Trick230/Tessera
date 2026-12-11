// SPDX-License-Identifier: GPL-3.0-or-later
// Q3 under DXVK: the upscalers' Vulkan backends on DXVK's own device. The two
// Tessera layers of a DXVK process (host.h) share this table: the D3D11 layer
// (upscale_vk.cpp) asks, the Vulkan layer (vk_upscale.cpp) records.
//
// How a frame goes: at the TAA draw the D3D11 layer copies its inputs into its
// own textures, queues a request here, records a copy into a 1x1 marker
// texture and flushes (Flush1 with an event, which DXVK never skips). DXVK's
// command buffer then ends right after that copy; the Vulkan layer sees the
// copy (vkCmdCopyImage*, destination = the marker's image), tags that command
// buffer with the request and, once DXVK has submitted it, submits its own
// command buffer on the same queue: a full barrier, the upscaler, a full
// barrier. Queue order puts it after the inputs and before DXVK's next work;
// no DXVK state is touched (our own command buffer), and DXVK's images are
// used only through its interop interface. No CPU waits per frame: only a
// change of configuration waits (bounded) for our queue work, and DLSS makes
// its feature in the first frame's command buffer. A request dropped on the
// submit thread leaves the last frame's output; several in a row mark the
// upscaler failed, so the game gets its TAA back on the next frame.
#pragma once
#include <cstdint>

namespace tessera::vkup {
constexpr uint32_t kApiVersion = 4;
constexpr int kDlss = 1, kFsr = 2, kXess = 3;

struct Image {
    uint64_t image;  // VkImage (IDXGIVkInteropSurface::GetVulkanImageInfo)
    int32_t format;  // VkFormat
    int32_t layout;  // VkImageLayout the image is in between DXVK's commands
    uint32_t w, h;
    uint32_t id;     // the D3D11 layer's number for this (texture, image): a handle reused after a free gets a new one
};
struct Request {
    Image color, motion, depth, output;
    uint32_t render_w, render_h;
    float jitter_x, jitter_y;  // pixels
    float frame_ms;
    uint32_t reset;
    uint32_t gen;  // set by push: the configuration it was taken for
};
constexpr uint32_t kStandardDepth = 1u << 0;  // configure flags: depth not reversed Z
// State bits.
constexpr uint32_t kDevice = 1u << 0;  // DXVK's device is known to the Vulkan layer
constexpr uint32_t kReady = 1u << 1;   // the backend is loaded (for the configured sizes once it ran)
constexpr uint32_t kFailed = 1u << 2;  // the backend failed: the game keeps its TAA

struct Api {
    uint32_t size, version;
    // The backend and the sizes; marker is the VkImage of the D3D11 layer's marker texture, instance and
    // phys DXVK's own handles (IDXGIVkInteropDevice: the loader wraps physical devices, so the layer's are
    // not the ones the upscalers may call the loader with); preset DLSS's model (upscaler_preset, 0 the
    // runtime's); flags kStandardDepth for a depth buffer that is not reversed Z. Any change remakes the
    // upscaler. False: no device.
    bool (*configure)(int backend, int preset, uint32_t max_render_w, uint32_t max_render_h, uint32_t out_w,
                      uint32_t out_h, uint32_t flags, uint64_t marker, void* instance, void* phys);
    // A request for the next marker copy DXVK records. False: none taken (not ready, too many in flight,
    // sizes the upscaler can't take).
    bool (*push)(const Request* r);
    uint32_t (*state)();
    uint32_t (*runs)();  // requests recorded and submitted so far (tests)
};
}  // namespace tessera::vkup

// Exported by tessera_vklayer.dll (64-bit); the D3D11 layer finds it with GetProcAddress.
extern "C" __declspec(dllexport) const tessera::vkup::Api* TesseraVkUpscale();

#ifdef TESSERA_VULKAN_LAYER
// The Vulkan layer's hooks for vk_present.cpp (handles as void*, functions as void (*)()).
namespace tessera::vkup {
using Fn = void (*)();
void layer_device(void* instance, void* phys, void* device, Fn gipa, Fn gdpa);
void layer_device_gone(void* device);
Fn layer_function(const char* name, Fn next);  // wrappers for vkCmdCopyImage*, or null
// After DXVK's submit on `queue` (kind 1 vkQueueSubmit, 2 vkQueueSubmit2/KHR), under the
// layer's submit lock: our work for any tagged command buffer in it.
void layer_after_submit(void* queue, uint32_t family, int kind, uint32_t n, const void* submits);
bool layer_pending();  // a tagged command buffer waits for its submit (cheap)
}  // namespace tessera::vkup
#endif
