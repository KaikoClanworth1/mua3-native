#include "gpu/vulkan/vk_display.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#ifdef _WIN32
#include <windows.h>
#endif

namespace gpu {

namespace {
// MUA3_VK_PRETEND_OLD=1 (testing): the instance is made for Vulkan 1.1 and every card is treated as a 1.1 one, so the
// path for older drivers (the 1.3 parts through extensions) runs on a PC, where the validation layer checks it.
bool PretendOld() {
    static const bool on = std::getenv("MUA3_VK_PRETEND_OLD") != nullptr;
    return on;
}

const char* TypeName(VkPhysicalDeviceType t) {
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "integrated";
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "discrete";
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return "virtual";
    case VK_PHYSICAL_DEVICE_TYPE_CPU: return "software";
    default: return "other";
    }
}

std::string Lower(std::string s) {
    for (char& c : s)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

VKAPI_ATTR VkBool32 VKAPI_CALL OnValidation(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
                                            const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    // One line per distinct message id a few times over: a per-draw mistake would fill the log otherwise.
    static std::atomic<u32> total{0};
    if (total.fetch_add(1) > 400)
        return VK_FALSE;
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
        LOG_ERROR("VkValidation", "{}", data && data->pMessage ? data->pMessage : "?");
    else
        LOG_WARN("VkValidation", "{}", data && data->pMessage ? data->pMessage : "?");
    return VK_FALSE;
}
} // namespace

bool VkDisplay::LibraryPresent() {
#ifdef _WIN32
    // vulkan-1.dll is delay-loaded (src/CMakeLists.txt): the game starts on PCs without it, and asks here first.
    static const bool have = LoadLibraryW(L"vulkan-1.dll") != nullptr;
    return have;
#else
    return true;
#endif
}

bool VkDisplay::HasExtension(const char* name) const {
    return std::find(extensions_.begin(), extensions_.end(), name) != extensions_.end();
}

// The window's surface: SDL makes it, except with another library's entry point on a phone (SDL would ask the
// system's library).
bool VkDisplay::MakeSurface() {
#ifdef __ANDROID__
    if (custom_entry_) {
        void* native = SDL_GetPointerProperty(SDL_GetWindowProperties(window_), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr);
        if (!native || !vkapi::fn.CreateAndroidSurfaceKHR)
            return false;
        VkAndroidSurfaceCreateInfoKHR ci{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
        ci.window = static_cast<ANativeWindow*>(native);
        if (vkCreateAndroidSurfaceKHR(instance_, &ci, nullptr, &surface_) != VK_SUCCESS) {
            surface_ = VK_NULL_HANDLE;
            return false;
        }
        return true;
    }
#endif
    if (!SDL_Vulkan_CreateSurface(window_, instance_, nullptr, &surface_)) {
        surface_ = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

bool VkDisplay::Init(SDL_Window* window, std::string& error, PFN_vkGetInstanceProcAddr entry) {
    window_ = window;
    custom_entry_ = entry != nullptr;
    if (!entry) {
        if (!LibraryPresent()) {
            error = "this PC has no Vulkan library (vulkan-1.dll): update the graphics driver";
            return false;
        }
        // (the library SDL loaded for the window)
        entry = reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
        if (!entry && SDL_Vulkan_LoadLibrary(nullptr))
            entry = reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
        if (!entry) {
            error = fmt::format("SDL found no Vulkan library here: {}", SDL_GetError());
            return false;
        }
    }
    std::string lacking;
    if (!vkapi::LoadGlobal(entry, lacking)) {
        error = fmt::format("the Vulkan library lacks {}", lacking);
        return false;
    }
    Uint32 ext_count = 0;
    const char* const* sdl_exts = nullptr;
#ifdef __ANDROID__
    static const char* const kOwnExts[] = {"VK_KHR_surface", "VK_KHR_android_surface"};
    if (custom_entry_)
        sdl_exts = kOwnExts, ext_count = 2;
#endif
    if (!sdl_exts)
        sdl_exts = SDL_Vulkan_GetInstanceExtensions(&ext_count);
    if (!sdl_exts) {
        error = fmt::format("SDL has no Vulkan support here: {}", SDL_GetError());
        return false;
    }
    // The loader's own version: a 1.0 loader has no vkEnumerateInstanceVersion.
    u32 loader = VK_API_VERSION_1_0;
    if (auto fn = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion")))
        fn(&loader);
    if (loader < VK_API_VERSION_1_1) {
        error = "the Vulkan library here is version 1.0; the game needs 1.3 (update the graphics driver)";
        return false;
    }
    std::vector<const char*> exts(sdl_exts, sdl_exts + ext_count);
    std::vector<const char*> layers;
    // MUA3_VK_VALIDATE=1 (development): the Khronos validation layer, where one is installed. Its messages go to the log.
    if (std::getenv("MUA3_VK_VALIDATE")) {
        u32 n = 0;
        vkEnumerateInstanceLayerProperties(&n, nullptr);
        std::vector<VkLayerProperties> have(n);
        vkEnumerateInstanceLayerProperties(&n, have.data());
        for (auto& l : have)
            if (!std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation"))
                validating_ = true;
        if (validating_) {
            layers.push_back("VK_LAYER_KHRONOS_validation");
            exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        } else {
            LOG_WARN("Vulkan", "MUA3_VK_VALIDATE is set, but no validation layer is installed here");
        }
    }
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "MUA3 Native";
    app.apiVersion = PretendOld() ? VK_API_VERSION_1_1 : VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = u32(exts.size());
    ici.ppEnabledExtensionNames = exts.data();
    ici.enabledLayerCount = u32(layers.size());
    ici.ppEnabledLayerNames = layers.data();
    if (const VkResult r = vkCreateInstance(&ici, nullptr, &instance_); r != VK_SUCCESS) {
        error = fmt::format("vkCreateInstance failed ({})", int(r));
        instance_ = VK_NULL_HANDLE;
        return false;
    }
    if (!vkapi::LoadInstance(instance_, lacking)) {
        error = fmt::format("the Vulkan library lacks {}", lacking);
        return false;
    }
    if (validating_) {
        VkDebugUtilsMessengerCreateInfoEXT mi{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        mi.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                         VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        mi.pfnUserCallback = OnValidation;
        if (auto fn = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(instance_, "vkCreateDebugUtilsMessengerEXT")))
            fn(instance_, &mi, nullptr, &messenger_);
        LOG_INFO("Vulkan", "validation layer on");
    }
    if (!MakeSurface()) {
        error = fmt::format("no Vulkan surface for the window: {}", custom_entry_ ? "the replacement driver made none" : SDL_GetError());
        return false;
    }
    if (!PickGpu(error))
        return false;
    LogGpu();

    // What the renderer uses, where the GPU has it (it asks Features() before relying on any of these).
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
    features_.geometryShader = has.geometryShader;
    features_.multiDrawIndirect = has.multiDrawIndirect;
    features_.drawIndirectFirstInstance = has.drawIndirectFirstInstance;
    features_.shaderImageGatherExtended = has.shaderImageGatherExtended;
    features_.shaderStorageImageExtendedFormats = has.shaderStorageImageExtendedFormats;
    features_.shaderStorageImageWriteWithoutFormat = has.shaderStorageImageWriteWithoutFormat;
    features_.shaderStorageImageReadWithoutFormat = has.shaderStorageImageReadWithoutFormat;
    features_.shaderClipDistance = has.shaderClipDistance;
    features_.shaderCullDistance = has.shaderCullDistance;
    features_.fillModeNonSolid = has.fillModeNonSolid;
    features_.occlusionQueryPrecise = has.occlusionQueryPrecise;
    features_.fullDrawIndexUint32 = has.fullDrawIndexUint32;
    features_.sampleRateShading = has.sampleRateShading;
    features_.shaderFloat64 = has.shaderFloat64;
    // The feature structures handed to the device, chained as they are filled in.
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.features = features_;
    const auto link = [&](auto& s) {
        s.pNext = f2.pNext;
        f2.pNext = &s;
    };

    // Device extensions, enabled where the driver lists them (HasExtension tells the renderer).
    u32 n = 0;
    vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> avail(n);
    vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &n, avail.data());
    avail.resize(n);
    std::vector<const char*> dev_exts = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    extensions_ = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    const auto enable = [&](const char* want) {
        for (auto& e : avail)
            if (!std::strcmp(e.extensionName, want)) {
                dev_exts.push_back(want);
                extensions_.push_back(want);
                return true;
            }
        return false;
    };
    for (const char* want : {"VK_EXT_custom_border_color", "VK_EXT_index_type_uint8", "VK_EXT_memory_budget"})
        enable(want);

    // What the renderer uses of Vulkan 1.2 and 1.3: part of the device from that version on, extensions before it
    // (PickGpu took an older card only if it lists the ones that cannot be done without).
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceDynamicRenderingFeaturesKHR dyn_rendering{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR};
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT dyn_state{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT dyn_state2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT};
    VkPhysicalDevice4444FormatsFeaturesEXT formats4444{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_4444_FORMATS_FEATURES_EXT};
    depth_bias_switch_ = mirror_clamp_ = true;
    if (api_ >= VK_API_VERSION_1_2) {
        VkPhysicalDeviceVulkan12Features has12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceFeatures2 has2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        has2.pNext = &has12;
        vkGetPhysicalDeviceFeatures2(gpu_, &has2);
        f12.samplerMirrorClampToEdge = has12.samplerMirrorClampToEdge;
        f12.drawIndirectCount = has12.drawIndirectCount;
        mirror_clamp_ = has12.samplerMirrorClampToEdge;
        link(f12);
    } else {
        enable("VK_KHR_create_renderpass2");
        enable("VK_KHR_depth_stencil_resolve");
        mirror_clamp_ = enable("VK_KHR_sampler_mirror_clamp_to_edge");
    }
    if (api_ >= VK_API_VERSION_1_3) {
        f13.dynamicRendering = VK_TRUE;
        link(f13);
    } else {
        enable("VK_KHR_dynamic_rendering");
        dyn_rendering.dynamicRendering = VK_TRUE;
        link(dyn_rendering);
        enable("VK_EXT_extended_dynamic_state");
        dyn_state.extendedDynamicState = VK_TRUE;
        link(dyn_state);
        depth_bias_switch_ = false;
        if (enable("VK_EXT_extended_dynamic_state2")) {
            VkPhysicalDeviceExtendedDynamicState2FeaturesEXT has{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT};
            VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            q.pNext = &has;
            vkGetPhysicalDeviceFeatures2(gpu_, &q);
            if (has.extendedDynamicState2) {
                dyn_state2.extendedDynamicState2 = VK_TRUE;
                link(dyn_state2);
                depth_bias_switch_ = true;
            }
        }
        bool f4444 = false;
        if (enable("VK_EXT_4444_formats")) {
            VkPhysicalDevice4444FormatsFeaturesEXT has{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_4444_FORMATS_FEATURES_EXT};
            VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            q.pNext = &has;
            vkGetPhysicalDeviceFeatures2(gpu_, &q);
            if (has.formatA4R4G4B4) {
                formats4444.formatA4R4G4B4 = VK_TRUE;
                link(formats4444);
                f4444 = true;
            }
        }
        LOG_INFO("Vulkan", "Vulkan {}.{} driver: the 1.3 parts come from its extensions (depth bias switched per draw: {}, mirror-clamp "
                           "addressing: {}, 16-bit A4R4G4B4 textures: {})",
                 VK_VERSION_MAJOR(api_), VK_VERSION_MINOR(api_), depth_bias_switch_ ? "yes" : "no, done with a zero bias",
                 mirror_clamp_ ? "yes" : "no, mirrored repeat instead", f4444 ? "yes" : "no, such textures are not drawn right");
    }
    // The driver behind the card (a replacement driver on a phone reports the same card).
    driver_id_ = 0;
    driver_name_.clear();
    if (api_ >= VK_API_VERSION_1_2 || enable("VK_KHR_driver_properties")) {
        VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &drv;
        vkGetPhysicalDeviceProperties2(gpu_, &p2);
        driver_id_ = u32(drv.driverID);
        drv.driverName[VK_MAX_DRIVER_NAME_SIZE - 1] = drv.driverInfo[VK_MAX_DRIVER_INFO_SIZE - 1] = 0;
        driver_name_ = drv.driverName;
        LOG_INFO("Vulkan", "driver: {} ({}), id {}{}", drv.driverName, drv.driverInfo, driver_id_, custom_entry_ ? ", through a replacement library" : "");
    }
    VkPhysicalDeviceCustomBorderColorFeaturesEXT border{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    if (HasExtension("VK_EXT_custom_border_color")) {
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        q.pNext = &border;
        vkGetPhysicalDeviceFeatures2(gpu_, &q);
        border.pNext = nullptr;
        custom_border_ = border.customBorderColors && border.customBorderColorWithoutFormat;
        link(border);
    }
    VkPhysicalDeviceIndexTypeUint8FeaturesEXT index8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_EXT};
    if (HasExtension("VK_EXT_index_type_uint8")) {
        index8.indexTypeUint8 = VK_TRUE;
        link(index8);
    }

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queue_family_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &f2;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = u32(dev_exts.size());
    dci.ppEnabledExtensionNames = dev_exts.data();
    if (const VkResult r = vkCreateDevice(gpu_, &dci, nullptr, &device_); r != VK_SUCCESS) {
        error = fmt::format("vkCreateDevice failed ({})", int(r));
        device_ = VK_NULL_HANDLE;
        return false;
    }
    if (!vkapi::LoadDevice(device_, api_ < VK_API_VERSION_1_3, lacking)) {
        error = fmt::format("the graphics driver lacks {}", lacking);
        return false;
    }
    vkGetDeviceQueue(device_, queue_family_, 0, &queue_);
#ifdef __ANDROID__
    // A phone presents on the renderer's own thread. MUA3_VK_ASYNC_PRESENT=1 (testing): on a thread of its own, as on
    // a PC, so a present call the compositor holds up does not hold up the next frame's drawing.
    async_present_ = std::getenv("MUA3_VK_ASYNC_PRESENT") != nullptr;
#else
    // MUA3_VK_SYNC_PRESENT=1 (testing): present on the renderer's own thread, as on a phone.
    async_present_ = !std::getenv("MUA3_VK_SYNC_PRESENT");
#endif
    if (async_present_)
        presenter_ = std::thread([this] { PresenterMain(); });
    return CreateSwapchain(error);
}

// The card to draw on: one that can show pictures on this window and has Vulkan 1.3, the strongest kind first (a
// laptop's GeForce or Radeon before the processor's own graphics, as platform/gpu_pick.h does for Direct3D).
// MUA3_GPU=<part of a card's name> picks by name.
bool VkDisplay::PickGpu(std::string& error) {
    u32 n = 0;
    vkEnumeratePhysicalDevices(instance_, &n, nullptr);
    std::vector<VkPhysicalDevice> gpus(n);
    vkEnumeratePhysicalDevices(instance_, &n, gpus.data());
    std::string want;
    if (const char* e = std::getenv("MUA3_GPU"))
        want = Lower(e);
    if (want == "default")
        want.clear();
    int best = -1;
    std::string old;
    for (VkPhysicalDevice g : gpus) {
        VkPhysicalDeviceProperties p{};
        vkGetPhysicalDeviceProperties(g, &p);
        u32 qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(g, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(g, &qn, qs.data());
        int family = -1;
        for (u32 i = 0; i < qn && family < 0; i++) {
            VkBool32 present = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(g, i, surface_, &present);
            if (present && (qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT))
                family = int(i);
        }
        LOG_INFO("Vulkan", "card: {} ({}), Vulkan {}.{}{}", p.deviceName, TypeName(p.deviceType), VK_VERSION_MAJOR(p.apiVersion),
                 VK_VERSION_MINOR(p.apiVersion), family < 0 ? ", cannot draw to this window" : "");
        if (family < 0)
            continue;
        const u32 api = PretendOld() ? VK_API_VERSION_1_1 : p.apiVersion;
        if (api < VK_API_VERSION_1_3) {
            // What the renderer uses of Vulkan 1.2 and 1.3, by the extension that gives the same on an older driver:
            // the log says which of them this driver has, and lists all its extensions, so a report from such a
            // phone or PC tells what a path for it would have to do without.
            u32 en = 0;
            vkEnumerateDeviceExtensionProperties(g, nullptr, &en, nullptr);
            std::vector<VkExtensionProperties> have(en);
            vkEnumerateDeviceExtensionProperties(g, nullptr, &en, have.data());
            have.resize(en);
            const auto has = [&](const char* name) {
                for (auto& e : have)
                    if (!std::strcmp(e.extensionName, name))
                        return true;
                return false;
            };
            // (`core`: the version that has it without the extension)
            static const struct { const char* name; const char* use; bool needed; u32 core; } kWanted[] = {
                {"VK_KHR_dynamic_rendering", "passes without render pass objects", true, VK_API_VERSION_1_3},
                {"VK_KHR_create_renderpass2", "needed by dynamic rendering before 1.2", true, VK_API_VERSION_1_2},
                {"VK_KHR_depth_stencil_resolve", "needed by dynamic rendering before 1.2", true, VK_API_VERSION_1_2},
                {"VK_EXT_extended_dynamic_state", "cull mode, front face, depth and stencil tests set per draw", true, VK_API_VERSION_1_3},
                {"VK_EXT_extended_dynamic_state2", "depth bias switched per draw", false, VK_API_VERSION_1_3},
                {"VK_KHR_sampler_mirror_clamp_to_edge", "one texture address mode", false, VK_API_VERSION_1_2},
                {"VK_EXT_4444_formats", "one 16-bit texture format", false, VK_API_VERSION_1_3},
            };
            std::string got, missing, missing_needed;
            for (auto& w : kWanted) {
                if (api >= w.core)
                    continue;
                if (has(w.name)) {
                    got += fmt::format("{}{}", got.empty() ? "" : ", ", w.name);
                } else {
                    missing += fmt::format("{}{} ({}{})", missing.empty() ? "" : ", ", w.name, w.use, w.needed ? "" : "; can be done without");
                    if (w.needed)
                        missing_needed += fmt::format("{}{}", missing_needed.empty() ? "" : ", ", w.name);
                }
            }
            LOG_INFO("Vulkan", "{} (driver {:#x}): of what the renderer uses from Vulkan 1.2 and 1.3 it has as extensions: {}; it lacks: {}", p.deviceName,
                     p.driverVersion, got.empty() ? "none" : got, missing.empty() ? "none" : missing);
            std::string all;
            for (auto& e : have)
                all += fmt::format("{}{}", all.empty() ? "" : " ", e.extensionName);
            LOG_INFO("Vulkan", "{}: all {} device extensions: {}", p.deviceName, have.size(), all);
            if (api < VK_API_VERSION_1_1 || !missing_needed.empty()) {
                old = fmt::format("{} has Vulkan {}.{}{}", p.deviceName, VK_VERSION_MAJOR(api), VK_VERSION_MINOR(api),
                                  missing_needed.empty() ? "" : " and lacks " + missing_needed);
                continue;
            }
        }
        int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 4
                    : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 3
                    : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU ? 2 : 1;
        if (!want.empty())
            score = Lower(p.deviceName).find(want) != std::string::npos ? 10 : 0;
        if (score > best) {
            best = score;
            gpu_ = g;
            queue_family_ = u32(family);
            props_ = p;
            api_ = std::min<u32>(api, VK_API_VERSION_1_3);
        }
    }
    if (!gpu_) {
        error = old.empty() ? "no Vulkan device that can draw to the screen"
                            : fmt::format("the graphics driver is too old for the Vulkan renderer ({}; the game needs Vulkan 1.3, or 1.1 "
                                          "with those extensions)", old);
        return false;
    }
    return true;
}

// The GPU report: what the renderer's choices depend on, in every log from the first build.
void VkDisplay::LogGpu() {
    const VkPhysicalDeviceProperties& p = props_;
    VkPhysicalDeviceFeatures f{};
    vkGetPhysicalDeviceFeatures(gpu_, &f);
    LOG_INFO("Vulkan", "GPU: {} ({}), Vulkan {}.{}.{}, driver {:#x}, vendor {:#x}", p.deviceName, TypeName(p.deviceType),
             VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion), VK_VERSION_PATCH(p.apiVersion), p.driverVersion,
             p.vendorID);
    LOG_INFO("Vulkan", "features: BC textures {}, ASTC {}, ETC2 {}, geometry shaders {}, tessellation {}, independent blend {}, "
                       "depth clamp {}, depth bias clamp {}, dual-source blend {}, anisotropy {}, multi-draw indirect {}, "
                       "64-bit shader integers {}, 64-bit shader floats {}, image-cube arrays {}, fragment stores and atomics {}, vertex stores and atomics {}",
             f.textureCompressionBC, f.textureCompressionASTC_LDR, f.textureCompressionETC2, f.geometryShader, f.tessellationShader,
             f.independentBlend, f.depthClamp, f.depthBiasClamp, f.dualSrcBlend, f.samplerAnisotropy, f.multiDrawIndirect,
             f.shaderInt64, f.shaderFloat64, f.imageCubeArray, f.fragmentStoresAndAtomics, f.vertexPipelineStoresAndAtomics);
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
    // An 8-bit format without sRGB encoding: the game's frame is already encoded for the display.
    format_ = formats[0];
    for (auto& f : formats)
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
            format_ = f;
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
        error = "the surface has no size"; // (a minimised window)
        return false;
    }
    // Vsync: FIFO, which every driver has. Off: the newest frame at once (mailbox, else immediate with tearing).
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    if (!vsync_.load(std::memory_order_acquire)) {
        vkGetPhysicalDeviceSurfacePresentModesKHR(gpu_, surface_, &n, nullptr);
        std::vector<VkPresentModeKHR> modes(n);
        vkGetPhysicalDeviceSurfacePresentModesKHR(gpu_, surface_, &n, modes.data());
        const bool immediate = std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_IMMEDIATE_KHR) != modes.end();
        const bool mailbox = std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_MAILBOX_KHR) != modes.end();
        mode = immediate ? VK_PRESENT_MODE_IMMEDIATE_KHR : mailbox ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR;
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
    // A phone's window is fixed to landscape: let the compositor do any rotation (identity where it is allowed).
    sci.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                                                                                          : caps.currentTransform;
    sci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                                                                                            : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    sci.presentMode = mode;
    sci.clipped = VK_TRUE;
    if (const VkResult r = vkCreateSwapchainKHR(device_, &sci, nullptr, &swapchain_); r != VK_SUCCESS) {
        swapchain_ = VK_NULL_HANDLE;
        error = fmt::format("vkCreateSwapchainKHR failed ({})", int(r));
        return false;
    }
    vkGetSwapchainImagesKHR(device_, swapchain_, &n, nullptr);
    images_.resize(n);
    vkGetSwapchainImagesKHR(device_, swapchain_, &n, images_.data());
    swapchain_age_ = 0;
    suboptimal_ = false;
    LOG_INFO("Vulkan", "swapchain {}x{}, {} images, format {}, present mode {}, transform {:#x}", extent_.width, extent_.height, n,
             int(format_.format), int(mode), u32(caps.currentTransform));
    return true;
}

void VkDisplay::DestroySwapchain() {
    if (!device_)
        return;
    WaitPresented();
    {
        std::lock_guard lk(queue_mutex_);
        vkDeviceWaitIdle(device_);
    }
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
// event queue (a phone). Until the main thread says the app is back (SetForeground(true), sent once the new surface
// exists), there is no window to make a surface from.
void VkDisplay::SurfaceLost() {
#ifdef __ANDROID__
    foreground_.store(false, std::memory_order_release);
#endif
    DropSurface();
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

bool VkDisplay::RestoreSurface() {
    if (swapchain_)
        return true;
#ifdef __ANDROID__
    if (!surface_ && !SDL_GetPointerProperty(SDL_GetWindowProperties(window_), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr))
        return false; // (no native window yet)
#endif
    if (!surface_ && !MakeSurface())
        return false;
    std::string error;
    if (!CreateSwapchain(error)) {
        if (swapchain_failures_++ % 600 == 0) // (every frame while the window is minimised)
            LOG_WARN("Vulkan", "no swapchain yet: {}", error);
        return false;
    }
    swapchain_failures_ = 0;
    return true;
}

void VkDisplay::ServiceSurface() {
    WaitPresented();
    if (const int r = present_result_.exchange(0); r == 1)
        SurfaceLost();
    else if (r == 2)
        DestroySwapchain();
    const bool fg = foreground_.load(std::memory_order_acquire);
    if (!fg && surface_) {
        DropSurface();
        return;
    }
    if (fg && swapchain_ && resized_.exchange(false, std::memory_order_acq_rel))
        DestroySwapchain(); // (a new size or present mode: made again just below)
    // A phone that starts on its portrait lock screen says "resized" before its surface reports the new size: the
    // swapchain made then has the old one, and nothing says "out of date" afterwards (the compositor scales). So the
    // surface is asked again a few times after each new swapchain, and now and then while frames come back suboptimal.
    if (fg && swapchain_) {
        const u32 age = ++swapchain_age_;
        const bool due = age == 8 || age == 30 || age == 90 || age == 240 || age == 600 || (suboptimal_ && age % 240 == 0);
        if (due) {
            suboptimal_ = false;
            VkSurfaceCapabilitiesKHR caps{};
            if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu_, surface_, &caps) == VK_SUCCESS &&
                caps.currentExtent.width != 0xFFFFFFFFu && caps.currentExtent.width && caps.currentExtent.height &&
                (caps.currentExtent.width != extent_.width || caps.currentExtent.height != extent_.height)) {
                LOG_INFO("Vulkan", "the surface is {}x{} now, the swapchain {}x{}: made again", caps.currentExtent.width,
                         caps.currentExtent.height, extent_.width, extent_.height);
                DestroySwapchain();
            }
        }
    }
    if (fg && !swapchain_)
        RestoreSurface();
}

bool VkDisplay::Acquire(VkSemaphore ready, u32& index, VkImage& image) {
    WaitPresented();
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
    if (r == VK_SUBOPTIMAL_KHR)
        suboptimal_ = true;
    image = images_[index];
    return true;
}

void VkDisplay::PresentNow(u32 index, VkSemaphore rendered) {
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &rendered;
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &index;
    VkResult r;
    {
        std::lock_guard lk(queue_mutex_);
        r = vkQueuePresentKHR(queue_, &pi);
    }
    if (r == VK_ERROR_SURFACE_LOST_KHR)
        present_result_ = 1;
    else if (r == VK_ERROR_OUT_OF_DATE_KHR) // (not on "suboptimal": that is every frame while a phone's compositor rotates for us)
        present_result_ = 2;
}

void VkDisplay::Present(u32 index, VkSemaphore rendered) {
    if (!async_present_) {
        PresentNow(index, rendered);
        if (const int r = present_result_.exchange(0); r == 1)
            SurfaceLost();
        else if (r == 2)
            DestroySwapchain();
        return;
    }
    std::lock_guard lk(job_mutex_);
    job_index_ = index, job_rendered_ = rendered;
    job_pending_ = true;
    job_cv_.notify_one();
}

void VkDisplay::PresenterMain() {
    for (;;) {
        u32 index;
        VkSemaphore rendered;
        {
            std::unique_lock lk(job_mutex_);
            job_cv_.wait(lk, [&] { return job_pending_ || job_quit_; });
            if (job_quit_)
                return;
            index = job_index_, rendered = job_rendered_;
        }
        PresentNow(index, rendered);
        {
            std::lock_guard lk(job_mutex_);
            job_pending_ = false;
        }
        done_cv_.notify_all();
    }
}

// The swapchain belongs to one thread at a time: whoever touches it next waits for a present still on its way.
void VkDisplay::WaitPresented() {
    if (!async_present_)
        return;
    std::unique_lock lk(job_mutex_);
    done_cv_.wait(lk, [&] { return !job_pending_; });
}

void VkDisplay::Shutdown() {
    if (presenter_.joinable()) {
        WaitPresented();
        {
            std::lock_guard lk(job_mutex_);
            job_quit_ = true;
        }
        job_cv_.notify_all();
        presenter_.join();
    }
    DropSurface();
    if (device_ && vkapi::fn.DestroyDevice)
        vkDestroyDevice(device_, nullptr);
    if (messenger_)
        if (auto fn = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(instance_, "vkDestroyDebugUtilsMessengerEXT")))
            fn(instance_, messenger_, nullptr);
    if (instance_ && vkapi::fn.DestroyInstance)
        vkDestroyInstance(instance_, nullptr);
    device_ = VK_NULL_HANDLE;
    instance_ = VK_NULL_HANDLE;
    messenger_ = VK_NULL_HANDLE;
    // (as new: Init may be called again, e.g. without a replacement driver that did not start)
    gpu_ = VK_NULL_HANDLE;
    queue_ = VK_NULL_HANDLE;
    extensions_.clear();
    validating_ = false;
    job_quit_ = job_pending_ = false;
    present_result_ = 0;
}

} // namespace gpu
