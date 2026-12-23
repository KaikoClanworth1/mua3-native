// The launcher's native side: installing the game from the player's own dump (loader/installer, the same code as the
// PC setup), checking the installed files, and what a picked file is. Called from io.github.kaikoclanworth1.mua3.Native.
#include <jni.h>

#include <atomic>
#include <thread>

#include "common/common.h"
#include "loader/installer.h"
#include "loader/verify.h"

namespace {

enum : int { kIdle = 0, kRunning = 1, kDone = 2, kFailed = 3, kCancelled = 4 };

loader::InstallProgress g_progress;
std::atomic<int> g_state{kIdle};
std::mutex g_mutex;
std::string g_message; // the error, or the result of the check that follows an install

std::string Str(JNIEnv* env, jstring s) {
    if (!s)
        return {};
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string out = c ? c : "";
    if (c)
        env->ReleaseStringUTFChars(s, c);
    return out;
}

void SetMessage(std::string m) {
    std::lock_guard lk(g_mutex);
    g_message = std::move(m);
}

} // namespace

extern "C" {

// Starts installing `files` (.nsp / .xci) with the keys in `keys` into `out`. False: one is already running.
JNIEXPORT jboolean JNICALL Java_io_github_kaikoclanworth1_mua3_Native_startInstall(JNIEnv* env, jclass, jobjectArray files, jstring keys,
                                                                                  jstring out) {
    int idle = g_state.load();
    if (idle == kRunning || !g_state.compare_exchange_strong(idle, kRunning))
        return JNI_FALSE;
    loader::InstallOptions opts;
    const jsize n = env->GetArrayLength(files);
    for (jsize i = 0; i < n; i++) {
        auto item = static_cast<jstring>(env->GetObjectArrayElement(files, i));
        opts.files.push_back(Str(env, item));
        env->DeleteLocalRef(item);
    }
    opts.keys_file = Str(env, keys);
    opts.output_dir = Str(env, out);
    g_progress.bytes_done = 0;
    g_progress.bytes_total = 0;
    g_progress.cancel = false;
    g_progress.SetStage("Starting");
    SetMessage({});
    std::thread([opts] {
        std::string error;
        bool ok = false;
        try {
            ok = loader::InstallGame(opts, g_progress, error);
        } catch (const std::exception& e) {
            error = e.what();
        }
        if (g_progress.cancel) {
            SetMessage("Cancelled.");
            g_state = kCancelled;
            return;
        }
        if (!ok) {
            LOG_ERROR("Install", "failed: {}", error);
            SetMessage(error.empty() ? "The install failed." : error);
            g_state = kFailed;
            return;
        }
        // As the PC setup does: a dump decrypted with a wrong key has the right files with garbage inside.
        g_progress.SetStage("Checking the installed files");
        const loader::DataCheck chk = loader::CheckGameData(opts.output_dir, false);
        for (const std::string& l : chk.lines)
            LOG_ERROR("Install", "check: {}", l);
        LOG_INFO("Install", "done: {} checks, {} failed", chk.checks, chk.failed);
        SetMessage(chk.Ok() ? std::string() : chk.Message());
        g_state = chk.Ok() ? kDone : kFailed;
    }).detach();
    return JNI_TRUE;
}

// "state<TAB>bytes done<TAB>bytes in all<TAB>stage<TAB>message"
JNIEXPORT jstring JNICALL Java_io_github_kaikoclanworth1_mua3_Native_installStatus(JNIEnv* env, jclass) {
    std::string message;
    {
        std::lock_guard lk(g_mutex);
        message = g_message;
    }
    const std::string s = fmt::format("{}\t{}\t{}\t{}\t{}", g_state.load(), g_progress.bytes_done.load(), g_progress.bytes_total.load(),
                                      g_progress.Stage(), message);
    return env->NewStringUTF(s.c_str());
}

JNIEXPORT void JNICALL Java_io_github_kaikoclanworth1_mua3_Native_cancelInstall(JNIEnv*, jclass) { g_progress.cancel = true; }

// The state back to idle once the launcher has shown the result.
JNIEXPORT void JNICALL Java_io_github_kaikoclanworth1_mua3_Native_clearInstall(JNIEnv*, jclass) {
    int s = g_state.load();
    if (s != kRunning)
        g_state.compare_exchange_strong(s, kIdle);
}

// What a picked dump is: "kind<TAB>title id<TAB>flags", flags of b (base game), u (update), d (DLC), x (another game).
JNIEXPORT jstring JNICALL Java_io_github_kaikoclanworth1_mua3_Native_classify(JNIEnv* env, jclass, jstring path) {
    std::string s = "unknown\t\t";
    try {
        const loader::DumpInfo d = loader::ClassifyDump(Str(env, path));
        s = fmt::format("{}\t{}\t{}{}{}{}", d.kind, d.title_id, d.base ? "b" : "", d.update ? "u" : "", d.dlc ? "d" : "", d.ours ? "" : "x");
    } catch (const std::exception&) {
    }
    return env->NewStringUTF(s.c_str());
}

JNIEXPORT jboolean JNICALL Java_io_github_kaikoclanworth1_mua3_Native_isInstalled(JNIEnv* env, jclass, jstring folder) {
    return loader::IsInstalled(Str(env, folder)) ? JNI_TRUE : JNI_FALSE;
}

// The full check of an installed game (about 16 MB read). Empty: all good; else the message for the player.
JNIEXPORT jstring JNICALL Java_io_github_kaikoclanworth1_mua3_Native_checkFiles(JNIEnv* env, jclass, jstring folder) {
    std::string s;
    try {
        const loader::DataCheck chk = loader::CheckGameData(Str(env, folder), false);
        if (!chk.Ok())
            s = chk.Message();
    } catch (const std::exception& e) {
        s = e.what();
    }
    return env->NewStringUTF(s.c_str());
}

} // extern "C"
