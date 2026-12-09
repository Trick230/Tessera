// SPDX-License-Identifier: GPL-3.0-or-later
// The FidelityFX API's few declarations the layer needs (ffx_api.h,
// ffx_api_types.h, ffx_upscale.h, dx12/ffx_api_dx12.h, vk/ffx_api_vk.h; MIT,
// FidelityFX SDK v2.4.0): shared by the D3D12 bridge and the Vulkan path.
#pragma once
#include <cstdint>

namespace tessera::ffx {
struct FfxHeader {
    uint64_t type;
    FfxHeader* next;
};
struct FfxDim {
    uint32_t width, height;
};
struct FfxFloat2 {
    float x, y;
};
struct FfxResourceDesc {
    uint32_t type, format, width, height, depth, mip_count, flags, usage;
};
struct FfxResource {
    void* resource;
    FfxResourceDesc desc;
    uint32_t state;
};
using FfxMessageFn = void (*)(uint32_t type, const wchar_t* message);
struct FfxCreateUpscale {
    FfxHeader header;
    uint32_t flags;
    FfxDim max_render, max_upscale;
    FfxMessageFn message;
};
struct FfxBackendDx12 {  // ffxCreateBackendDX12Desc
    FfxHeader header;
    void* device;  // ID3D12Device*
};
struct FfxDispatchUpscale {
    FfxHeader header;
    void* command_list;
    FfxResource color, depth, motion, exposure, reactive, transparency, output;
    FfxFloat2 jitter, motion_scale;
    FfxDim render_size, upscale_size;
    bool sharpen;
    float sharpness, frame_ms, pre_exposure;
    bool reset;
    float camera_near, camera_far, fov_y, meters_per_unit;
    uint32_t flags;
};
#if defined(_WIN64)
static_assert(sizeof(FfxResource) == 48, "FfxApiResource layout");  // the runtimes are 64-bit only
#endif

// The upscaler versions a loader offers (FSR 3.1 and, where the runtime has it, FSR 4), and the one to use.
struct FfxQueryVersions {  // ffxQueryDescGetVersions
    FfxHeader header;
    uint64_t create_type;  // kFfxCreateUpscale
    void* device;          // ID3D12Device*
    uint64_t* count;       // in: capacity; out: versions
    uint64_t* ids;
    const char** names;
};
struct FfxOverrideVersion {  // ffxOverrideVersion, chained to the create description
    FfxHeader header;
    uint64_t id;
};

using FfxContext = void*;
using FfxCreateFn = uint32_t (*)(FfxContext* ctx, FfxHeader* desc, const void* mem);
using FfxDestroyFn = uint32_t (*)(FfxContext* ctx, const void* mem);
using FfxDispatchFn = uint32_t (*)(FfxContext* ctx, const FfxHeader* desc);
using FfxQueryFn = uint32_t (*)(FfxContext* ctx, FfxHeader* desc);

constexpr uint64_t kFfxCreateUpscale = 0x00010000u, kFfxDispatchUpscale = 0x00010001u, kFfxBackendDx12 = 0x2u;
constexpr uint64_t kFfxQueryVersions = 4u, kFfxOverrideVersion = 5u;
constexpr uint32_t kFfxHdr = 1u << 0, kFfxDepthInverted = 1u << 3, kFfxDepthInfinite = 1u << 4,
                   kFfxAutoExposure = 1u << 5, kFfxDynamicResolution = 1u << 6;
constexpr uint32_t kFfxTexture2d = 2, kFfxStateCommon = 1u << 0, kFfxUsageUav = 1u << 1;
constexpr uint32_t kFfxR16G16B16A16Float = 4, kFfxR16G16Float = 18, kFfxR32Float = 28;
struct FfxBackendVk {  // ffxCreateBackendVKDesc
    FfxHeader header;
    void* device;    // VkDevice
    void* phys;      // VkPhysicalDevice
    void (*(*gdpa)(void*, const char*))();  // PFN_vkGetDeviceProcAddr
};
constexpr uint64_t kFfxBackendVk = 0x01000003u;
constexpr uint32_t kFfxStateUav = 1u << 1, kFfxStateComputeRead = 1u << 2, kFfxStatePixelComputeRead = 3u << 2,
                   kFfxStateCopySrc = 1u << 4, kFfxStateCopyDest = 1u << 5, kFfxStateRenderTarget = 1u << 8;
constexpr uint32_t kFfxR8G8B8A8Unorm = 10, kFfxR11G11B10Float = 16;
}  // namespace tessera::ffx
