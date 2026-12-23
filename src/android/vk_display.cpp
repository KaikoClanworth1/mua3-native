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
    app.apiVersion = VK_API_VERSION_1_3;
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

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(gpu_, &props);
    if (props.apiVersion < VK_API_VERSION_1_3) {
        error = fmt::format("this phone's graphics driver has Vulkan {}.{}; the game needs 1.3", VK_VERSION_MAJOR(props.apiVersion),
                            VK_VERSION_MINOR(props.apiVersion));
        return false;
    }
    // What the renderer uses, where the GPU has it.
    VkPhysicalDeviceFeatures has{};
    vkGetPhysicalDeviceFeatures(gpu_, &has);
    features_.independentBlend = has.independentBlend;
    features_.samplerAnisotropy = has.samplerAnisotropy;
    features_.depthBiasClamp = has.depthBiasClamp;
    features_.depthClamp = has.depthClamp;
    features_.textureCompressionBC = has.textureCompressionBC;
    features_.textureCompressionASTC_LDR = has.textureCompressionASTC_LDR;
    features_.robustBufferAccess = has.robustBufferAccess;
    features_.imageCubeArray = has.imageCubeArray;
    features_.dualSrcBlend = has.dualSrcBlend;
    features_.fragmentStoresAndAtomics = has.fragmentStoresAndAtomics;
    features_.vertexPipelineStoresAndAtomics = has.vertexPipelineStoresAndAtomics;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.samplerMirrorClampToEdge = VK_TRUE;
    f12.pNext = &f13;
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.features = features_;
    f2.pNext = &f12;

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queue_family_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    const char* dev_exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &f2;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = dev_exts;
    if (const VkResult r = vkCreateDevice(gpu_, &dci, nullptr, &device_); r != VK_SUCCESS) {
        error = fmt::format("vkCreateDevice failed ({})", int(r));
        return false;
    }
    vkGetDeviceQueue(device_, queue_family_, 0, &queue_);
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
    for (VkImageView v : views_)
        if (v)
            vkDestroyImageView(device_, v, nullptr);
    views_.clear();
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

// The window went away under the GPU thread, before the main thread has read "going to the background" from its
// event queue. Until the main thread says the app is back (SetForeground(true), sent once the new surface exists),
// there is no window to make a surface from: SDL_Vulkan_CreateSurface would hand a null window to the loader.
void VkDisplay::SurfaceLost() {
    foreground_.store(false, std::memory_order_release);
    DropSurface();
}

bool VkDisplay::RestoreSurface() {
    if (swapchain_)
        return true;
    if (!surface_ && !SDL_GetPointerProperty(SDL_GetWindowProperties(window_), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr))
        return false; // (no native window yet)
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

void VkDisplay::ServiceSurface() {
    const bool fg = foreground_.load(std::memory_order_acquire);
    if (!fg && surface_) {
        DropSurface();
    } else if (fg) {
        if (resized_.exchange(false, std::memory_order_acq_rel) && swapchain_) {
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(window_, &w, &h);
            if (u32(w) != extent_.width || u32(h) != extent_.height)
                DestroySwapchain();
        }
        if (!swapchain_)
            RestoreSurface();
    }
}

bool VkDisplay::Acquire(VkSemaphore ready, u32& index, VkImage& image) {
    if (!swapchain_)
        return false;
    const VkResult r = vkAcquireNextImageKHR(device_, swapchain_, 1'000'000'000ull, ready, VK_NULL_HANDLE, &index);
    if (r == VK_ERROR_SURFACE_LOST_KHR) {
        SurfaceLost();
        return false;
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { // out of date, or no image within a second
        if (r == VK_ERROR_OUT_OF_DATE_KHR)
            DestroySwapchain();
        return false;
    }
    image = images_[index];
    return true;
}

VkImageView VkDisplay::View(u32 index) {
    if (views_.size() < images_.size())
        views_.resize(images_.size(), VK_NULL_HANDLE);
    if (index >= views_.size())
        return VK_NULL_HANDLE;
    if (!views_[index]) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = images_[index];
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format_.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCreateImageView(device_, &vi, nullptr, &views_[index]);
    }
    return views_[index];
}

void VkDisplay::Present(u32 index, VkSemaphore rendered) {
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &rendered;
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &index;
    const VkResult r = vkQueuePresentKHR(queue_, &pi);
    if (r == VK_ERROR_SURFACE_LOST_KHR)
        SurfaceLost();
    else if (r == VK_ERROR_OUT_OF_DATE_KHR) // (not on "suboptimal": that is every frame while the compositor rotates for us)
        DestroySwapchain();
}

void VkDisplay::Shutdown() {
    DropSurface();
    if (device_)
        vkDestroyDevice(device_, nullptr);
    if (instance_)
        vkDestroyInstance(instance_, nullptr);
    device_ = VK_NULL_HANDLE;
    instance_ = VK_NULL_HANDLE;
}

} // namespace android
