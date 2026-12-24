// Movie pictures on Android (src/android/video_android.cpp): the phone's H.264 decoder, for core/hle/video_output.cpp.
#pragma once
#include <vector>

#include "common/common.h"

namespace android_video {

// Starts decoding the video track of `path` (closing a movie that was open). False: no picture for this movie.
bool Open(const fs::path& path, u32& width, u32& height);
// The next picture as tight I420: Y (width x height), then U and V ((width+1)/2 x (height+1)/2 each). False at the end.
bool Next(std::vector<u8>& frame, u32& width, u32& height);
void Close();

} // namespace android_video
