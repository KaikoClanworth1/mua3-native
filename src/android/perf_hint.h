// Android's performance hints for the game's frame threads (see perf_hint.cpp). A test switch: MUA3_ADPF=1.
#pragma once

namespace android::perf_hint {

// Starts the reporting thread when the switch is on (call once, after the game started).
void Start();

} // namespace android::perf_hint
