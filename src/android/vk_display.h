// The Android window's Vulkan side: instance, device, the surface's swapchain and its presentation.
// (docs/android_plan.md, step 3. The renderer that draws the game's frames is built on this.)
#pragma once
#include <atomic>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>

#include "common/common.h"

struct SDL_Window;

namespace android {

class VkDisplay {
public:
    // Creates the instance, the surface of `window`, the device and the swapchain. False: `error` says why.
    bool Init(SDL_Window* window, std::string& error);
    void Shutdown();

    // The window's surface goes away with the screen (home, lock, folding) and comes back later. The main thread
    // says so; the thread that draws (the renderer's) acts on it in ServiceSurface, before each frame it shows.
    void SetForeground(bool on) { foreground_.store(on, std::memory_order_release); }
    // The window has a new size (a foldable opened or closed, a split screen): the next frame makes a new swapchain.
    void WindowResized() { resized_.store(true, std::memory_order_release); }
    bool Foreground() const { return foreground_.load(std::memory_order_acquire); }
    void ServiceSurface();
    bool HasSurface() const { return swapchain_ != VK_NULL_HANDLE; }

    // The next swapchain image, signalled through `ready`. False: nothing to draw on right now.
    bool Acquire(VkSemaphore ready, u32& index, VkImage& image);
    // Shows image `index` once `rendered` is signalled.
    void Present(u32 index, VkSemaphore rendered);
    // A view of swapchain image `index` (made on first use, gone with the swapchain).
    VkImageView View(u32 index);

    VkInstance Instance() const { return instance_; }
    VkPhysicalDevice Gpu() const { return gpu_; }
    VkDevice Device() const { return device_; }
    VkQueue Queue() const { return queue_; }
    u32 QueueFamily() const { return queue_family_; }
    VkExtent2D Extent() const { return extent_; }
    VkFormat Format() const { return format_.format; }
    const VkPhysicalDeviceFeatures& Features() const { return features_; }

private:
    bool CreateSwapchain(std::string& error);
    void DestroySwapchain();
    void DropSurface();
    void SurfaceLost();
    bool RestoreSurface();
    void LogGpu();

    SDL_Window* window_ = nullptr;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkPhysicalDevice gpu_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    u32 queue_family_ = 0;
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    VkSurfaceFormatKHR format_{};
    VkExtent2D extent_{};
    std::vector<VkImage> images_;
    std::vector<VkImageView> views_;
    VkPhysicalDeviceFeatures features_{}; // the ones enabled on the device
    std::atomic<bool> foreground_{true};
    std::atomic<bool> resized_{false};
};

} // namespace android
