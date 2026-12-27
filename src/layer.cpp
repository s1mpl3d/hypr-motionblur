// Vulkan layer: optical flow motion blur applied to each swapchain image right before present.
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "shaders.h"

#define EXPORT extern "C" __attribute__((visibility("default")))
#define LOG(...) (fprintf(stderr, "motionblur: " __VA_ARGS__), fputc('\n', stderr))

namespace {

constexpr float TARGET_FPS = 60.f;
constexpr float MAX_BLUR_PX = 128.f;
constexpr float MIN_CONTRAST = 0.02f;

float envFloat(const char* name, float def) {
    const char* v = getenv(name);
    return v ? strtof(v, nullptr) : def;
}

#define INSTANCE_FUNCS(X)                      \
    X(DestroyInstance)                         \
    X(GetPhysicalDeviceMemoryProperties)       \
    X(GetPhysicalDeviceQueueFamilyProperties)  \
    X(GetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(EnumerateDeviceExtensionProperties)

#define DEVICE_FUNCS(X)          \
    X(DestroyDevice)             \
    X(GetDeviceQueue)            \
    X(GetDeviceQueue2)           \
    X(CreateSwapchainKHR)        \
    X(DestroySwapchainKHR)       \
    X(GetSwapchainImagesKHR)     \
    X(QueuePresentKHR)           \
    X(QueueSubmit)               \
    X(DeviceWaitIdle)            \
    X(CreateImage)               \
    X(DestroyImage)              \
    X(GetImageMemoryRequirements)\
    X(AllocateMemory)            \
    X(FreeMemory)                \
    X(BindImageMemory)           \
    X(CreateImageView)           \
    X(DestroyImageView)          \
    X(CreateSampler)             \
    X(DestroySampler)            \
    X(CreateShaderModule)        \
    X(DestroyShaderModule)       \
    X(CreateDescriptorSetLayout) \
    X(DestroyDescriptorSetLayout)\
    X(CreatePipelineLayout)      \
    X(DestroyPipelineLayout)     \
    X(CreateComputePipelines)    \
    X(DestroyPipeline)           \
    X(CreateDescriptorPool)      \
    X(DestroyDescriptorPool)     \
    X(AllocateDescriptorSets)    \
    X(UpdateDescriptorSets)      \
    X(CreateCommandPool)         \
    X(DestroyCommandPool)        \
    X(AllocateCommandBuffers)    \
    X(BeginCommandBuffer)        \
    X(EndCommandBuffer)          \
    X(CreateFence)               \
    X(DestroyFence)              \
    X(WaitForFences)             \
    X(ResetFences)               \
    X(CreateSemaphore)           \
    X(DestroySemaphore)          \
    X(CmdPipelineBarrier)        \
    X(CmdCopyImage)              \
    X(CmdBindPipeline)           \
    X(CmdBindDescriptorSets)     \
    X(CmdPushConstants)          \
    X(CmdDispatch)

#define DECLARE(f) PFN_vk##f f = nullptr;

struct Instance {
    VkInstance handle;
    PFN_vkGetInstanceProcAddr gipa;
    INSTANCE_FUNCS(DECLARE)
};

enum { LUMA4, LUMA16, FLOW16, FLOW4, BLUR, PASSES };

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
};

struct Frame { // one per swapchain image
    VkImage image;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore done = VK_NULL_HANDLE;
};

struct Swapchain {
    VkExtent2D extent{};
    bool swapRB = false;
    uint32_t family = VK_QUEUE_FAMILY_IGNORED;
    Image color, out, luma4[2], luma16[2], flow16, flow4;
    VkDescriptorPool descPool = VK_NULL_HANDLE;
    VkDescriptorSet sets[2][PASSES]{}; // [parity][pass]
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    std::vector<Frame> frames;
    uint64_t count = 0;
    float fps = TARGET_FPS;
    std::chrono::steady_clock::time_point last{};
};

struct Device {
    VkDevice handle;
    VkPhysicalDevice phys;
    Instance* instance;
    PFN_vkGetDeviceProcAddr gdpa;
    PFN_vkSetDeviceLoaderData setLoaderData;
    DEVICE_FUNCS(DECLARE)

    bool ready = false, broken = false;
    VkSampler linear = VK_NULL_HANDLE, nearest = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipelines[PASSES]{};
    std::unordered_map<VkQueue, uint32_t> queues;
    std::unordered_map<VkSwapchainKHR, std::unique_ptr<Swapchain>> swapchains;
};

struct Push {
    float scale, maxBlurPx, minContrast, hud;
    int32_t swapRB;
};

std::mutex g_lock;
std::unordered_map<void*, std::unique_ptr<Instance>> g_instances;
std::unordered_map<void*, std::unique_ptr<Device>> g_devices;

// dispatchable handles of the same instance/device share the loader's table pointer
template <typename T>
void* key(T handle) { return *reinterpret_cast<void**>(handle); }
Instance* instanceOf(void* k) { auto it = g_instances.find(k); return it == g_instances.end() ? nullptr : it->second.get(); }
Device* deviceOf(void* k) { auto it = g_devices.find(k); return it == g_devices.end() ? nullptr : it->second.get(); }

// ---------------- resources ----------------

bool createPipelines(Device& d) {
    if (d.ready) return true;
    if (d.broken) return false;
    d.broken = true;

    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (d.CreateSampler(d.handle, &si, nullptr, &d.linear)) return false;
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    if (d.CreateSampler(d.handle, &si, nullptr, &d.nearest)) return false;

    VkDescriptorSetLayoutBinding b[8]{};
    for (uint32_t i = 0; i < 8; i++)
        b[i] = {i, i < 7 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 8;
    li.pBindings = b;
    if (d.CreateDescriptorSetLayout(d.handle, &li, nullptr, &d.setLayout)) return false;

    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &d.setLayout;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &range;
    if (d.CreatePipelineLayout(d.handle, &pl, nullptr, &d.layout)) return false;

    const struct { const uint32_t* code; size_t size; } code[PASSES] = {
        {luma4_spv, sizeof(luma4_spv)}, {luma16_spv, sizeof(luma16_spv)}, {flow16_spv, sizeof(flow16_spv)},
        {flow4_spv, sizeof(flow4_spv)}, {blur_spv, sizeof(blur_spv)}};
    for (int i = 0; i < PASSES; i++) {
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = code[i].size;
        mi.pCode = code[i].code;
        VkShaderModule module;
        if (d.CreateShaderModule(d.handle, &mi, nullptr, &module)) return false;
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
        ci.layout = d.layout;
        VkResult r = d.CreateComputePipelines(d.handle, VK_NULL_HANDLE, 1, &ci, nullptr, &d.pipelines[i]);
        d.DestroyShaderModule(d.handle, module, nullptr);
        if (r) return false;
    }
    d.broken = false;
    d.ready = true;
    return true;
}

bool createImage(Device& d, Image& img, uint32_t w, uint32_t h, VkFormat format, VkImageUsageFlags usage) {
    img.w = std::max(1u, w);
    img.h = std::max(1u, h);
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent = {img.w, img.h, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = usage;
    if (d.CreateImage(d.handle, &ci, nullptr, &img.image)) return false;

    VkMemoryRequirements req;
    d.GetImageMemoryRequirements(d.handle, img.image, &req);
    VkPhysicalDeviceMemoryProperties props;
    d.instance->GetPhysicalDeviceMemoryProperties(d.phys, &props);
    uint32_t type = UINT32_MAX;
    for (int wantLocal = 1; wantLocal >= 0 && type == UINT32_MAX; wantLocal--)
        for (uint32_t i = 0; i < props.memoryTypeCount; i++)
            if ((req.memoryTypeBits & (1u << i)) && (!wantLocal || (props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))) {
                type = i;
                break;
            }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, type};
    if (d.AllocateMemory(d.handle, &ai, nullptr, &img.memory)) return false;
    if (d.BindImageMemory(d.handle, img.image, img.memory, 0)) return false;

    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return d.CreateImageView(d.handle, &vi, nullptr, &img.view) == VK_SUCCESS;
}

void destroySwapchainData(Device& d, Swapchain& s) {
    for (Frame& f : s.frames) {
        if (f.fence) {
            d.WaitForFences(d.handle, 1, &f.fence, VK_TRUE, UINT64_MAX);
            d.DestroyFence(d.handle, f.fence, nullptr);
        }
    }
    for (Frame& f : s.frames)
        if (f.done) d.DestroySemaphore(d.handle, f.done, nullptr);
    if (s.cmdPool) d.DestroyCommandPool(d.handle, s.cmdPool, nullptr);
    if (s.descPool) d.DestroyDescriptorPool(d.handle, s.descPool, nullptr);
    for (Image* i : {&s.color, &s.out, &s.luma4[0], &s.luma4[1], &s.luma16[0], &s.luma16[1], &s.flow16, &s.flow4}) {
        if (i->view) d.DestroyImageView(d.handle, i->view, nullptr);
        if (i->image) d.DestroyImage(d.handle, i->image, nullptr);
        if (i->memory) d.FreeMemory(d.handle, i->memory, nullptr);
    }
    s.frames.clear();
}

bool createSwapchainData(Device& d, Swapchain& s, VkSwapchainKHR handle) {
    uint32_t n = 0;
    if (d.GetSwapchainImagesKHR(d.handle, handle, &n, nullptr)) return false;
    std::vector<VkImage> images(n);
    if (d.GetSwapchainImagesKHR(d.handle, handle, &n, images.data())) return false;

    const uint32_t w = s.extent.width, h = s.extent.height;
    const VkFormat colorFormat = s.swapRB ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
    const VkImageUsageFlags work = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    bool ok = createImage(d, s.color, w, h, colorFormat, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
              createImage(d, s.out, w, h, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
              createImage(d, s.flow16, w / 16, h / 16, VK_FORMAT_R16G16B16A16_SFLOAT, work) &&
              createImage(d, s.flow4, w / 4, h / 4, VK_FORMAT_R16G16B16A16_SFLOAT, work);
    for (int i = 0; i < 2; i++)
        ok = ok && createImage(d, s.luma4[i], w / 4, h / 4, VK_FORMAT_R16G16B16A16_SFLOAT, work) &&
             createImage(d, s.luma16[i], w / 16, h / 16, VK_FORMAT_R16G16B16A16_SFLOAT, work);
    if (!ok) return false;

    VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * PASSES * 7}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * PASSES}};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.maxSets = 2 * PASSES;
    dp.poolSizeCount = 2;
    dp.pPoolSizes = sizes;
    if (d.CreateDescriptorPool(d.handle, &dp, nullptr, &s.descPool)) return false;

    for (int parity = 0; parity < 2; parity++) {
        const int cur = parity, prev = parity ^ 1;
        const Image* sampled[7] = {&s.color, &s.luma4[cur], &s.luma4[prev], &s.luma16[cur], &s.luma16[prev], &s.flow16, &s.flow4};
        const Image* target[PASSES] = {&s.luma4[cur], &s.luma16[cur], &s.flow16, &s.flow4, &s.out};
        for (int pass = 0; pass < PASSES; pass++) {
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s.descPool, 1, &d.setLayout};
            if (d.AllocateDescriptorSets(d.handle, &ai, &s.sets[parity][pass])) return false;
            VkDescriptorImageInfo info[8];
            VkWriteDescriptorSet write[8]{};
            for (int i = 0; i < 8; i++) {
                info[i] = {i == 5 ? d.nearest : d.linear, i < 7 ? sampled[i]->view : target[pass]->view, VK_IMAGE_LAYOUT_GENERAL};
                write[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                write[i].dstSet = s.sets[parity][pass];
                write[i].dstBinding = i;
                write[i].descriptorCount = 1;
                write[i].descriptorType = i < 7 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                write[i].pImageInfo = &info[i];
            }
            d.UpdateDescriptorSets(d.handle, 8, write, 0, nullptr);
        }
    }

    VkCommandPoolCreateInfo cp{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cp.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cp.queueFamilyIndex = s.family;
    if (d.CreateCommandPool(d.handle, &cp, nullptr, &s.cmdPool)) return false;

    s.frames.resize(n);
    for (uint32_t i = 0; i < n; i++) {
        Frame& f = s.frames[i];
        f.image = images[i];
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, s.cmdPool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (d.AllocateCommandBuffers(d.handle, &ai, &f.cmd) || d.setLoaderData(d.handle, f.cmd) ||
            d.CreateFence(d.handle, &fi, nullptr, &f.fence) || d.CreateSemaphore(d.handle, &si, nullptr, &f.done))
            return false;
    }
    return true;
}

// ---------------- per frame ----------------

VkImageMemoryBarrier imageBarrier(VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return b;
}

void barriers(Device& d, VkCommandBuffer cmd, std::initializer_list<VkImageMemoryBarrier> list) {
    d.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
                         (uint32_t)list.size(), list.begin());
}

void fullBarrier(Device& d, VkCommandBuffer cmd) {
    VkMemoryBarrier m{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    d.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &m, 0, nullptr, 0, nullptr);
}

bool record(Device& d, Swapchain& s, Frame& f) {
    static const float strength = envFloat("MOTIONBLUR_STRENGTH", 1.f);
    static const float hud = envFloat("MOTIONBLUR_HUD", 1.f);

    auto now = std::chrono::steady_clock::now();
    float dt = std::chrono::duration<float>(now - s.last).count();
    s.last = now;
    if (dt > 0.f && dt < 0.25f)
        s.fps = s.fps * 0.9f + (1.f / dt) * 0.1f;

    VkCommandBuffer cmd = f.cmd;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    if (d.BeginCommandBuffer(cmd, &bi)) return false;

    if (s.count == 0) // our images start UNDEFINED and then stay in GENERAL
        for (Image* i : {&s.color, &s.out, &s.luma4[0], &s.luma4[1], &s.luma16[0], &s.luma16[1], &s.flow16, &s.flow4})
            barriers(d, cmd, {imageBarrier(i->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_MEMORY_WRITE_BIT)});
    fullBarrier(d, cmd);

    VkImageCopy region{};
    region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {s.extent.width, s.extent.height, 1};

    barriers(d, cmd, {imageBarrier(f.image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT)});
    d.CmdCopyImage(cmd, f.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.color.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    fullBarrier(d, cmd);

    const int parity = s.count & 1;
    const Push push{strength * s.fps / TARGET_FPS, MAX_BLUR_PX, MIN_CONTRAST, hud, s.swapRB};
    const Image* target[PASSES] = {&s.luma4[parity], &s.luma16[parity], &s.flow16, &s.flow4, &s.out};
    for (int pass = 0; pass < PASSES; pass++) {
        // the first frame has no previous one: only fill the luma history
        if (s.count == 0 && pass >= FLOW16) break;
        d.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, d.pipelines[pass]);
        d.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, d.layout, 0, 1, &s.sets[parity][pass], 0, nullptr);
        d.CmdPushConstants(cmd, d.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
        d.CmdDispatch(cmd, (target[pass]->w + 7) / 8, (target[pass]->h + 7) / 8, 1);
        fullBarrier(d, cmd);
    }

    VkImageLayout layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    if (s.count > 0) {
        barriers(d, cmd, {imageBarrier(f.image, layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT)});
        layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        d.CmdCopyImage(cmd, s.out.image, VK_IMAGE_LAYOUT_GENERAL, f.image, layout, 1, &region);
    }
    barriers(d, cmd, {imageBarrier(f.image, layout, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_MEMORY_WRITE_BIT, 0)});
    s.count++;
    return d.EndCommandBuffer(cmd) == VK_SUCCESS;
}

// ---------------- hooks ----------------

VKAPI_ATTR VkResult VKAPI_CALL QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* info) {
    std::unique_lock lock(g_lock);
    Device* d = deviceOf(key(queue));
    auto family = d->queues.find(queue);

    std::vector<VkCommandBuffer> cmds;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore done = VK_NULL_HANDLE;
    std::vector<VkFence> used;
    for (uint32_t i = 0; i < info->swapchainCount; i++) {
        auto it = d->swapchains.find(info->pSwapchains[i]);
        if (it == d->swapchains.end() || family == d->queues.end() || it->second->family != family->second)
            continue;
        Swapchain& s = *it->second;
        Frame& f = s.frames[info->pImageIndices[i]];
        d->WaitForFences(d->handle, 1, &f.fence, VK_TRUE, UINT64_MAX);
        if (!record(*d, s, f))
            continue;
        cmds.push_back(f.cmd);
        used.push_back(f.fence);
        if (!done) done = f.done;
    }

    VkPresentInfoKHR present = *info;
    if (!cmds.empty()) {
        // a single submit signals a single fence; the other frames get empty submits after it
        fence = used[0];
        d->ResetFences(d->handle, (uint32_t)used.size(), used.data());
        std::vector<VkPipelineStageFlags> stages(info->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.waitSemaphoreCount = info->waitSemaphoreCount;
        submit.pWaitSemaphores = info->pWaitSemaphores;
        submit.pWaitDstStageMask = stages.data();
        submit.commandBufferCount = (uint32_t)cmds.size();
        submit.pCommandBuffers = cmds.data();
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &done;
        VkResult r = d->QueueSubmit(queue, 1, &submit, fence);
        if (r != VK_SUCCESS)
            return r;
        for (size_t i = 1; i < used.size(); i++)
            d->QueueSubmit(queue, 0, nullptr, used[i]);
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &done;
    }
    auto next = d->QueuePresentKHR;
    lock.unlock();
    return next(queue, &present);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* info, const VkAllocationCallbacks* alloc,
                                                  VkSwapchainKHR* out) {
    std::unique_lock lock(g_lock);
    Device& d = *deviceOf(key(device));

    bool supported = true, swapRB = false;
    switch (info->imageFormat) {
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB: swapRB = true; break;
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB: break;
        default: supported = false; LOG("unsupported swapchain format %d, disabled", info->imageFormat);
    }
    const VkImageUsageFlags extra = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkSurfaceCapabilitiesKHR caps{};
    if (supported && (info->imageArrayLayers != 1 || d.instance->GetPhysicalDeviceSurfaceCapabilitiesKHR(d.phys, info->surface, &caps) ||
                      (caps.supportedUsageFlags & extra) != extra)) {
        supported = false;
        LOG("surface can't be copied from/to, disabled");
    }

    // pick a family the app uses that can run compute (graphics queues can)
    uint32_t count = 0;
    d.instance->GetPhysicalDeviceQueueFamilyProperties(d.phys, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    d.instance->GetPhysicalDeviceQueueFamilyProperties(d.phys, &count, families.data());
    uint32_t family = VK_QUEUE_FAMILY_IGNORED;
    for (auto& [q, f] : d.queues)
        if (families[f].queueFlags & VK_QUEUE_COMPUTE_BIT) {
            family = f;
            if (families[f].queueFlags & VK_QUEUE_GRAPHICS_BIT) break;
        }
    supported = supported && family != VK_QUEUE_FAMILY_IGNORED && createPipelines(d);

    VkSwapchainCreateInfoKHR ci = *info;
    if (supported) ci.imageUsage |= extra;
    VkResult r = d.CreateSwapchainKHR(device, &ci, alloc, out);
    if (r != VK_SUCCESS || !supported)
        return r;

    auto s = std::make_unique<Swapchain>();
    s->extent = info->imageExtent;
    s->swapRB = swapRB;
    s->family = family;
    if (createSwapchainData(d, *s, *out)) {
        LOG("active on %ux%u", s->extent.width, s->extent.height);
        d.swapchains[*out] = std::move(s);
    } else {
        LOG("failed to create resources, disabled");
        destroySwapchainData(d, *s);
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL DestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* alloc) {
    std::unique_lock lock(g_lock);
    Device& d = *deviceOf(key(device));
    auto it = d.swapchains.find(swapchain);
    if (it != d.swapchains.end()) {
        // presentation may still be waiting on our semaphores
        d.DeviceWaitIdle(device);
        destroySwapchainData(d, *it->second);
        d.swapchains.erase(it);
    }
    d.DestroySwapchainKHR(device, swapchain, alloc);
}

VKAPI_ATTR void VKAPI_CALL GetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* queue) {
    std::unique_lock lock(g_lock);
    Device& d = *deviceOf(key(device));
    d.GetDeviceQueue(device, family, index, queue);
    if (*queue) d.queues[*queue] = family;
}

VKAPI_ATTR void VKAPI_CALL GetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* info, VkQueue* queue) {
    std::unique_lock lock(g_lock);
    Device& d = *deviceOf(key(device));
    d.GetDeviceQueue2(device, info, queue);
    if (*queue) d.queues[*queue] = info->queueFamilyIndex;
}

template <typename Info, typename Chain>
Chain* findChain(const Info* info, VkStructureType type, VkLayerFunction function) {
    auto* c = (Chain*)info->pNext;
    while (c && !(c->sType == type && c->function == function))
        c = (Chain*)c->pNext;
    return c;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks* alloc, VkInstance* out) {
    auto* chain = findChain<VkInstanceCreateInfo, VkLayerInstanceCreateInfo>(info, VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO, VK_LAYER_LINK_INFO);
    if (!chain) return VK_ERROR_INITIALIZATION_FAILED;
    auto gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
    auto create = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    VkResult r = create(info, alloc, out);
    if (r != VK_SUCCESS) return r;

    auto i = std::make_unique<Instance>();
    i->handle = *out;
    i->gipa = gipa;
#define LOAD(f) i->f = (PFN_vk##f)gipa(*out, "vk" #f);
    INSTANCE_FUNCS(LOAD)
#undef LOAD
    std::unique_lock lock(g_lock);
    g_instances[key(*out)] = std::move(i);
    return r;
}

VKAPI_ATTR void VKAPI_CALL DestroyInstance(VkInstance instance, const VkAllocationCallbacks* alloc) {
    if (!instance) return;
    std::unique_lock lock(g_lock);
    void* k = key(instance);
    instanceOf(k)->DestroyInstance(instance, alloc);
    g_instances.erase(k);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo* info, const VkAllocationCallbacks* alloc, VkDevice* out) {
    auto* chain = findChain<VkDeviceCreateInfo, VkLayerDeviceCreateInfo>(info, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO, VK_LAYER_LINK_INFO);
    auto* callback = findChain<VkDeviceCreateInfo, VkLayerDeviceCreateInfo>(info, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO, VK_LOADER_DATA_CALLBACK);
    if (!chain || !callback) return VK_ERROR_INITIALIZATION_FAILED;
    auto gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    auto gdpa = chain->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;

    Instance* instance;
    {
        std::unique_lock lock(g_lock);
        instance = instanceOf(key(phys));
    }
    auto create = (PFN_vkCreateDevice)gipa(instance->handle, "vkCreateDevice");
    VkResult r = create(phys, info, alloc, out);
    if (r != VK_SUCCESS) return r;

    auto d = std::make_unique<Device>();
    d->handle = *out;
    d->phys = phys;
    d->instance = instance;
    d->gdpa = gdpa;
    d->setLoaderData = callback->u.pfnSetDeviceLoaderData;
#define LOAD(f) d->f = (PFN_vk##f)gdpa(*out, "vk" #f);
    DEVICE_FUNCS(LOAD)
#undef LOAD
    std::unique_lock lock(g_lock);
    g_devices[key(*out)] = std::move(d);
    return r;
}

VKAPI_ATTR void VKAPI_CALL DestroyDevice(VkDevice device, const VkAllocationCallbacks* alloc) {
    if (!device) return;
    std::unique_lock lock(g_lock);
    void* k = key(device);
    Device& d = *deviceOf(k);
    d.DeviceWaitIdle(device);
    for (auto& [h, s] : d.swapchains) destroySwapchainData(d, *s);
    for (VkPipeline p : d.pipelines)
        if (p) d.DestroyPipeline(device, p, nullptr);
    if (d.layout) d.DestroyPipelineLayout(device, d.layout, nullptr);
    if (d.setLayout) d.DestroyDescriptorSetLayout(device, d.setLayout, nullptr);
    if (d.linear) d.DestroySampler(device, d.linear, nullptr);
    if (d.nearest) d.DestroySampler(device, d.nearest, nullptr);
    d.DestroyDevice(device, alloc);
    g_devices.erase(k);
}

PFN_vkVoidFunction deviceHook(const char* name) {
#define HOOK(f) if (!strcmp(name, "vk" #f)) return (PFN_vkVoidFunction)f;
    HOOK(DestroyDevice)
    HOOK(GetDeviceQueue)
    HOOK(GetDeviceQueue2)
    HOOK(CreateSwapchainKHR)
    HOOK(DestroySwapchainKHR)
    HOOK(QueuePresentKHR)
    return nullptr;
}

} // namespace

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL MotionBlur_GetDeviceProcAddr(VkDevice device, const char* name) {
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)MotionBlur_GetDeviceProcAddr;
    PFN_vkGetDeviceProcAddr next;
    {
        std::unique_lock lock(g_lock);
        next = deviceOf(key(device))->gdpa;
    }
    PFN_vkVoidFunction real = next(device, name);
    PFN_vkVoidFunction hook = deviceHook(name);
    return real && hook ? hook : real;
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL MotionBlur_GetInstanceProcAddr(VkInstance instance, const char* name) {
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)MotionBlur_GetInstanceProcAddr;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)MotionBlur_GetDeviceProcAddr;
    HOOK(CreateInstance)
    HOOK(DestroyInstance)
    HOOK(CreateDevice)
    if (PFN_vkVoidFunction hook = deviceHook(name)) return hook;
    if (!instance) return nullptr;
    PFN_vkGetInstanceProcAddr next;
    {
        std::unique_lock lock(g_lock);
        next = instanceOf(key(instance))->gipa;
    }
    return next(instance, name);
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* v) {
    v->loaderLayerInterfaceVersion = std::min(v->loaderLayerInterfaceVersion, 2u);
    v->pfnGetInstanceProcAddr = MotionBlur_GetInstanceProcAddr;
    v->pfnGetDeviceProcAddr = MotionBlur_GetDeviceProcAddr;
    v->pfnGetPhysicalDeviceProcAddr = nullptr;
    return VK_SUCCESS;
}
