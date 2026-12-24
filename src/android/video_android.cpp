// Movie pictures on Android: the phone's own H.264 decoder (the NDK's media codec), for core/hle/video_output.cpp.
//
// The game streams an .mp4 from its files; video_output.cpp decodes the same file on the host and writes each picture
// into the surface the game shows. On Windows that is Media Foundation, here AMediaExtractor reads the file's video
// track and AMediaCodec decodes it into memory. Pictures are handed over as tight I420 (the Y plane, then U, then V),
// the layout video_output.cpp already takes from FFmpeg.
#include "android/video_android.h"

#include <cstring>

#include <fcntl.h>
#include <unistd.h>

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>

namespace android_video {

namespace {

struct Decoder {
    AMediaExtractor* extractor = nullptr;
    AMediaCodec* codec = nullptr;
    bool input_done = false, output_done = false;
    // the decoder's output layout (it says so with a "format changed" answer before the first picture)
    int width = 0, height = 0, stride = 0, slice_height = 0, color = 0;
    int crop_left = 0, crop_top = 0, crop_right = -1, crop_bottom = -1;
    bool warned = false;
};

Decoder g;

constexpr int kPlanar = 19;     // COLOR_FormatYUV420Planar: Y, U, V planes
constexpr int kSemiPlanar = 21; // COLOR_FormatYUV420SemiPlanar: Y, then U V pairs
constexpr int kFlexible = 0x7F420888;

void ReadOutputFormat() {
    AMediaFormat* f = AMediaCodec_getOutputFormat(g.codec);
    if (!f)
        return;
    int32_t v = 0;
    if (AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_WIDTH, &v))
        g.width = v;
    if (AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_HEIGHT, &v))
        g.height = v;
    g.stride = AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_STRIDE, &v) && v > 0 ? v : g.width;
    g.slice_height = AMediaFormat_getInt32(f, "slice-height", &v) && v > 0 ? v : g.height;
    g.color = AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, &v) ? v : kSemiPlanar;
    g.crop_left = AMediaFormat_getInt32(f, "crop-left", &v) ? v : 0;
    g.crop_top = AMediaFormat_getInt32(f, "crop-top", &v) ? v : 0;
    g.crop_right = AMediaFormat_getInt32(f, "crop-right", &v) ? v : g.width - 1;
    g.crop_bottom = AMediaFormat_getInt32(f, "crop-bottom", &v) ? v : g.height - 1;
    LOG_INFO("Video", "decoder output: {}x{} (rows of {} bytes, {} rows), colour format {:#x}, picture {}x{}", g.width, g.height, g.stride,
             g.slice_height, g.color, g.crop_right - g.crop_left + 1, g.crop_bottom - g.crop_top + 1);
    AMediaFormat_delete(f);
}

// One decoded buffer into tight I420. False when the buffer is too small for what the format says.
bool Copy(const u8* src, size_t size, std::vector<u8>& out, u32& w_out, u32& h_out) {
    const int w = g.crop_right - g.crop_left + 1, h = g.crop_bottom - g.crop_top + 1;
    if (w <= 0 || h <= 0 || g.stride < g.crop_left + w || g.slice_height < g.crop_top + h)
        return false;
    const int cw = (w + 1) / 2, ch = (h + 1) / 2, cx = g.crop_left / 2, cy = g.crop_top / 2;
    const bool planar = g.color == kPlanar;
    if (!planar && g.color != kSemiPlanar && g.color != kFlexible && !g.warned) {
        g.warned = true;
        LOG_WARN("Video", "decoder colour format {:#x} is read as Y plus U V pairs", g.color);
    }
    const size_t luma = size_t(g.stride) * size_t(g.slice_height);
    const size_t cstride = planar ? size_t((g.stride + 1) / 2) : size_t(g.stride);
    const size_t crows = size_t((g.slice_height + 1) / 2);
    const size_t need = planar ? luma + cstride * crows + cstride * size_t(cy + ch - 1) + size_t(cx + cw)
                               : luma + cstride * size_t(cy + ch - 1) + size_t(2 * (cx + cw - 1) + 2);
    if (size < need)
        return false;
    out.resize(size_t(w) * h + 2 * size_t(cw) * ch);
    u8* d = out.data();
    for (int y = 0; y < h; y++, d += w)
        std::memcpy(d, src + size_t(g.crop_top + y) * g.stride + g.crop_left, size_t(w));
    u8* du = d;
    u8* dv = d + size_t(cw) * ch;
    if (planar) {
        const u8* u = src + luma;
        const u8* v = u + cstride * crows;
        for (int y = 0; y < ch; y++) {
            std::memcpy(du + size_t(y) * cw, u + size_t(cy + y) * cstride + cx, size_t(cw));
            std::memcpy(dv + size_t(y) * cw, v + size_t(cy + y) * cstride + cx, size_t(cw));
        }
    } else {
        for (int y = 0; y < ch; y++) {
            const u8* row = src + luma + size_t(cy + y) * cstride + size_t(2 * cx);
            u8* u = du + size_t(y) * cw;
            u8* v = dv + size_t(y) * cw;
            for (int x = 0; x < cw; x++) {
                u[x] = row[2 * x];
                v[x] = row[2 * x + 1];
            }
        }
    }
    w_out = u32(w);
    h_out = u32(h);
    return true;
}

} // namespace

void Close() {
    if (g.codec) {
        AMediaCodec_stop(g.codec);
        AMediaCodec_delete(g.codec);
    }
    if (g.extractor)
        AMediaExtractor_delete(g.extractor);
    g = Decoder{};
}

bool Open(const fs::path& path, u32& width, u32& height) {
    Close();
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        LOG_WARN("Video", "cannot open {}", path.string());
        return false;
    }
    const off64_t size = lseek64(fd, 0, SEEK_END);
    g.extractor = AMediaExtractor_new();
    const media_status_t st = AMediaExtractor_setDataSourceFd(g.extractor, fd, 0, size);
    close(fd); // (the extractor keeps its own copy)
    if (st != AMEDIA_OK) {
        LOG_WARN("Video", "{} is not a movie file the phone can read ({})", path.filename().string(), int(st));
        Close();
        return false;
    }
    const size_t tracks = AMediaExtractor_getTrackCount(g.extractor);
    for (size_t i = 0; i < tracks && !g.codec; i++) {
        AMediaFormat* f = AMediaExtractor_getTrackFormat(g.extractor, i);
        const char* mime = nullptr;
        if (f && AMediaFormat_getString(f, AMEDIAFORMAT_KEY_MIME, &mime) && mime && std::strncmp(mime, "video/", 6) == 0) {
            int32_t v = 0;
            if (AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_WIDTH, &v))
                g.width = v;
            if (AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_HEIGHT, &v))
                g.height = v;
            AMediaExtractor_selectTrack(g.extractor, i);
            g.codec = AMediaCodec_createDecoderByType(mime);
            AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, kFlexible); // (pictures in memory, 8-bit 4:2:0)
            if (!g.codec || AMediaCodec_configure(g.codec, f, nullptr, nullptr, 0) != AMEDIA_OK || AMediaCodec_start(g.codec) != AMEDIA_OK) {
                LOG_WARN("Video", "the phone's decoder for {} did not start ({})", mime, path.filename().string());
                AMediaFormat_delete(f);
                Close();
                return false;
            }
        }
        if (f)
            AMediaFormat_delete(f);
    }
    if (!g.codec || g.width <= 0 || g.height <= 0) {
        LOG_WARN("Video", "no video track in {}", path.filename().string());
        Close();
        return false;
    }
    g.stride = g.width, g.slice_height = g.height, g.color = kSemiPlanar;
    g.crop_right = g.width - 1, g.crop_bottom = g.height - 1;
    width = u32(g.width);
    height = u32(g.height);
    return true;
}

bool Next(std::vector<u8>& frame, u32& width, u32& height) {
    if (!g.codec || g.output_done)
        return false;
    for (int guard = 0; guard < 2000; guard++) { // (each round waits at most 10 ms: 20 s without a picture ends the movie)
        if (!g.input_done) {
            const ssize_t in = AMediaCodec_dequeueInputBuffer(g.codec, 0);
            if (in >= 0) {
                size_t cap = 0;
                u8* buf = AMediaCodec_getInputBuffer(g.codec, size_t(in), &cap);
                const ssize_t n = buf ? AMediaExtractor_readSampleData(g.extractor, buf, cap) : -1;
                if (n < 0) {
                    AMediaCodec_queueInputBuffer(g.codec, size_t(in), 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                    g.input_done = true;
                } else {
                    AMediaCodec_queueInputBuffer(g.codec, size_t(in), 0, size_t(n), u64(AMediaExtractor_getSampleTime(g.extractor)), 0);
                    AMediaExtractor_advance(g.extractor);
                }
            }
        }
        AMediaCodecBufferInfo info{};
        const ssize_t o = AMediaCodec_dequeueOutputBuffer(g.codec, &info, 10000);
        if (o >= 0) {
            bool got = false;
            if (info.size > 0) {
                size_t cap = 0;
                const u8* buf = AMediaCodec_getOutputBuffer(g.codec, size_t(o), &cap);
                if (buf && size_t(info.offset) + size_t(info.size) <= cap)
                    got = Copy(buf + info.offset, size_t(info.size), frame, width, height);
                if (!got && !g.warned) {
                    g.warned = true;
                    LOG_WARN("Video", "a decoded picture of {} bytes does not fit its format ({}x{}, rows of {})", info.size, g.width, g.height,
                             g.stride);
                }
            }
            if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM)
                g.output_done = true;
            AMediaCodec_releaseOutputBuffer(g.codec, size_t(o), false);
            if (got)
                return true;
            if (g.output_done)
                return false;
        } else if (o == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            ReadOutputFormat();
        }
    }
    g.output_done = true;
    return false;
}

} // namespace android_video
