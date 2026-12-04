// SPDX-License-Identifier: GPL-3.0-or-later
#include <windows.h>

#include "device_recipe.h"
#include "unleashed_recipe.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>

namespace {
using namespace tessera::vulkan_recipe;

bool same_path(const wchar_t* first, const wchar_t* second) {
    wchar_t a[32768], b[32768];
    const auto na = GetFullPathNameW(first, _countof(a), a, nullptr);
    const auto nb = GetFullPathNameW(second, _countof(b), b, nullptr);
    return !na || !nb || na >= _countof(a) || nb >= _countof(b) || !_wcsicmp(a, b);
}

std::vector<uint8_t> read_checkpoint(const wchar_t* path, const Header& header) {
    if (!path) return {};
    FILE* file = nullptr;
    if (_wfopen_s(&file, path, L"rb") || !file) return {};
    const std::unique_ptr<FILE, decltype(&fclose)> guard(file, fclose);
    if (_fseeki64(file, 0, SEEK_END)) return {};
    const auto size = _ftelli64(file);
    if (size < sizeof(VkPipelineCacheHeaderVersionOne) || size > file_limit || _fseeki64(file, 0, SEEK_SET)) return {};
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    if (fread(bytes.data(), 1, bytes.size(), file) != bytes.size()) return {};
    VkPipelineCacheHeaderVersionOne cache{};
    std::memcpy(&cache, bytes.data(), sizeof(cache));
    if (cache.headerSize != sizeof(cache) || cache.headerVersion != VK_PIPELINE_CACHE_HEADER_VERSION_ONE
        || cache.vendorID != header.vendor || cache.deviceID != header.device
        || std::memcmp(cache.pipelineCacheUUID, header.cache_uuid, VK_UUID_SIZE)) return {};
    return bytes;
}

struct Context {
    HMODULE loader{};
    VkInstance instance{};
    VkDevice device{};
    VkPipelineCache cache{};
    PFN_vkGetInstanceProcAddr get_instance{};
    PFN_vkGetDeviceProcAddr get_device{};
    bool descriptor_indexing{};
    bool graphics{};
    // Stages the device was created with (pipelines made from scanned modules).
    bool tessellation{}, geometry{}, mesh{}, task{};
    VkPhysicalDeviceProperties selected{};

    ~Context() {
        if (cache) fn<PFN_vkDestroyPipelineCache>("vkDestroyPipelineCache")(device, cache, nullptr);
        if (device) fn<PFN_vkDestroyDevice>("vkDestroyDevice")(device, nullptr);
        if (instance) instance_fn<PFN_vkDestroyInstance>("vkDestroyInstance")(instance, nullptr);
        if (loader) FreeLibrary(loader);
    }

    template<class T>
    T instance_fn(const char* name) const { return reinterpret_cast<T>(get_instance(instance, name)); }

    template<class T>
    T fn(const char* name) const { return reinterpret_cast<T>(get_device(device, name)); }

    // Creates the device with the extensions and features the game enabled. Extensions the
    // driver does not list (layer-provided ones) and presentation extensions are left out.
    bool create_recorded(VkPhysicalDevice physical, PFN_vkCreateDevice make_device,
            const VkDeviceQueueCreateInfo& queue, DeviceRecipe& recorded) {
        const auto list = instance_fn<PFN_vkEnumerateDeviceExtensionProperties>("vkEnumerateDeviceExtensionProperties");
        uint32_t count = 0;
        if (!list || list(physical, nullptr, &count, nullptr) != VK_SUCCESS || count > 4096) return false;
        std::vector<VkExtensionProperties> supported(count);
        if (list(physical, nullptr, &count, supported.data()) != VK_SUCCESS) return false;
        std::vector<const char*> names;
        size_t dropped = 0;
        for (const auto& name : recorded.extensions) {
            const bool listed = std::any_of(supported.begin(), supported.begin() + count,
                [&](const VkExtensionProperties& p) { return name == p.extensionName; });
            if (listed && replayable_extension(name.c_str())) names.push_back(name.c_str());
            else if (listed) continue;
            else ++dropped;
        }
        void* chain = nullptr;
        for (auto it = recorded.structs.rbegin(); it != recorded.structs.rend(); ++it) {
            reinterpret_cast<VkBaseOutStructure*>(it->data())->pNext = static_cast<VkBaseOutStructure*>(chain);
            chain = it->data();
        }
        if (dropped || recorded.unknown)
            fprintf(stderr, "Vulkan device state: %zu unavailable extension(s), %u unrecorded feature structure(s)\n",
                dropped, recorded.unknown);
        const VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, chain, 0, 1, &queue, 0, nullptr,
            static_cast<uint32_t>(names.size()), names.data(), recorded.core ? &recorded.features : nullptr};
        if (make_device(physical, &info, nullptr, &device) != VK_SUCCESS) return false;
        tessellation = recorded.core && recorded.features.tessellationShader;
        geometry = recorded.core && recorded.features.geometryShader;
        const bool mesh_extension = std::any_of(names.begin(), names.end(),
            [](const char* n) { return !std::strcmp(n, VK_EXT_MESH_SHADER_EXTENSION_NAME); });
        for (const auto& bytes : recorded.structs) {
            const auto* base = reinterpret_cast<const VkBaseInStructure*>(bytes.data());
            // Core features given as VkPhysicalDeviceFeatures2 (pEnabledFeatures null).
            if (base->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 && bytes.size() >= sizeof(VkPhysicalDeviceFeatures2)) {
                const auto* features2 = reinterpret_cast<const VkPhysicalDeviceFeatures2*>(bytes.data());
                tessellation = tessellation || features2->features.tessellationShader;
                geometry = geometry || features2->features.geometryShader;
                continue;
            }
            if (!mesh_extension || base->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT
                || bytes.size() < sizeof(VkPhysicalDeviceMeshShaderFeaturesEXT)) continue;
            const auto* features = reinterpret_cast<const VkPhysicalDeviceMeshShaderFeaturesEXT*>(bytes.data());
            mesh = features->meshShader;
            task = features->taskShader;
        }
        fprintf(stderr, "replaying with the recorded Vulkan device state (%zu extension(s), %zu feature structure(s))\n",
            names.size(), recorded.structs.size());
        return true;
    }

    // want_mesh: the recording has mesh pipelines made from scanned modules;
    // a device made here then enables VK_EXT_mesh_shader when the GPU has it.
    bool initialize(const Header& header, const wchar_t* checkpoint, DeviceRecipe* recorded, bool automatic = false,
                    bool want_mesh = false) {
        loader = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!loader) return false;
        get_instance = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr"));
        if (!get_instance) return false;
        const auto create = instance_fn<PFN_vkCreateInstance>("vkCreateInstance");
        const VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "Tessera", 1,
            "Tessera", 1, header.api};
        const VkInstanceCreateInfo instance_info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0,
            &app, 0, nullptr, 0, nullptr};
        if (!create || create(&instance_info, nullptr, &instance) != VK_SUCCESS) return false;
        const auto count_devices = instance_fn<PFN_vkEnumeratePhysicalDevices>("vkEnumeratePhysicalDevices");
        const auto properties = instance_fn<PFN_vkGetPhysicalDeviceProperties>("vkGetPhysicalDeviceProperties");
        uint32_t count = 0;
        if (!count_devices || !properties || count_devices(instance, &count, nullptr) != VK_SUCCESS || !count || count > 256)
            return false;
        std::vector<VkPhysicalDevice> physical_devices(count);
        if (count_devices(instance, &count, physical_devices.data()) != VK_SUCCESS) return false;
        VkPhysicalDevice physical{};
        bool ambiguous = false;
        for (const auto found : physical_devices) {
            VkPhysicalDeviceProperties props{};
            properties(found, &props);
            if (props.apiVersion >= header.api && ((automatic && props.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU)
                || (props.vendorID == header.vendor && props.deviceID == header.device
                    && std::memcmp(props.pipelineCacheUUID, header.cache_uuid, VK_UUID_SIZE) == 0))) {
                if (automatic && physical) {
                    // A discrete GPU wins over an integrated one (hybrid laptops); two of a kind are ambiguous.
                    const bool discrete = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
                    const bool held = selected.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
                    if (discrete == held) ambiguous = true;
                    if (!discrete || held) continue;
                    ambiguous = false;
                }
                physical = found;
                selected = props;
                if (!automatic) break;
            }
        }
        if (ambiguous) {
            fprintf(stderr, "cannot select the graphics adapter automatically on this system\n");
            return false;
        }
        if (!physical) {
            fprintf(stderr, "the recorded Vulkan device and driver cache UUID are unavailable\n");
            return false;
        }
        const auto queue_properties = instance_fn<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
            "vkGetPhysicalDeviceQueueFamilyProperties");
        const auto features = instance_fn<PFN_vkGetPhysicalDeviceFeatures>("vkGetPhysicalDeviceFeatures");
        const auto make_device = instance_fn<PFN_vkCreateDevice>("vkCreateDevice");
        get_device = instance_fn<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr");
        if (!queue_properties || !features || !make_device || !get_device) return false;
        count = 0;
        queue_properties(physical, &count, nullptr);
        if (!count || count > 256) return false;
        std::vector<VkQueueFamilyProperties> queues(count);
        queue_properties(physical, &count, queues.data());
        uint32_t index = count;
        for (uint32_t i = 0; i < count; ++i) {
            if (!queues[i].queueCount || !(queues[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) continue;
            if (index == count || (queues[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) index = i;
            if (queues[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) break;
        }
        if (index == count) return false;
        graphics = (queues[index].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
        const float priority = 1.0f;
        const VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, index, 1, &priority};
        VkPhysicalDeviceFeatures available{};
        features(physical, &available);
        VkPhysicalDeviceVulkan12Features features12{};
        features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        VkPhysicalDeviceVulkan11Features features11{};
        features11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        features11.pNext = &features12;
        const auto features2 = instance_fn<PFN_vkGetPhysicalDeviceFeatures2>("vkGetPhysicalDeviceFeatures2");
        descriptor_indexing = header.api >= VK_API_VERSION_1_2 && features2;
        if (descriptor_indexing) {
            VkPhysicalDeviceFeatures2 query{};
            query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            query.pNext = &features11;
            features2(physical, &query);
        }
        VkPhysicalDeviceMeshShaderFeaturesEXT mesh_features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
        const char* mesh_name = VK_EXT_MESH_SHADER_EXTENSION_NAME;
        bool add_mesh = false;
        if (want_mesh && descriptor_indexing) {
            const auto list = instance_fn<PFN_vkEnumerateDeviceExtensionProperties>("vkEnumerateDeviceExtensionProperties");
            uint32_t extensions = 0;
            std::vector<VkExtensionProperties> supported;
            if (list && list(physical, nullptr, &extensions, nullptr) == VK_SUCCESS && extensions <= 4096) {
                supported.resize(extensions);
                if (list(physical, nullptr, &extensions, supported.data()) != VK_SUCCESS) supported.clear();
            }
            if (std::any_of(supported.begin(), supported.end(),
                    [&](const VkExtensionProperties& p) { return !std::strcmp(p.extensionName, mesh_name); })) {
                VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &mesh_features};
                features2(physical, &query);
                // Only the two stages: the other mesh features change nothing the scan builds.
                mesh_features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT, nullptr,
                    mesh_features.taskShader, mesh_features.meshShader};
                add_mesh = mesh_features.meshShader;
                if (add_mesh) features12.pNext = &mesh_features;
            }
        }
        const VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            descriptor_indexing ? &features11 : nullptr, 0, 1, &queue, 0,
            nullptr, add_mesh ? 1u : 0u, add_mesh ? &mesh_name : nullptr, &available};
        // Features such as robustness change driver codegen and cache keys: replay the game's own set.
        if (recorded && create_recorded(physical, make_device, queue, *recorded)) descriptor_indexing = true;
        else if (recorded) fprintf(stderr, "the recorded Vulkan device state was rejected; replaying with all features\n");
        if (!device) {
            tessellation = available.tessellationShader;
            geometry = available.geometryShader;
            mesh = add_mesh;
            task = add_mesh && mesh_features.taskShader;
        }
        // A recording without a device (made from the shader scan) takes the selected one's identity.
        Header identity = header;
        if (automatic) {
            identity.vendor = selected.vendorID;
            identity.device = selected.deviceID;
            std::memcpy(identity.cache_uuid, selected.pipelineCacheUUID, VK_UUID_SIZE);
        }
        const auto seed = read_checkpoint(checkpoint, identity);
        const VkPipelineCacheCreateInfo cache_info{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, nullptr, 0,
            seed.size(), seed.empty() ? nullptr : seed.data()};
        return (device || make_device(physical, &info, nullptr, &device) == VK_SUCCESS)
            && fn<PFN_vkCreatePipelineCache>("vkCreatePipelineCache")(device, &cache_info, nullptr, &cache) == VK_SUCCESS;
    }
};

struct PipelineObjects {
    const Context& context;
    std::vector<VkDescriptorSetLayout> sets;
    std::vector<std::pair<Sampler, VkSampler>> samplers;
    VkPipelineLayout layout{};
    std::vector<VkShaderModule> shaders;
    VkPipeline pipeline{};
    VkRenderPass render_pass{};

    ~PipelineObjects() {
        const auto device = context.device;
        if (pipeline) context.fn<PFN_vkDestroyPipeline>("vkDestroyPipeline")(device, pipeline, nullptr);
        const auto destroy_shader = context.fn<PFN_vkDestroyShaderModule>("vkDestroyShaderModule");
        for (const auto shader : shaders) if (shader) destroy_shader(device, shader, nullptr);
        if (render_pass) context.fn<PFN_vkDestroyRenderPass>("vkDestroyRenderPass")(device, render_pass, nullptr);
        if (layout) context.fn<PFN_vkDestroyPipelineLayout>("vkDestroyPipelineLayout")(device, layout, nullptr);
        const auto destroy = context.fn<PFN_vkDestroyDescriptorSetLayout>("vkDestroyDescriptorSetLayout");
        for (const auto set : sets) if (set) destroy(device, set, nullptr);
        const auto destroy_sampler = context.fn<PFN_vkDestroySampler>("vkDestroySampler");
        for (const auto& entry : samplers) destroy_sampler(device, entry.second, nullptr);
    }

    VkResult sampler(const Sampler& desc, VkSampler& handle) {
        const auto found = std::find_if(samplers.begin(), samplers.end(), [&](const auto& item) {
            return std::memcmp(&item.first, &desc, sizeof(desc)) == 0;
        });
        if (found != samplers.end()) { handle = found->second; return VK_SUCCESS; }
        const auto info = desc.info();
        const auto status = context.fn<PFN_vkCreateSampler>("vkCreateSampler")(context.device, &info, nullptr, &handle);
        if (status == VK_SUCCESS) {
            try { samplers.emplace_back(desc, handle); }
            catch (...) {
                context.fn<PFN_vkDestroySampler>("vkDestroySampler")(context.device, handle, nullptr);
                throw;
            }
        }
        return status;
    }
};

VkResult make_layout(const Context& context, PipelineObjects& objects, const Layout& description) {
    objects.sets.resize(description.sets.size());
    const auto make_set = context.fn<PFN_vkCreateDescriptorSetLayout>("vkCreateDescriptorSetLayout");
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    for (size_t i = 0; i < objects.sets.size(); ++i) {
        const auto& set = description.sets[i];
        bindings.clear();
        std::vector<VkDescriptorBindingFlags> flags;
        std::vector<std::vector<VkSampler>> immutable(set.bindings.size());
        for (size_t index = 0; index < set.bindings.size(); ++index) {
            const auto& binding = set.bindings[index];
            const auto& b = binding.state;
            auto& handles = immutable[index];
            handles.resize(binding.immutable.size());
            for (size_t j = 0; j < handles.size(); ++j) {
                const auto status = objects.sampler(binding.immutable[j], handles[j]);
                if (status != VK_SUCCESS) return status;
            }
            bindings.push_back({b.number, b.type, b.count, b.stages, handles.empty() ? nullptr : handles.data()});
            flags.push_back(binding.flags);
        }
        const bool has_flags = std::any_of(flags.begin(), flags.end(), [](auto flag) { return flag != 0; });
        if (has_flags && !context.descriptor_indexing) return VK_ERROR_FEATURE_NOT_PRESENT;
        const VkDescriptorSetLayoutBindingFlagsCreateInfo indexing{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
            nullptr, static_cast<uint32_t>(flags.size()), flags.data()};
        const VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            has_flags ? &indexing : nullptr, set.flags, static_cast<uint32_t>(bindings.size()), bindings.data()};
        const auto status = make_set(context.device, &info, nullptr, &objects.sets[i]);
        if (status != VK_SUCCESS) return status;
    }
    const VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0,
        static_cast<uint32_t>(objects.sets.size()), objects.sets.data(),
        static_cast<uint32_t>(description.push.size()), description.push.data()};
    return context.fn<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout")(context.device, &layout, nullptr, &objects.layout);
}

VkResult replay(const Context& context, const Recipe& recipe) {
    PipelineObjects objects{context, {}, {}, {}, {}};
    auto status = make_layout(context, objects, recipe.layout);
    if (status != VK_SUCCESS) return status;
    const VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
        recipe.code.size() * sizeof(uint32_t), recipe.code.data()};
    objects.shaders.resize(1);
    status = context.fn<PFN_vkCreateShaderModule>("vkCreateShaderModule")(context.device, &module, nullptr, &objects.shaders[0]);
    if (status != VK_SUCCESS) return status;
    std::vector<VkSpecializationMapEntry> constants;
    constants.reserve(recipe.constants.size());
    for (const auto& entry : recipe.constants) constants.push_back({entry.id, entry.offset, entry.size});
    const VkSpecializationInfo spec{static_cast<uint32_t>(constants.size()), constants.data(),
        recipe.data.size(), recipe.data.data()};
    const VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr,
        0, VK_SHADER_STAGE_COMPUTE_BIT, objects.shaders[0], recipe.entry.c_str(), constants.empty() ? nullptr : &spec};
    const VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
        stage, objects.layout, VK_NULL_HANDLE, -1};
    return context.fn<PFN_vkCreateComputePipelines>("vkCreateComputePipelines")(
        context.device, context.cache, 1, &info, nullptr, &objects.pipeline);
}

// A pipeline from scanned modules: one subpass with the colour targets the
// fragment shader writes, the input attachments it reads and a 32-bit depth
// target; the packet's topology (patches of its control points), back-face
// culling, reversed-Z depth test and write, no blending, dynamic viewport and
// scissor; attributes packed in binding 0. Stages the device lacks are not
// built (VK_ERROR_FEATURE_NOT_PRESENT).
VkResult replay_synth(const Context& context, const SynthGraphics& g) {
    if (!context.graphics) return VK_ERROR_FEATURE_NOT_PRESENT;
    if (((g.present & (VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT))
            && !context.tessellation)
        || ((g.present & VK_SHADER_STAGE_GEOMETRY_BIT) && !context.geometry)
        || ((g.present & VK_SHADER_STAGE_MESH_BIT_EXT) && !context.mesh)
        || ((g.present & VK_SHADER_STAGE_TASK_BIT_EXT) && !context.task))
        return VK_ERROR_FEATURE_NOT_PRESENT;
    PipelineObjects objects{context, {}, {}, {}, {}};
    auto status = make_layout(context, objects, g.layout);
    if (status != VK_SUCCESS) return status;
    std::vector<VkAttachmentDescription> attachments;
    auto attach = [&](VkFormat format, std::vector<VkAttachmentReference>& refs, VkImageLayout layout) {
        if (format == VK_FORMAT_UNDEFINED) {
            refs.push_back({VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED});
            return;
        }
        refs.push_back({static_cast<uint32_t>(attachments.size()), layout});
        attachments.push_back({0, format, VK_SAMPLE_COUNT_1_BIT, layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
            ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
            ? VK_IMAGE_LAYOUT_UNDEFINED : layout, layout});
    };
    std::vector<VkAttachmentReference> colors, inputs;
    for (const VkFormat format : g.targets) attach(format, colors, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    for (const VkFormat format : g.inputs) attach(format, inputs, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const VkAttachmentReference depth{static_cast<uint32_t>(attachments.size()),
        VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    attachments.push_back({0, VK_FORMAT_D32_SFLOAT, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR,
        VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL});
    const VkSubpassDescription subpass{0, VK_PIPELINE_BIND_POINT_GRAPHICS, static_cast<uint32_t>(inputs.size()),
        inputs.data(), static_cast<uint32_t>(colors.size()), colors.data(), nullptr, &depth, 0, nullptr};
    const VkRenderPassCreateInfo pass{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0,
        static_cast<uint32_t>(attachments.size()), attachments.data(), 1, &subpass, 0, nullptr};
    status = context.fn<PFN_vkCreateRenderPass>("vkCreateRenderPass")(context.device, &pass, nullptr, &objects.render_pass);
    if (status != VK_SUCCESS) return status;
    const auto make_shader = context.fn<PFN_vkCreateShaderModule>("vkCreateShaderModule");
    objects.shaders.resize(g.stages.size());
    std::vector<VkPipelineShaderStageCreateInfo> stages(g.stages.size());
    for (size_t i = 0; i < g.stages.size(); ++i) {
        const auto& s = g.stages[i];
        const VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
            s.code.size() * sizeof(uint32_t), s.code.data()};
        status = make_shader(context.device, &module, nullptr, &objects.shaders[i]);
        if (status != VK_SUCCESS) return status;
        stages[i] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, s.flag, objects.shaders[i],
            s.entry.c_str(), nullptr};
    }
    const bool mesh = g.present & VK_SHADER_STAGE_MESH_BIT_EXT;
    std::vector<VkVertexInputAttributeDescription> attributes;
    uint32_t offset = 0;
    for (const auto& a : g.attributes) {
        attributes.push_back({a.location, 0, a.format, offset});
        offset += 4 * (1 + (a.format - VK_FORMAT_R32_UINT) / 3);
    }
    const VkVertexInputBindingDescription binding{0, std::max(offset, 4u), VK_VERTEX_INPUT_RATE_VERTEX};
    const VkPipelineVertexInputStateCreateInfo vertex_input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        nullptr, 0, attributes.empty() ? 0u : 1u, &binding, static_cast<uint32_t>(attributes.size()), attributes.data()};
    const VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        nullptr, 0, static_cast<VkPrimitiveTopology>(g.topology), VK_FALSE};
    const VkPipelineTessellationStateCreateInfo tessellation{VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO,
        nullptr, 0, g.points};
    const VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0,
        1, nullptr, 1, nullptr};
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_BACK_BIT;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depth_state{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth_state.depthTestEnable = depth_state.depthWriteEnable = VK_TRUE;
    depth_state.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;  // reversed Z, as most current engines
    depth_state.maxDepthBounds = 1.0f;
    std::vector<VkPipelineColorBlendAttachmentState> blend(colors.size());
    for (auto& b : blend) b.colorWriteMask = 0xF;
    const VkPipelineColorBlendStateCreateInfo blend_state{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        nullptr, 0, VK_FALSE, VK_LOGIC_OP_COPY, static_cast<uint32_t>(blend.size()), blend.data(), {}};
    const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    const VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0,
        2, dynamic_states};
    const VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, nullptr, 0,
        static_cast<uint32_t>(stages.size()), stages.data(), mesh ? nullptr : &vertex_input, mesh ? nullptr : &assembly,
        g.points ? &tessellation : nullptr, &viewport, &raster, &samples, &depth_state,
        colors.empty() ? nullptr : &blend_state, &dynamic, objects.layout, objects.render_pass, 0, VK_NULL_HANDLE, -1};
    return context.fn<PFN_vkCreateGraphicsPipelines>("vkCreateGraphicsPipelines")(
        context.device, context.cache, 1, &info, nullptr, &objects.pipeline);
}

VkResult replay_graphics(const Context& context, std::vector<uint8_t>& bytes) {
    if (!context.graphics) return VK_ERROR_FEATURE_NOT_PRESENT;
    GraphicsWire wire{};
    if (!graphics_offsets(bytes, wire, false)) return VK_ERROR_INITIALIZATION_FAILED;
    Reader reader({wire.layout_data, wire.layout_size});
    Layout layout;
    if (!read_layout(reader, layout, false) || !reader.finished()) return VK_ERROR_INITIALIZATION_FAILED;
    std::vector<uint8_t> pass_data(wire.render_data, wire.render_data + wire.render_size);
    VkRenderPassCreateInfo pass{};
    if (!render_pass_offsets(pass_data, pass, false) || wire.pipeline.subpass >= pass.subpassCount)
        return VK_ERROR_INITIALIZATION_FAILED;
    PipelineObjects objects{context, {}, {}, {}, {}};
    auto status = make_layout(context, objects, layout);
    if (status != VK_SUCCESS) return status;
    status = context.fn<PFN_vkCreateRenderPass>("vkCreateRenderPass")(context.device, &pass, nullptr, &objects.render_pass);
    if (status != VK_SUCCESS) return status;
    const auto make_shader = context.fn<PFN_vkCreateShaderModule>("vkCreateShaderModule");
    objects.shaders.resize(wire.pipeline.stageCount);
    std::vector<VkPipelineShaderStageCreateInfo> stages(wire.pipeline.pStages, wire.pipeline.pStages + wire.pipeline.stageCount);
    for (uint32_t i = 0; i < wire.pipeline.stageCount; ++i) {
        status = make_shader(context.device, &wire.modules[i], nullptr, &objects.shaders[i]);
        if (status != VK_SUCCESS) return status;
        stages[i].module = objects.shaders[i];
    }
    wire.pipeline.pStages = stages.data();
    wire.pipeline.layout = objects.layout;
    wire.pipeline.renderPass = objects.render_pass;
    return context.fn<PFN_vkCreateGraphicsPipelines>("vkCreateGraphicsPipelines")(
        context.device, context.cache, 1, &wire.pipeline, nullptr, &objects.pipeline);
}

bool save_bytes(const wchar_t* filename, const void* bytes, size_t size, bool replace = false) {
    const std::wstring temporary = std::wstring(filename) + L".tmp";
    const HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr,
        replace ? CREATE_ALWAYS : CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool complete = WriteFile(file, bytes, static_cast<DWORD>(size), &written, nullptr) && written == size;
    CloseHandle(file);
    return complete && MoveFileExW(temporary.c_str(), filename,
        MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0));
}

bool save_cache(const Context& context, const wchar_t* filename, bool replace = false) {
    const auto read = context.fn<PFN_vkGetPipelineCacheData>("vkGetPipelineCacheData");
    size_t size = 0;
    if (read(context.device, context.cache, &size, nullptr) != VK_SUCCESS
        || size < sizeof(VkPipelineCacheHeaderVersionOne) || size > file_limit) return false;
    std::vector<char> cache(size);
    return read(context.device, context.cache, &size, cache.data()) == VK_SUCCESS
        && save_bytes(filename, cache.data(), size, replace);
}

int convert_unleashed(const wchar_t* input_path, const wchar_t* output) {
    FILE* file = nullptr;
    if (_wfopen_s(&file, input_path, L"rb") || !file) return 1;
    const std::unique_ptr<FILE, decltype(&fclose)> guard(file, fclose);
    char tag[8];
    unleashed::Settings settings{};
    uint32_t count;
    if (fread(tag, sizeof(tag), 1, file) != 1 || std::memcmp(tag, unleashed::magic, sizeof(tag))
        || fread(&settings, sizeof(settings), 1, file) != 1
        || (settings.samples != 1 && settings.samples != 2 && settings.samples != 4 && settings.samples != 8)
        || settings.bicubic > 1 || settings.transparency > 1 || settings.reserved
        || fread(&count, sizeof(count), 1, file) != 1 || count != 217) {
        fprintf(stderr, "invalid Unleashed Vulkan inputs\n");
        return 1;
    }
    Header header{};
    std::memcpy(header.tag, mixed_magic, sizeof(header.tag));
    header.api = VK_API_VERSION_1_2;
    Context context;
    if (!context.initialize(header, nullptr, nullptr, true)) return 1;
    header.vendor = context.selected.vendorID;
    header.device = context.selected.deviceID;
    std::memcpy(header.cache_uuid, context.selected.pipelineCacheUUID, VK_UUID_SIZE);

    std::vector<uint8_t> recording(sizeof(header));
    std::memcpy(recording.data(), &header, sizeof(header));
    size_t recipes = 0;
    unleashed::Input input;
    std::vector<uint8_t> packet;
    for (uint32_t i = 0; i < count; ++i) {
        if (!unleashed::read(file, input)) {
            fprintf(stderr, "invalid Unleashed pipeline input %u\n", i + 1);
            return 1;
        }
        const bool has_msaa = settings.samples != 1 && input.field(68) == 10 && input.field(72) == 32;
        for (uint32_t variant = 0; variant <= uint32_t(has_msaa); ++variant) {
            if (!unleashed::packet(input, settings, variant != 0, packet)
                || packet.size() > packet_limit - 4 || recording.size() + packet.size() + 8 > file_limit) {
                fprintf(stderr, "unsupported Unleashed pipeline input %u (variant %u)\n", i + 1, variant);
                return 1;
            }
            const uint32_t size = static_cast<uint32_t>(packet.size()) + 4;
            const auto pos = recording.size();
            recording.resize(pos + 8 + packet.size());
            std::memcpy(recording.data() + pos, &size, sizeof(size));
            constexpr uint32_t kind = graphics_packet;
            std::memcpy(recording.data() + pos + 4, &kind, sizeof(kind));
            std::memcpy(recording.data() + pos + 8, packet.data(), packet.size());
            ++recipes;
        }
    }
    if (fgetc(file) != EOF || ferror(file) || !save_bytes(output, recording.data(), recording.size())) {
        fprintf(stderr, "cannot save Unleashed Vulkan recipes\n");
        return 1;
    }
    printf("Unleashed Vulkan recipes: %u base, %zu MSAA variants\n", count, recipes - count);
    return 0;
}

int run(const wchar_t* recording, const wchar_t* output, const wchar_t* checkpoint = nullptr) {
    FILE* file = nullptr;
    if (_wfopen_s(&file, recording, L"rb") != 0 || !file) {
        fprintf(stderr, "cannot open Vulkan recording\n");
        return 1;
    }
    const std::unique_ptr<FILE, decltype(&fclose)> guard(file, fclose);
    Header header{};
    const auto header_size = fread(&header, 1, sizeof(header), file);
    const bool legacy = std::memcmp(header.tag, legacy_magic, sizeof(legacy_magic)) == 0;
    const bool mixed = std::memcmp(header.tag, mixed_magic, sizeof(mixed_magic)) == 0;
    if (header_size != sizeof(header) || (!legacy && !mixed && std::memcmp(header.tag, magic, sizeof(magic)))
        || VK_API_VERSION_VARIANT(header.api) || VK_API_VERSION_MAJOR(header.api) != 1) {
        fprintf(stderr, "invalid Vulkan recording header\n");
        return 1;
    }
    Context context;
    // Recordings since the device packet start with the game's device state.
    DeviceRecipe recorded;
    bool has_device = false;
    if (mixed) {
        uint32_t size = 0, kind = 0;
        std::vector<uint8_t> bytes;
        if (fread(&size, 1, sizeof(size), file) == sizeof(size) && size > sizeof(kind) && size <= packet_limit
            && fread(&kind, 1, sizeof(kind), file) == sizeof(kind) && kind == device_packet) {
            bytes.resize(size - sizeof(kind));
            has_device = fread(bytes.data(), 1, bytes.size(), file) == bytes.size() && decode_device(bytes, recorded);
            if (!has_device) fprintf(stderr, "invalid Vulkan device state; replaying with all features\n");
        }
        if (_fseeki64(file, sizeof(header), SEEK_SET)) return 1;
    }
    // Recordings made from the shader scan name no device: any GPU of the system replays them.
    static constexpr uint8_t no_uuid[VK_UUID_SIZE]{};
    const bool any_device = !header.vendor && !header.device && !std::memcmp(header.cache_uuid, no_uuid, VK_UUID_SIZE);
    // Mesh pipelines made from scanned modules (a synth packet whose first
    // stage is a task or mesh shader) need VK_EXT_mesh_shader on a device made here.
    bool want_mesh = false;
    if (mixed && !has_device) {
        uint32_t head[6]{};
        for (uint64_t at = sizeof(header); !want_mesh && !_fseeki64(file, static_cast<int64_t>(at), SEEK_SET);) {
            uint32_t size = 0;
            if (fread(&size, 1, sizeof(size), file) != sizeof(size) || !size || size > packet_limit) break;
            const size_t got = fread(head, 1, std::min<size_t>(size, sizeof(head)), file);
            // kind, then the stage count and first stage flag, each written as {1, value}.
            want_mesh = got == sizeof(head) && head[0] == synth_packet
                && (head[4] == VK_SHADER_STAGE_TASK_BIT_EXT || head[4] == VK_SHADER_STAGE_MESH_BIT_EXT);
            at += sizeof(size) + size;
        }
        if (_fseeki64(file, sizeof(header), SEEK_SET)) return 1;
    }
    if (!context.initialize(header, checkpoint, has_device ? &recorded : nullptr, any_device, want_mesh)) {
        fprintf(stderr, "cannot create a compatible Vulkan device or pipeline cache\n");
        return 1;
    }
    size_t total = sizeof(header), prepared[2]{}, failed = 0;
    bool lost = false;
    constexpr auto checkpoint_interval = std::chrono::seconds(2);
    auto last_checkpoint = std::chrono::steady_clock::now();
    const auto attempted = [&] { return prepared[0] + prepared[1] + failed; };
    std::vector<uint8_t> packet;
    while (true) {
        uint32_t size = 0;
        const size_t got = fread(&size, 1, sizeof(size), file);
        if (!got && feof(file)) break;
        if (got != sizeof(size) || !size || size > packet_limit || size + sizeof(size) > file_limit - total) {
            fprintf(stderr, "invalid Vulkan record size after %zu pipelines\n", attempted());
            return 1;
        }
        total += size + sizeof(size);
        packet.resize(size);
        if (fread(packet.data(), 1, size, file) != size || (mixed && size <= sizeof(uint32_t))) {
            fprintf(stderr, "invalid Vulkan recipe after %zu pipelines\n", attempted());
            return 1;
        }
        uint32_t kind = compute_packet;
        if (mixed) {
            std::memcpy(&kind, packet.data(), sizeof(kind));
            packet.erase(packet.begin(), packet.begin() + sizeof(kind));
        }
        if (mixed && kind == device_packet) continue;  // the device state, read before the loop
        VkResult result = VK_ERROR_INITIALIZATION_FAILED;
        if (kind == compute_packet) {
            Recipe recipe;
            if (!decode(packet, recipe, legacy)) {
                fprintf(stderr, "invalid Vulkan recipe after %zu pipelines\n", attempted());
                return 1;
            }
            result = replay(context, recipe);
        } else if (kind == graphics_packet) {
            result = replay_graphics(context, packet);
        } else if (kind == synth_packet) {
            SynthGraphics synth;
            result = decode_synth(packet, synth) ? replay_synth(context, synth) : VK_ERROR_INITIALIZATION_FAILED;
        }
        if (result == VK_SUCCESS) {
            ++prepared[kind == compute_packet ? 0 : 1];
            // Each checkpoint rewrites the whole cache: save by elapsed time rather than pipeline
            // count, so large recordings do not pay quadratic writes. The first success saves at once.
            if (checkpoint && (attempted() == 1
                    || std::chrono::steady_clock::now() - last_checkpoint >= checkpoint_interval)) {
                if (!save_cache(context, checkpoint, true)) {
                    fprintf(stderr, "cannot save Vulkan replay checkpoint\n");
                    return 1;
                }
                last_checkpoint = std::chrono::steady_clock::now();
            }
        }
        else {
            ++failed;
            fprintf(stderr, "Vulkan pipeline %zu failed (%d)\n", attempted(), result);
            if (result == VK_ERROR_DEVICE_LOST) {
                lost = true;
                break;
            }
        }
    }
    if (prepared[1]) printf("Vulkan pipelines prepared: %zu compute, %zu graphics, %zu failed\n", prepared[0], prepared[1], failed);
    else printf("Vulkan compute pipelines prepared: %zu, %zu failed\n", prepared[0], failed);
    // A pipeline the driver rejects fails again on every run; keep what was built.
    // A lost device leaves the cache unreadable: the last checkpoint resumes next run.
    if (lost || !(prepared[0] + prepared[1])) return 1;
    if (checkpoint && !save_cache(context, checkpoint, true)) {
        fprintf(stderr, "cannot save Vulkan replay checkpoint\n");
        return 1;
    }
    if (save_cache(context, output)) return 0;
    fprintf(stderr, "cannot save Vulkan pipeline cache\n");
    return 1;
}
}  // namespace

int wmain(int count, wchar_t** args) {
    if (count == 4 && !wcscmp(args[1], L"--convert-unleashed")) {
        try { return convert_unleashed(args[2], args[3]); }
        catch (const std::exception& error) { fprintf(stderr, "%s\n", error.what()); return 1; }
    }
    if (count != 3 && (count != 5 || wcscmp(args[3], L"--checkpoint"))) {
        fprintf(stderr, "usage: tessera_vulkan_replay <recording> <new cache file> [--checkpoint <cache file>]\n");
        fprintf(stderr, "       tessera_vulkan_replay --convert-unleashed <inputs> <new recording>\n");
        return 1;
    }
    try {
        if (count == 5) {
            const auto temporary = std::wstring(args[4]) + L".tmp";
            if (same_path(args[4], args[1]) || same_path(args[4], args[2])
                || same_path(temporary.c_str(), args[1]) || same_path(temporary.c_str(), args[2])) {
                fprintf(stderr, "checkpoint paths must differ from the recording and output\n");
                return 1;
            }
        }
        return run(args[1], args[2], count == 5 ? args[4] : nullptr);
    } catch (const std::exception& error) {
        fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
