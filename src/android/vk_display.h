// The Android window's Vulkan side: instance, device, the surface's swapchain and its presentation.
// (docs/android_plan.md, step 3. The renderer that draws the game's frames is built on this.)
#pragma once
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

    // The window's surface went away (the app left the screen, the phone was folded) / is there again.
    void DropSurface();
    bool RestoreSurface();
    bool HasSurface() const { return swapchain_ != VK_NULL_HANDLE; }

    // One frame: the next swapchain image cleared to `rgba`, then shown. Rebuilds the swapchain when the surface
    // changed size. False when there is no surface to draw on right now.
    bool PresentClear(const float rgba[4]);

    VkInstance Instance() const { return instance_; }
    VkPhysicalDevice Gpu() const { return gpu_; }
    VkDevice Device() const { return device_; }
    VkQueue Queue() const { return queue_; }
    u32 QueueFamily() const { return queue_family_; }
    VkExtent2D Extent() const { return extent_; }
    VkFormat Format() const { return format_.format; }

private:
    bool CreateSwapchain(std::string& error);
    void DestroySwapchain();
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
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkSemaphore acquired_ = VK_NULL_HANDLE, rendered_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
};

} // namespace android
