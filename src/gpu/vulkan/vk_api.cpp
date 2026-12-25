#include "gpu/vulkan/vk_api.h"

#include <cstring>

namespace gpu::vkapi {

Functions fn;

namespace {
void Missing(std::string& missing, const char* name) {
    if (!missing.empty())
        missing += ", ";
    missing += name;
}
} // namespace

bool LoadGlobal(PFN_vkGetInstanceProcAddr get, std::string& missing) {
    fn = {};
    missing.clear();
    if (!get) {
        missing = "vkGetInstanceProcAddr";
        return false;
    }
    fn.GetInstanceProcAddr = get;
#define X(name)                                                                                    \
    fn.name = reinterpret_cast<PFN_vk##name>(get(VK_NULL_HANDLE, "vk" #name));                      \
    if (!fn.name)                                                                                  \
        Missing(missing, "vk" #name);
    MUA3_VK_GLOBAL_FUNCTIONS(X)
#undef X
    return missing.empty();
}

bool LoadInstance(VkInstance instance, std::string& missing) {
    missing.clear();
#define X(name)                                                                                    \
    fn.name = reinterpret_cast<PFN_vk##name>(fn.GetInstanceProcAddr(instance, "vk" #name));         \
    if (!fn.name)                                                                                  \
        Missing(missing, "vk" #name);
    MUA3_VK_INSTANCE_FUNCTIONS(X)
#undef X
#ifdef __ANDROID__
    fn.CreateAndroidSurfaceKHR = reinterpret_cast<PFN_vkCreateAndroidSurfaceKHR>(fn.GetInstanceProcAddr(instance, "vkCreateAndroidSurfaceKHR"));
#endif
    return missing.empty();
}

bool LoadDevice(VkDevice device, bool before_13, std::string& missing) {
    missing.clear();
#define X(name)                                                                                    \
    fn.name = reinterpret_cast<PFN_vk##name>(fn.GetDeviceProcAddr(device, "vk" #name));             \
    if (!fn.name)                                                                                  \
        Missing(missing, "vk" #name);
    MUA3_VK_DEVICE_FUNCTIONS(X)
#undef X
#define X(name, suffix)                                                                                              \
    fn.name = reinterpret_cast<PFN_vk##name>(fn.GetDeviceProcAddr(device, before_13 ? "vk" #name suffix : "vk" #name)); \
    if (!fn.name && !(before_13 && !std::strcmp(#name, "CmdSetDepthBiasEnable")))                                    \
        Missing(missing, before_13 ? "vk" #name suffix : "vk" #name);
    MUA3_VK_DEVICE13_FUNCTIONS(X)
#undef X
    return missing.empty();
}

} // namespace gpu::vkapi
