#include "android/vk_display.h"

#include <algorithm>

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

namespace android {

namespace {
const char* TypeName(VkPhysicalDeviceType t) {
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "integrated";
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "discrete";
    case VK_PHYSICAL_DEVICE_TYPE_CPU: return "software";
    default: return "other";
    }
}
} // namespace

bool VkDisplay::Init(SDL_Window* window, std::string& error) {
    window_ = window;
    Uint32 ext_count = 0;
    const char* const* exts = SDL_Vulkan_GetInstanceExtensions(&ext_count);
    if (!exts) {
        error = fmt::format("SDL has no Vulkan support here: {}", SDL_GetError());
        return false;
    }
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "MUA3 Native";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = ext_count;
    ici.ppEnabledExtensionNames = exts;
    if (const VkResult r = vkCreateInstance(&ici, nullptr, &instance_); r != VK_SUCCESS) {
        error = fmt::format("vkCreateInstance failed ({})", int(r));
        return false;
    }
    if (!SDL_Vulkan_CreateSurface(window_, instance_, nullptr, &surface_)) {
        error = fmt::format("no Vulkan surface for the window: {}", SDL_GetError());
        return false;
    }

    u32 n = 0;
    vkEnumeratePhysicalDevices(instance_, &n, nullptr);
    std::vector<VkPhysicalDevice> gpus(n);
    vkEnumeratePhysicalDevices(instance_, &n, gpus.data());
    for (VkPhysicalDevice g : gpus) {
        u32 qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(g, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(g, &qn, qs.data());
        for (u32 i = 0; i < qn; i++) {
            VkBool32 present = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(g, i, surface_, &present);
            if (present && (qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
                gpu_ = g;
                queue_family_ = i;
                break;
            }
        }
        if (gpu_)
            break;
    }
    if (!gpu_) {
        error = "no Vulkan device that can draw to the screen";
        return false;
    }
    LogGpu();

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queue_family_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    const char* dev_exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = dev_exts;
    if (const VkResult r = vkCreateDevice(gpu_, &dci, nullptr, &device_); r != VK_SUCCESS) {
        error = fmt::format("vkCreateDevice failed ({})", int(r));
        return false;
    }
    vkGetDeviceQueue(device_, queue_family_, 0, &queue_);

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = queue_family_;
    vkCreateCommandPool(device_, &pci, nullptr, &pool_);
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool_;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    vkAllocateCommandBuffers(device_, &cai, &cmd_);
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    vkCreateSemaphore(device_, &sci, nullptr, &acquired_);
    vkCreateSemaphore(device_, &sci, nullptr, &rendered_);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    vkCreateFence(device_, &fci, nullptr, &fence_);
    return CreateSwapchain(error);
}

// The GPU report: what the renderer's choices depend on, in every log from the first build.
void VkDisplay::LogGpu() {
    VkPhysicalDeviceProperties p{};
    vkGetPhysicalDeviceProperties(gpu_, &p);
    VkPhysicalDeviceFeatures f{};
    vkGetPhysicalDeviceFeatures(gpu_, &f);
    LOG_INFO("Vulkan", "GPU: {} ({}), Vulkan {}.{}.{}, driver {:#x}, vendor {:#x}", p.deviceName, TypeName(p.deviceType),
             VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion), VK_VERSION_PATCH(p.apiVersion), p.driverVersion,
             p.vendorID);
    LOG_INFO("Vulkan", "features: BC textures {}, ASTC {}, ETC2 {}, geometry shaders {}, tessellation {}, independent blend {}, "
                       "depth clamp {}, depth bias clamp {}, dual-source blend {}, anisotropy {}, multi-draw indirect {}, "
                       "64-bit shader integers {}, image-cube arrays {}, fragment stores and atomics {}, vertex stores and atomics {}",
             f.textureCompressionBC, f.textureCompressionASTC_LDR, f.textureCompressionETC2, f.geometryShader, f.tessellationShader,
             f.independentBlend, f.depthClamp, f.depthBiasClamp, f.dualSrcBlend, f.samplerAnisotropy, f.multiDrawIndirect,
             f.shaderInt64, f.imageCubeArray, f.fragmentStoresAndAtomics, f.vertexPipelineStoresAndAtomics);
    const auto& l = p.limits;
    LOG_INFO("Vulkan", "limits: 2D textures {}, uniform buffer range {}, storage buffer range {}, per-stage samplers {}, "
                       "uniform buffers {}, storage buffers {}, colour attachments {}, uniform offset alignment {}, storage "
                       "offset alignment {}, push constants {}",
             l.maxImageDimension2D, l.maxUniformBufferRange, l.maxStorageBufferRange, l.maxPerStageDescriptorSamplers,
             l.maxPerStageDescriptorUniformBuffers, l.maxPerStageDescriptorStorageBuffers, l.maxColorAttachments,
             l.minUniformBufferOffsetAlignment, l.minStorageBufferOffsetAlignment, l.maxPushConstantsSize);
    VkPhysicalDeviceMemoryProperties m{};
    vkGetPhysicalDeviceMemoryProperties(gpu_, &m);
    std::string heaps;
    for (u32 i = 0; i < m.memoryHeapCount; i++)
        heaps += fmt::format(" {} MB{}", m.memoryHeaps[i].size >> 20, (m.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? " (device)" : "");
    LOG_INFO("Vulkan", "memory heaps:{}", heaps);
    u32 n = 0;
    vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> exts(n);
    vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &n, exts.data());
    std::string names;
    for (auto& e : exts)
        names += std::string(" ") + e.extensionName;
    LOG_INFO("Vulkan", "{} device extensions:{}", n, names);
}

bool VkDisplay::CreateSwapchain(std::string& error) {
    VkSurfaceCapabilitiesKHR caps{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu_, surface_, &caps) != VK_SUCCESS) {
        error = "the surface is gone";
        return false;
    }
    u32 n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(gpu_, surface_, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(n);
    vkGetPhysicalDeviceSurfaceFormatsKHR(gpu_, surface_, &n, formats.data());
    if (formats.empty()) {
        error = "the surface has no formats";
        return false;
    }
    format_ = formats[0];
    for (auto& f : formats)
        if (f.format == VK_FORMAT_R8G8B8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
            format_ = f;
    extent_ = caps.currentExtent;
    if (extent_.width == 0xFFFFFFFFu) {
        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(window_, &w, &h);
        extent_ = {u32(std::max(w, 1)), u32(std::max(h, 1))};
    }
    if (!extent_.width || !extent_.height) {
        error = "the surface has no size";
        return false;
    }
    VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    sci.surface = surface_;
    sci.minImageCount = std::max<u32>(caps.minImageCount, 3);
    if (caps.maxImageCount)
        sci.minImageCount = std::min(sci.minImageCount, caps.maxImageCount);
    sci.imageFormat = format_.format;
    sci.imageColorSpace = format_.colorSpace;
    sci.imageExtent = extent_;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    // The window is fixed to landscape: let the compositor do any rotation (identity where it is allowed).
    sci.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                                                                                          : caps.currentTransform;
    sci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                                                                                            : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    sci.clipped = VK_TRUE;
    if (const VkResult r = vkCreateSwapchainKHR(device_, &sci, nullptr, &swapchain_); r != VK_SUCCESS) {
        swapchain_ = VK_NULL_HANDLE;
        error = fmt::format("vkCreateSwapchainKHR failed ({})", int(r));
        return false;
    }
    vkGetSwapchainImagesKHR(device_, swapchain_, &n, nullptr);
    images_.resize(n);
    vkGetSwapchainImagesKHR(device_, swapchain_, &n, images_.data());
    LOG_INFO("Vulkan", "swapchain {}x{}, {} images, format {}, transform {:#x}", extent_.width, extent_.height, n, int(format_.format),
             u32(caps.currentTransform));
    return true;
}

void VkDisplay::DestroySwapchain() {
    if (!device_)
        return;
    vkDeviceWaitIdle(device_);
    if (swapchain_)
        vkDestroySwapchainKHR(device_, swapchain_, nullptr);
    swapchain_ = VK_NULL_HANDLE;
    images_.clear();
}

void VkDisplay::DropSurface() {
    DestroySwapchain();
    if (surface_)
        vkDestroySurfaceKHR(instance_, surface_, nullptr);
    surface_ = VK_NULL_HANDLE;
}

bool VkDisplay::RestoreSurface() {
    if (swapchain_)
        return true;
    if (!surface_ && !SDL_Vulkan_CreateSurface(window_, instance_, nullptr, &surface_)) {
        surface_ = VK_NULL_HANDLE;
        return false;
    }
    std::string error;
    if (!CreateSwapchain(error)) {
        LOG_WARN("Vulkan", "no swapchain yet: {}", error);
        return false;
    }
    return true;
}

bool VkDisplay::PresentClear(const float rgba[4]) {
    if (!swapchain_ && !RestoreSurface())
        return false;
    vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
    u32 index = 0;
    VkResult r = vkAcquireNextImageKHR(device_, swapchain_, UINT64_MAX, acquired_, VK_NULL_HANDLE, &index);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR) {
        if (r == VK_ERROR_SURFACE_LOST_KHR)
            DropSurface();
        else
            DestroySwapchain();
        return false;
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR)
        return false;
    vkResetFences(device_, 1, &fence_);
    vkResetCommandBuffer(cmd_, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd_, &bi);
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = images_[index];
    b.subresourceRange = range;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkClearColorValue color{{rgba[0], rgba[1], rgba[2], rgba[3]}};
    vkCmdClearColorImage(cmd_, images_[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = 0;
    vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    vkEndCommandBuffer(cmd_);
    const VkPipelineStageFlags wait = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &acquired_;
    si.pWaitDstStageMask = &wait;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd_;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &rendered_;
    vkQueueSubmit(queue_, 1, &si, fence_);
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &rendered_;
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &index;
    r = vkQueuePresentKHR(queue_, &pi);
    if (r == VK_ERROR_SURFACE_LOST_KHR)
        DropSurface();
    else if (r == VK_ERROR_OUT_OF_DATE_KHR) // (not on "suboptimal": that is every frame while the compositor rotates for us)
        DestroySwapchain();
    return true;
}

void VkDisplay::Shutdown() {
    DropSurface();
    if (device_) {
        vkDestroyFence(device_, fence_, nullptr);
        vkDestroySemaphore(device_, acquired_, nullptr);
        vkDestroySemaphore(device_, rendered_, nullptr);
        vkDestroyCommandPool(device_, pool_, nullptr);
        vkDestroyDevice(device_, nullptr);
    }
    if (instance_)
        vkDestroyInstance(instance_, nullptr);
    device_ = VK_NULL_HANDLE;
    instance_ = VK_NULL_HANDLE;
}

} // namespace android
