// Presents a moving pattern on a headless swapchain and checks what the layer did to it.
#include <vulkan/vulkan.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#define VK(x) do { VkResult r_ = (x); if (r_ < 0) { printf("FAIL %s -> %d\n", #x, r_); exit(1); } } while (0)

constexpr uint32_t W = 640, H = 360, STEP = 8, FRAMES = 30;

static bool isHud(uint32_t x, uint32_t y) { return x >= 32 && x < 192 && y >= 32 && y < 112; }

// reddish noise scrolling right by STEP px per frame, with a static greyish box on top
static void pattern(uint8_t* out, uint32_t frame, bool bgra) {
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            const bool hud = isHud(x, y);
            const uint32_t sx = hud ? x : x + 100000 - frame * STEP;
            const uint32_t salt = hud ? 7u : 0u;
            auto noise = [&](uint32_t cell) {
                uint32_t n = (sx / cell) * 374761393u + (y / cell) * 668265263u + cell + salt;
                n = (n ^ (n >> 13)) * 1274126177u;
                return n >> 24;
            };
            // detail at several sizes, like a real scene: pure fine noise vanishes in the 1/16 level
            const uint8_t v = (noise(48) * 2 + noise(16) + noise(6)) / 4;
            const uint8_t r = hud ? v : 100 + v / 2 + v / 8, g = hud ? v : v / 2, b = hud ? v : v / 8;
            uint8_t* p = out + (y * W + x) * 4;
            p[0] = bgra ? b : r; p[1] = g; p[2] = bgra ? r : b; p[3] = 255;
        }
}

int main(int argc, char** argv) {
    const bool bgra = !(argc > 1 && !strcmp(argv[1], "rgba"));
    const VkFormat format = bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;

    const char* iext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME};
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = iext;
    VkInstance inst;
    VK(vkCreateInstance(&ici, nullptr, &inst));

    uint32_t n = 1;
    VkPhysicalDevice phys;
    VK(vkEnumeratePhysicalDevices(inst, &n, &phys));

    float prio = 1;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &prio};
    const char* dext[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = dext;
    VkDevice dev;
    VK(vkCreateDevice(phys, &dci, nullptr, &dev));
    VkQueue queue;
    vkGetDeviceQueue(dev, 0, 0, &queue);

    VkHeadlessSurfaceCreateInfoEXT hci{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
    auto createSurface = (PFN_vkCreateHeadlessSurfaceEXT)vkGetInstanceProcAddr(inst, "vkCreateHeadlessSurfaceEXT");
    VkSurfaceKHR surface;
    VK(createSurface(inst, &hci, nullptr, &surface));
    VkBool32 ok;
    VK(vkGetPhysicalDeviceSurfaceSupportKHR(phys, 0, surface, &ok));

    VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    sci.surface = surface;
    sci.minImageCount = 4;
    sci.imageFormat = format;
    sci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    sci.imageExtent = {W, H};
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    sci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    VkSwapchainKHR chain;
    VK(vkCreateSwapchainKHR(dev, &sci, nullptr, &chain));
    VK(vkGetSwapchainImagesKHR(dev, chain, &n, nullptr));
    std::vector<VkImage> images(n);
    VK(vkGetSwapchainImagesKHR(dev, chain, &n, images.data()));

    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = W * H * 4;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buf;
    VK(vkCreateBuffer(dev, &bci, nullptr, &buf));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, buf, &req);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    uint32_t type = 0;
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    while (!(req.memoryTypeBits & (1u << type)) || (mp.memoryTypes[type].propertyFlags & host) != host) type++;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, type};
    VkDeviceMemory mem;
    VK(vkAllocateMemory(dev, &mai, nullptr, &mem));
    VK(vkBindBufferMemory(dev, buf, mem, 0));
    uint8_t* map;
    VK(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void**)&map));

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
    VkCommandPool pool;
    VK(vkCreateCommandPool(dev, &pci, nullptr, &pool));
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cmd;
    VK(vkAllocateCommandBuffers(dev, &cai, &cmd));
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    VK(vkCreateFence(dev, &fci, nullptr, &fence));
    VkSemaphoreCreateInfo seci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    std::vector<VkSemaphore> rendered(n);
    for (auto& s : rendered) VK(vkCreateSemaphore(dev, &seci, nullptr, &s));

    auto barrier = [&](VkImage img, VkImageLayout from, VkImageLayout to) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    };
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {W, H, 1};
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};

    auto acquire = [&] {
        uint32_t index;
        VK(vkAcquireNextImageKHR(dev, chain, UINT64_MAX, VK_NULL_HANDLE, fence, &index));
        VK(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
        VK(vkResetFences(dev, 1, &fence));
        return index;
    };

    std::vector<uint32_t> frameOf(n, 0);
    for (uint32_t frame = 0; frame < FRAMES; frame++) {
        const uint32_t i = acquire();
        frameOf[i] = frame;
        pattern(map, frame, bgra);
        VK(vkBeginCommandBuffer(cmd, &begin));
        barrier(images[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdCopyBufferToImage(cmd, buf, images[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        barrier(images[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        VK(vkEndCommandBuffer(cmd));
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &rendered[i];
        VK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
        VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &rendered[i];
        present.swapchainCount = 1;
        present.pSwapchains = &chain;
        present.pImageIndices = &i;
        VK(vkQueuePresentKHR(queue, &present));
        VK(vkQueueWaitIdle(queue));
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }

    // read back an already presented image (its contents survive as long as we don't discard the layout)
    const uint32_t i = acquire();
    VK(vkBeginCommandBuffer(cmd, &begin));
    barrier(images[i], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkCmdCopyImageToBuffer(cmd, images[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &region);
    VK(vkEndCommandBuffer(cmd));
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    VK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
    VK(vkQueueWaitIdle(queue));

    std::vector<uint8_t> in(W * H * 4);
    pattern(in.data(), frameOf[i], bgra);

    // mean |horizontal gradient| drops with horizontal blur
    double gradIn = 0, gradOut = 0, vertIn = 0, vertOut = 0, mean[3][2] = {};
    int hudDiff = 0, count = 0;
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            const uint32_t o = (y * W + x) * 4;
            if (isHud(x, y)) {
                if (x > 40 && x < 184 && y > 40 && y < 104)
                    for (int c = 0; c < 3; c++) hudDiff = std::max(hudDiff, std::abs(map[o + c] - in[o + c]));
                continue;
            }
            if (x < 32 || x >= W - 32 || y >= H - 16 || (x < 232 && y < 152)) continue;
            for (int c = 0; c < 3; c++) {
                gradIn += std::abs(in[o + c] - in[o + 4 + c]);
                gradOut += std::abs(map[o + c] - map[o + 4 + c]);
                vertIn += std::abs(in[o + c] - in[o + W * 4 + c]);
                vertOut += std::abs(map[o + c] - map[o + W * 4 + c]);
                mean[c][0] += in[o + c];
                mean[c][1] += map[o + c];
            }
            count++;
        }
    printf("%s: frame %u, horizontal gradient %.1f -> %.1f, vertical %.1f -> %.1f, hud max diff %d, channel means %.0f/%.0f/%.0f -> %.0f/%.0f/%.0f\n", bgra ? "bgra" : "rgba", frameOf[i],
           gradIn / count, gradOut / count, vertIn / count, vertOut / count, hudDiff, mean[0][0] / count, mean[1][0] / count, mean[2][0] / count, mean[0][1] / count, mean[1][1] / count,
           mean[2][1] / count);

    // the motion is horizontal, so vertical detail has to survive much better than horizontal
    bool pass = gradOut < gradIn * 0.8 && vertOut / vertIn > gradOut / gradIn + 0.1 && hudDiff <= 2;
    for (int c = 0; c < 3; c++) pass = pass && std::abs(mean[c][0] - mean[c][1]) / count < 8;

    VK(vkDeviceWaitIdle(dev));
    for (auto s : rendered) vkDestroySemaphore(dev, s, nullptr);
    vkDestroyFence(dev, fence, nullptr);
    vkDestroyCommandPool(dev, pool, nullptr);
    vkDestroyBuffer(dev, buf, nullptr);
    vkFreeMemory(dev, mem, nullptr);
    vkDestroySwapchainKHR(dev, chain, nullptr);
    vkDestroyDevice(dev, nullptr);
    vkDestroySurfaceKHR(inst, surface, nullptr);
    vkDestroyInstance(inst, nullptr);
    puts(pass ? "PASS" : "FAIL");
    return !pass;
}
