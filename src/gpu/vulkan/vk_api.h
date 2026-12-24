#pragma once
// The Vulkan functions the renderer calls, as a table of pointers filled at start: from the system's Vulkan library,
// or from another vkGetInstanceProcAddr handed to VkDisplay::Init (a phone's replacement graphics driver). Device
// functions come from vkGetDeviceProcAddr, so calls go straight to the driver. The vk* names are kept (as macros onto
// the table), so the renderer's code reads as plain Vulkan. Every renderer file includes this, never <vulkan/vulkan.h>.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#if defined(__ANDROID__) && !defined(VK_USE_PLATFORM_ANDROID_KHR)
#define VK_USE_PLATFORM_ANDROID_KHR
#endif
#include <vulkan/vulkan.h>

#include <string>

// (no instance yet)
#define MUA3_VK_GLOBAL_FUNCTIONS(X) \
    X(CreateInstance) \
    X(EnumerateInstanceLayerProperties)

// (through the instance)
#define MUA3_VK_INSTANCE_FUNCTIONS(X) \
    X(CreateDevice) \
    X(DestroyInstance) \
    X(DestroySurfaceKHR) \
    X(EnumerateDeviceExtensionProperties) \
    X(EnumeratePhysicalDevices) \
    X(GetDeviceProcAddr) \
    X(GetPhysicalDeviceFeatures) \
    X(GetPhysicalDeviceFeatures2) \
    X(GetPhysicalDeviceFormatProperties) \
    X(GetPhysicalDeviceMemoryProperties) \
    X(GetPhysicalDeviceProperties) \
    X(GetPhysicalDeviceProperties2) \
    X(GetPhysicalDeviceQueueFamilyProperties) \
    X(GetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(GetPhysicalDeviceSurfaceFormatsKHR) \
    X(GetPhysicalDeviceSurfacePresentModesKHR) \
    X(GetPhysicalDeviceSurfaceSupportKHR)

// (through the device)
#define MUA3_VK_DEVICE_FUNCTIONS(X) \
    X(AcquireNextImageKHR) \
    X(AllocateCommandBuffers) \
    X(AllocateDescriptorSets) \
    X(AllocateMemory) \
    X(BeginCommandBuffer) \
    X(BindBufferMemory) \
    X(BindImageMemory) \
    X(CmdBindDescriptorSets) \
    X(CmdBindIndexBuffer) \
    X(CmdBindPipeline) \
    X(CmdBindVertexBuffers) \
    X(CmdBlitImage) \
    X(CmdClearColorImage) \
    X(CmdClearDepthStencilImage) \
    X(CmdCopyBuffer) \
    X(CmdCopyBufferToImage) \
    X(CmdCopyImage) \
    X(CmdCopyImageToBuffer) \
    X(CmdDispatch) \
    X(CmdDraw) \
    X(CmdDrawIndexed) \
    X(CmdDrawIndexedIndirect) \
    X(CmdDrawIndirect) \
    X(CmdPipelineBarrier) \
    X(CmdResetQueryPool) \
    X(CmdSetBlendConstants) \
    X(CmdSetDepthBias) \
    X(CmdSetScissor) \
    X(CmdSetStencilCompareMask) \
    X(CmdSetStencilReference) \
    X(CmdSetStencilWriteMask) \
    X(CmdSetViewport) \
    X(CmdWriteTimestamp) \
    X(CreateBuffer) \
    X(CreateBufferView) \
    X(CreateCommandPool) \
    X(CreateComputePipelines) \
    X(CreateDescriptorPool) \
    X(CreateDescriptorSetLayout) \
    X(CreateFence) \
    X(CreateGraphicsPipelines) \
    X(CreateImage) \
    X(CreateImageView) \
    X(CreatePipelineCache) \
    X(CreatePipelineLayout) \
    X(CreateQueryPool) \
    X(CreateSampler) \
    X(CreateSemaphore) \
    X(CreateShaderModule) \
    X(CreateSwapchainKHR) \
    X(DestroyBuffer) \
    X(DestroyBufferView) \
    X(DestroyDevice) \
    X(DestroyImage) \
    X(DestroyImageView) \
    X(DestroyQueryPool) \
    X(DestroySwapchainKHR) \
    X(DeviceWaitIdle) \
    X(EndCommandBuffer) \
    X(FreeMemory) \
    X(GetBufferMemoryRequirements) \
    X(GetDeviceQueue) \
    X(GetFenceStatus) \
    X(GetImageMemoryRequirements) \
    X(GetPipelineCacheData) \
    X(GetQueryPoolResults) \
    X(GetSwapchainImagesKHR) \
    X(InvalidateMappedMemoryRanges) \
    X(MapMemory) \
    X(QueuePresentKHR) \
    X(QueueSubmit) \
    X(ResetCommandPool) \
    X(ResetDescriptorPool) \
    X(ResetFences) \
    X(UpdateDescriptorSets) \
    X(WaitForFences)

// (through the device; part of Vulkan 1.3, and on an older driver the same function under its extension's name)
#define MUA3_VK_DEVICE13_FUNCTIONS(X) \
    X(CmdBeginRendering, "KHR") \
    X(CmdEndRendering, "KHR") \
    X(CmdSetCullMode, "EXT") \
    X(CmdSetDepthCompareOp, "EXT") \
    X(CmdSetDepthTestEnable, "EXT") \
    X(CmdSetDepthWriteEnable, "EXT") \
    X(CmdSetFrontFace, "EXT") \
    X(CmdSetStencilOp, "EXT") \
    X(CmdSetStencilTestEnable, "EXT") \
    X(CmdSetDepthBiasEnable, "EXT")

namespace gpu::vkapi {

struct Functions {
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr = nullptr;
#define X(name) PFN_vk##name name = nullptr;
    MUA3_VK_GLOBAL_FUNCTIONS(X)
    MUA3_VK_INSTANCE_FUNCTIONS(X)
    MUA3_VK_DEVICE_FUNCTIONS(X)
#undef X
#define X(name, suffix) PFN_vk##name name = nullptr;
    MUA3_VK_DEVICE13_FUNCTIONS(X)
#undef X
#ifdef __ANDROID__
    PFN_vkCreateAndroidSurfaceKHR CreateAndroidSurfaceKHR = nullptr;
#endif
};
extern Functions fn;

// Each returns false and names what is missing. `get`: the library's vkGetInstanceProcAddr.
bool LoadGlobal(PFN_vkGetInstanceProcAddr get, std::string& missing);
bool LoadInstance(VkInstance instance, std::string& missing);
// `before_13`: the device is older than Vulkan 1.3, so the 1.3 functions are asked for by their extensions' names
// (vkCmdSetDepthBiasEnable may then be missing: VK_EXT_extended_dynamic_state2 is optional for the renderer).
bool LoadDevice(VkDevice device, bool before_13, std::string& missing);

} // namespace gpu::vkapi

#define vkGetInstanceProcAddr ::gpu::vkapi::fn.GetInstanceProcAddr
#define vkAcquireNextImageKHR ::gpu::vkapi::fn.AcquireNextImageKHR
#define vkAllocateCommandBuffers ::gpu::vkapi::fn.AllocateCommandBuffers
#define vkAllocateDescriptorSets ::gpu::vkapi::fn.AllocateDescriptorSets
#define vkAllocateMemory ::gpu::vkapi::fn.AllocateMemory
#define vkBeginCommandBuffer ::gpu::vkapi::fn.BeginCommandBuffer
#define vkBindBufferMemory ::gpu::vkapi::fn.BindBufferMemory
#define vkBindImageMemory ::gpu::vkapi::fn.BindImageMemory
#define vkCmdBindDescriptorSets ::gpu::vkapi::fn.CmdBindDescriptorSets
#define vkCmdBindIndexBuffer ::gpu::vkapi::fn.CmdBindIndexBuffer
#define vkCmdBindPipeline ::gpu::vkapi::fn.CmdBindPipeline
#define vkCmdBindVertexBuffers ::gpu::vkapi::fn.CmdBindVertexBuffers
#define vkCmdBlitImage ::gpu::vkapi::fn.CmdBlitImage
#define vkCmdClearColorImage ::gpu::vkapi::fn.CmdClearColorImage
#define vkCmdClearDepthStencilImage ::gpu::vkapi::fn.CmdClearDepthStencilImage
#define vkCmdCopyBuffer ::gpu::vkapi::fn.CmdCopyBuffer
#define vkCmdCopyBufferToImage ::gpu::vkapi::fn.CmdCopyBufferToImage
#define vkCmdCopyImage ::gpu::vkapi::fn.CmdCopyImage
#define vkCmdCopyImageToBuffer ::gpu::vkapi::fn.CmdCopyImageToBuffer
#define vkCmdDispatch ::gpu::vkapi::fn.CmdDispatch
#define vkCmdDraw ::gpu::vkapi::fn.CmdDraw
#define vkCmdDrawIndexed ::gpu::vkapi::fn.CmdDrawIndexed
#define vkCmdDrawIndexedIndirect ::gpu::vkapi::fn.CmdDrawIndexedIndirect
#define vkCmdDrawIndirect ::gpu::vkapi::fn.CmdDrawIndirect
#define vkCmdPipelineBarrier ::gpu::vkapi::fn.CmdPipelineBarrier
#define vkCmdResetQueryPool ::gpu::vkapi::fn.CmdResetQueryPool
#define vkCmdSetBlendConstants ::gpu::vkapi::fn.CmdSetBlendConstants
#define vkCmdSetDepthBias ::gpu::vkapi::fn.CmdSetDepthBias
#define vkCmdSetScissor ::gpu::vkapi::fn.CmdSetScissor
#define vkCmdSetStencilCompareMask ::gpu::vkapi::fn.CmdSetStencilCompareMask
#define vkCmdSetStencilReference ::gpu::vkapi::fn.CmdSetStencilReference
#define vkCmdSetStencilWriteMask ::gpu::vkapi::fn.CmdSetStencilWriteMask
#define vkCmdSetViewport ::gpu::vkapi::fn.CmdSetViewport
#define vkCmdWriteTimestamp ::gpu::vkapi::fn.CmdWriteTimestamp
#define vkCreateBuffer ::gpu::vkapi::fn.CreateBuffer
#define vkCreateBufferView ::gpu::vkapi::fn.CreateBufferView
#define vkCreateCommandPool ::gpu::vkapi::fn.CreateCommandPool
#define vkCreateComputePipelines ::gpu::vkapi::fn.CreateComputePipelines
#define vkCreateDescriptorPool ::gpu::vkapi::fn.CreateDescriptorPool
#define vkCreateDescriptorSetLayout ::gpu::vkapi::fn.CreateDescriptorSetLayout
#define vkCreateDevice ::gpu::vkapi::fn.CreateDevice
#define vkCreateFence ::gpu::vkapi::fn.CreateFence
#define vkCreateGraphicsPipelines ::gpu::vkapi::fn.CreateGraphicsPipelines
#define vkCreateImage ::gpu::vkapi::fn.CreateImage
#define vkCreateImageView ::gpu::vkapi::fn.CreateImageView
#define vkCreateInstance ::gpu::vkapi::fn.CreateInstance
#define vkCreatePipelineCache ::gpu::vkapi::fn.CreatePipelineCache
#define vkCreatePipelineLayout ::gpu::vkapi::fn.CreatePipelineLayout
#define vkCreateQueryPool ::gpu::vkapi::fn.CreateQueryPool
#define vkCreateSampler ::gpu::vkapi::fn.CreateSampler
#define vkCreateSemaphore ::gpu::vkapi::fn.CreateSemaphore
#define vkCreateShaderModule ::gpu::vkapi::fn.CreateShaderModule
#define vkCreateSwapchainKHR ::gpu::vkapi::fn.CreateSwapchainKHR
#define vkDestroyBuffer ::gpu::vkapi::fn.DestroyBuffer
#define vkDestroyBufferView ::gpu::vkapi::fn.DestroyBufferView
#define vkDestroyDevice ::gpu::vkapi::fn.DestroyDevice
#define vkDestroyImage ::gpu::vkapi::fn.DestroyImage
#define vkDestroyImageView ::gpu::vkapi::fn.DestroyImageView
#define vkDestroyInstance ::gpu::vkapi::fn.DestroyInstance
#define vkDestroyQueryPool ::gpu::vkapi::fn.DestroyQueryPool
#define vkDestroySurfaceKHR ::gpu::vkapi::fn.DestroySurfaceKHR
#define vkDestroySwapchainKHR ::gpu::vkapi::fn.DestroySwapchainKHR
#define vkDeviceWaitIdle ::gpu::vkapi::fn.DeviceWaitIdle
#define vkEndCommandBuffer ::gpu::vkapi::fn.EndCommandBuffer
#define vkEnumerateDeviceExtensionProperties ::gpu::vkapi::fn.EnumerateDeviceExtensionProperties
#define vkEnumerateInstanceLayerProperties ::gpu::vkapi::fn.EnumerateInstanceLayerProperties
#define vkEnumeratePhysicalDevices ::gpu::vkapi::fn.EnumeratePhysicalDevices
#define vkFreeMemory ::gpu::vkapi::fn.FreeMemory
#define vkGetBufferMemoryRequirements ::gpu::vkapi::fn.GetBufferMemoryRequirements
#define vkGetDeviceProcAddr ::gpu::vkapi::fn.GetDeviceProcAddr
#define vkGetDeviceQueue ::gpu::vkapi::fn.GetDeviceQueue
#define vkGetFenceStatus ::gpu::vkapi::fn.GetFenceStatus
#define vkGetImageMemoryRequirements ::gpu::vkapi::fn.GetImageMemoryRequirements
#define vkGetPhysicalDeviceFeatures ::gpu::vkapi::fn.GetPhysicalDeviceFeatures
#define vkGetPhysicalDeviceFeatures2 ::gpu::vkapi::fn.GetPhysicalDeviceFeatures2
#define vkGetPhysicalDeviceFormatProperties ::gpu::vkapi::fn.GetPhysicalDeviceFormatProperties
#define vkGetPhysicalDeviceMemoryProperties ::gpu::vkapi::fn.GetPhysicalDeviceMemoryProperties
#define vkGetPhysicalDeviceProperties ::gpu::vkapi::fn.GetPhysicalDeviceProperties
#define vkGetPhysicalDeviceProperties2 ::gpu::vkapi::fn.GetPhysicalDeviceProperties2
#define vkGetPhysicalDeviceQueueFamilyProperties ::gpu::vkapi::fn.GetPhysicalDeviceQueueFamilyProperties
#define vkGetPhysicalDeviceSurfaceCapabilitiesKHR ::gpu::vkapi::fn.GetPhysicalDeviceSurfaceCapabilitiesKHR
#define vkGetPhysicalDeviceSurfaceFormatsKHR ::gpu::vkapi::fn.GetPhysicalDeviceSurfaceFormatsKHR
#define vkGetPhysicalDeviceSurfacePresentModesKHR ::gpu::vkapi::fn.GetPhysicalDeviceSurfacePresentModesKHR
#define vkGetPhysicalDeviceSurfaceSupportKHR ::gpu::vkapi::fn.GetPhysicalDeviceSurfaceSupportKHR
#define vkGetPipelineCacheData ::gpu::vkapi::fn.GetPipelineCacheData
#define vkGetQueryPoolResults ::gpu::vkapi::fn.GetQueryPoolResults
#define vkGetSwapchainImagesKHR ::gpu::vkapi::fn.GetSwapchainImagesKHR
#define vkInvalidateMappedMemoryRanges ::gpu::vkapi::fn.InvalidateMappedMemoryRanges
#define vkMapMemory ::gpu::vkapi::fn.MapMemory
#define vkQueuePresentKHR ::gpu::vkapi::fn.QueuePresentKHR
#define vkQueueSubmit ::gpu::vkapi::fn.QueueSubmit
#define vkResetCommandPool ::gpu::vkapi::fn.ResetCommandPool
#define vkResetDescriptorPool ::gpu::vkapi::fn.ResetDescriptorPool
#define vkResetFences ::gpu::vkapi::fn.ResetFences
#define vkUpdateDescriptorSets ::gpu::vkapi::fn.UpdateDescriptorSets
#define vkWaitForFences ::gpu::vkapi::fn.WaitForFences
#define vkCmdBeginRendering ::gpu::vkapi::fn.CmdBeginRendering
#define vkCmdEndRendering ::gpu::vkapi::fn.CmdEndRendering
#define vkCmdSetCullMode ::gpu::vkapi::fn.CmdSetCullMode
#define vkCmdSetDepthCompareOp ::gpu::vkapi::fn.CmdSetDepthCompareOp
#define vkCmdSetDepthTestEnable ::gpu::vkapi::fn.CmdSetDepthTestEnable
#define vkCmdSetDepthWriteEnable ::gpu::vkapi::fn.CmdSetDepthWriteEnable
#define vkCmdSetFrontFace ::gpu::vkapi::fn.CmdSetFrontFace
#define vkCmdSetStencilOp ::gpu::vkapi::fn.CmdSetStencilOp
#define vkCmdSetStencilTestEnable ::gpu::vkapi::fn.CmdSetStencilTestEnable
#define vkCmdSetDepthBiasEnable ::gpu::vkapi::fn.CmdSetDepthBiasEnable
#ifdef __ANDROID__
#define vkCreateAndroidSurfaceKHR ::gpu::vkapi::fn.CreateAndroidSurfaceKHR
#endif
