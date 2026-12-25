// The window's Vulkan side, for every platform: instance, the graphics card choice, device, the surface's swapchain
// and its presentation. The renderer (renderer_vk.cpp) draws the game's frames on this.
//
// Platform differences live here behind small checks: how the Vulkan library is found (Windows: vulkan-1.dll, loaded
// only when this renderer is chosen), which card is picked on a PC with two, the swapchain's rotation and the
// surface that comes and goes on a phone.
#pragma once
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

#include "gpu/vulkan/vk_api.h"

#include "common/common.h"

struct SDL_Window;

namespace gpu {

class VkDisplay {
public:
    // True when this PC has a Vulkan library at all (always on Android). Nothing else here may be called without it.
    static bool LibraryPresent();

    // Creates the instance, the surface of `window`, the device and the swapchain. False: `error` says why.
    // `entry`: another Vulkan library's vkGetInstanceProcAddr to use in place of the system's (a phone's replacement
    // graphics driver); every Vulkan call then goes through it, and on Android the surface is made from the native
    // window directly. After a failure Shutdown() leaves nothing behind and Init may be called again without it.
    bool Init(SDL_Window* window, std::string& error, PFN_vkGetInstanceProcAddr entry = nullptr);
    void Shutdown();

    // The window's surface goes away with the screen (home, lock, folding) and comes back later. The main thread
    // says so; the thread that draws (the renderer's) acts on it in ServiceSurface, before each frame it shows.
    void SetForeground(bool on) { foreground_.store(on, std::memory_order_release); }
    // The main thread saw the window change size: the swapchain is made again before the next frame.
    void NoteResize() { resized_.store(true, std::memory_order_release); }
    void WindowResized() { NoteResize(); }
    bool Foreground() const { return foreground_.load(std::memory_order_acquire); }
    // Waits for the display (FIFO) or shows frames at once. Takes effect with the next swapchain (any thread).
    void SetVsync(bool on) {
        if (vsync_.exchange(on) != on)
            resized_.store(true, std::memory_order_release);
    }
    void ServiceSurface();
    bool HasSurface() const { return swapchain_ != VK_NULL_HANDLE; }

    // The next swapchain image, signalled through `ready`. False: nothing to draw on right now.
    bool Acquire(VkSemaphore ready, u32& index, VkImage& image);
    // Shows image `index` once `rendered` is signalled.
    void Present(u32 index, VkSemaphore rendered);
    // The queue is used by one thread at a time: the renderer holds this around its submits, because on a PC the
    // present itself runs on a thread of its own (it can take milliseconds in the window system, and the thread that
    // records the next frame should not wait for it).
    std::mutex& QueueMutex() { return queue_mutex_; }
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
    const VkPhysicalDeviceProperties& Properties() const { return props_; }
    bool HasExtension(const char* name) const;
    // Driver families with their own workarounds.
    bool IsAdreno() const { return props_.vendorID == 0x5143; }
    bool IsMali() const { return props_.vendorID == 0x13B5; }
    bool IsNvidia() const { return props_.vendorID == 0x10DE; }
    bool IsAmd() const { return props_.vendorID == 0x1002; }
    bool IsIntel() const { return props_.vendorID == 0x8086; }
    // The GPU shares the system's memory (phones, integrated graphics).
    bool UnifiedMemory() const { return props_.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU; }
    bool Validating() const { return validating_; }
    // Samplers may name any border colour (VK_EXT_custom_border_color, without a format).
    bool CustomBorderColors() const { return custom_border_; }
    // The device's Vulkan version as the renderer uses it. Below 1.3 the same functions come from extensions
    // (dynamic rendering, extended dynamic state), and these two may be missing:
    u32 Api() const { return api_; }
    bool DepthBiasSwitch() const { return depth_bias_switch_; } // the depth bias can be switched per draw
    bool MirrorClamp() const { return mirror_clamp_; }          // the mirror-clamp-to-edge address mode
    // VkDriverId (0: the driver does not say), and its name: a workaround is for one driver, not for a chip maker
    // (a phone's replacement driver is not the maker's).
    u32 DriverId() const { return driver_id_; }
    const std::string& DriverName() const { return driver_name_; }

private:
    bool PickGpu(std::string& error);
    bool MakeSurface();
    bool CreateSwapchain(std::string& error);
    void DestroySwapchain();
    void DropSurface();
    void SurfaceLost();
    bool RestoreSurface();
    void LogGpu();

    SDL_Window* window_ = nullptr;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT messenger_ = VK_NULL_HANDLE;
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
    VkPhysicalDeviceProperties props_{};
    std::vector<std::string> extensions_; // the ones enabled on the device
    std::atomic<bool> foreground_{true}, resized_{false}, vsync_{true};
    bool validating_ = false;
    // presentation on its own thread (not on Android, where the surface comes and goes under the same thread)
    void PresentNow(u32 index, VkSemaphore rendered);
    void WaitPresented();
    void PresenterMain();
    bool async_present_ = false;
    std::thread presenter_;
    std::mutex queue_mutex_, job_mutex_;
    std::condition_variable job_cv_, done_cv_;
    bool job_pending_ = false, job_quit_ = false;
    u32 job_index_ = 0;
    VkSemaphore job_rendered_ = VK_NULL_HANDLE;
    std::atomic<int> present_result_{0}; // 1: surface lost, 2: out of date (acted on by ServiceSurface)
    bool custom_border_ = false;
    bool custom_entry_ = false; // Init was given another library's entry point
    u32 api_ = VK_API_VERSION_1_3;
    bool depth_bias_switch_ = true, mirror_clamp_ = true;
    u32 driver_id_ = 0;
    std::string driver_name_;
    u64 swapchain_failures_ = 0;
    // Frames shown since the swapchain was made, and whether one of them was "suboptimal": the surface can still
    // report its old size when a resize is acted on, so its size is asked again a few times afterwards.
    u32 swapchain_age_ = 0;
    bool suboptimal_ = false;
};

} // namespace gpu
