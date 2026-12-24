// MUA3 Native - the loader for a custom graphics driver, as its own small library (libmua3_driver.so).
//
// It is built from libadrenotools (BSD-2-Clause, external/libadrenotools) and only loaded when the player has chosen
// a custom driver in the launcher: the library reaches into the system's dynamic linker in a way that may stop
// working on a newer Android, and a player who never asks for a custom driver must never run that code.
#include <dlfcn.h>

#include <adrenotools/driver.h>
#include <android_linker_ns.h>

extern "C" {

// 1 when the linker's private entry points were found: the loader can be used on this Android.
__attribute__((visibility("default"))) int mua3_driver_loader_ready() {
    return linkernsbypass_load_status() ? 1 : 0;
}

// The system's Vulkan library, opened so that it loads `driver_name` from `driver_dir` as the graphics driver
// (both null: the phone's own driver, through the same path). `hook_dir` is the app's native library folder.
// Null when it could not be opened.
__attribute__((visibility("default"))) void* mua3_open_vulkan(const char* hook_dir, const char* driver_dir, const char* driver_name) {
    const bool custom = driver_dir && driver_name;
    return adrenotools_open_libvulkan(RTLD_NOW, custom ? ADRENOTOOLS_DRIVER_CUSTOM : 0, nullptr, hook_dir,
                                      custom ? driver_dir : nullptr, custom ? driver_name : nullptr, nullptr, nullptr);
}

} // extern "C"
