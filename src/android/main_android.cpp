// MUA3 Native on Android: the runtime's entry (step 1 of docs/android_plan.md: no window yet, the game runs
// without a renderer and the log shows how far it gets).
#include <jni.h>

#include <chrono>
#include <string>
#include <thread>

#include <sys/system_properties.h>
#include <unistd.h>

#include "common/common.h"
#include "common/crash.h"
#include "core/config.h"
#include "core/kernel/kernel.h"
#include "core/system.h"
#include "gpu/gpu.h"
#include "gpu/nvn_encoder.h"
#include "gpu/renderer.h"
#include "loader/verify.h"

namespace {

std::string Prop(const char* name) {
    char v[PROP_VALUE_MAX]{};
    __system_property_get(name, v);
    return v;
}

void LogDevice() {
    LOG_INFO("Main", "MUA3 Native {} on {} {} (Android {}, SDK {}), chip {} {}", common::Version(), Prop("ro.product.manufacturer"),
             Prop("ro.product.model"), Prop("ro.build.version.release"), Prop("ro.build.version.sdk"),
             Prop("ro.soc.manufacturer"), Prop("ro.soc.model"));
    LOG_INFO("Main", "memory pages {} KB, {} CPUs, {} MB of RAM", sysconf(_SC_PAGESIZE) >> 10, sysconf(_SC_NPROCESSORS_ONLN),
             (u64(sysconf(_SC_PHYS_PAGES)) * u64(sysconf(_SC_PAGESIZE))) >> 20);
}

// Until the Vulkan renderer exists: takes the game's draws and shows nothing, so the game runs its frames.
class NullRenderer final : public gpu::Renderer {
public:
    void ClearColor(u32, const float[4]) override {}
    void ClearDepthStencil(bool, bool, float, u8) override {}
    void Draw() override { draws_++; }
    void Present(const gpu::PresentInfo&) override {
        const u64 n = ++frames_;
        const auto now = std::chrono::steady_clock::now();
        if (now - last_ >= std::chrono::seconds(5)) {
            const double s = std::chrono::duration<double>(now - last_).count();
            LOG_INFO("Null", "{} frames presented ({:.1f} a second), {:.0f} draws a frame", n, double(n - last_frames_) / s,
                     n > last_frames_ ? double(draws_ - last_draws_) / double(n - last_frames_) : 0.0);
            last_ = now, last_frames_ = n, last_draws_ = draws_;
        }
    }

private:
    u64 frames_ = 0, draws_ = 0, last_frames_ = 0, last_draws_ = 0;
    std::chrono::steady_clock::time_point last_ = std::chrono::steady_clock::now();
};

void Run(std::string folder) {
    if (chdir(folder.c_str()) != 0)
        return;
    common::RotateLog("mua3", 10);
    common::SetLogFile("mua3.log");
    LogDevice();

    core::Config cfg;
    cfg.Load("mua3.ini");
    if (!std::getenv("MUA3_SKIP_DATA_CHECK")) {
        const loader::DataCheck chk = loader::CheckGameData(cfg.game_dir, true);
        if (!chk.Ok()) {
            for (auto& l : chk.lines)
                LOG_ERROR("Main", "game data check failed: {}", l);
            LOG_ERROR("Main", "{}", chk.Message());
            return;
        }
        LOG_INFO("Main", "game data check: {} checks passed", chk.checks);
    }

    static core::System sys(cfg); // (lives as long as the process)
    std::string error;
    if (!sys.Load(error)) {
        LOG_ERROR("Main", "Load failed: {}", error);
        return;
    }
    static NullRenderer renderer;
    gpu::G().SetRenderer(&renderer);
    gpu::InstallNvnEncoder(gpu::G());
    sys.Start();
    for (int t = 1;; t++) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if (t % 10 == 0)
            sys.Kern().DumpAllThreads();
    }
}

} // namespace

extern "C" JNIEXPORT void JNICALL Java_io_github_kaikoclanworth1_mua3_BootActivity_nativeStart(JNIEnv* env, jclass, jstring folder,
                                                                                              jobjectArray extras) {
    const jsize n = env->GetArrayLength(extras);
    for (jsize i = 0; i + 1 < n; i += 2) {
        auto k = static_cast<jstring>(env->GetObjectArrayElement(extras, i));
        auto v = static_cast<jstring>(env->GetObjectArrayElement(extras, i + 1));
        const char* ks = env->GetStringUTFChars(k, nullptr);
        const char* vs = env->GetStringUTFChars(v, nullptr);
        setenv(ks, vs, 1);
        env->ReleaseStringUTFChars(k, ks);
        env->ReleaseStringUTFChars(v, vs);
    }
    const char* f = env->GetStringUTFChars(folder, nullptr);
    std::string dir = f;
    env->ReleaseStringUTFChars(folder, f);
    std::thread(Run, std::move(dir)).detach();
}
