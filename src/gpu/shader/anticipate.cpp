#include "gpu/shader/anticipate.h"

#include <atomic>
#include <mutex>
#include <utility>
#include <unordered_set>

namespace gpu::shader {
namespace {
std::mutex g_mutex;
std::vector<u64> g_queue;
std::unordered_set<u64> g_seen; // queued since the last take (the cache skips programs it already handled)
} // namespace

void AnticipatePrograms(std::span<const u64> data) {
    std::lock_guard lk(g_mutex);
    for (size_t i = 0; i < data.size(); i += 2) {
        if (!data[i])
            continue;
        // the Maxwell program header follows NVN's 0x30-byte blob header (as the encoder binds it)
        const u64 va = (data[i] + 0x30) & 0xFFFFFFFFFFull;
        if (g_queue.size() < (1u << 14) && g_seen.insert(va).second)
            g_queue.push_back(va);
    }
}

static std::atomic<bool> g_loading{false};
void NoteGameLoading() {
    g_loading = true;
}
bool GameLoading() {
    return g_loading;
}

namespace {
std::mutex g_stage_mutex;
std::string g_stage;
std::atomic<u32> g_stage_seq{0};
} // namespace
void NoteStage(const std::string& stage) {
    std::lock_guard lk(g_stage_mutex);
    if (stage != g_stage) {
        g_stage = stage;
        g_stage_seq.fetch_add(1, std::memory_order_release);
    }
}
std::pair<u32, std::string> CurrentStage() {
    std::lock_guard lk(g_stage_mutex);
    return {g_stage_seq.load(std::memory_order_relaxed), g_stage};
}
u32 StageSeq() {
    return g_stage_seq.load(std::memory_order_acquire);
}

std::vector<u64> TakeAnticipated() {
    std::lock_guard lk(g_mutex);
    g_seen.clear();
    return std::exchange(g_queue, {});
}

} // namespace gpu::shader
