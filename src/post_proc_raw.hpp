#pragma once
/**
 * post_proc_raw.hpp
 *
 * Lightweight alternative to PostProc that delivers the lores stream buffer
 * directly as raw YUV420 bytes, skipping the expensive YUV->RGB conversion
 * that post_proc.cpp normally performs.
 *
 * On a Pi Zero 2W the YUV->RGB conversion for a 320x180 frame at 15fps is
 * non-trivial CPU work. Since our LQ stream is going straight into an H264
 * encoder (h264_v4l2m2m) that accepts YUV420 natively, that conversion is
 * pure waste.
 *
 * Usage: instantiate PostProcRaw instead of PostProc when rawYuv=true.
 * The callback signature matches LowResRawCallback.
 */

#include <functional>
#include <cstdint>
#include <cstddef>
#include "libcamlite.hpp"
#include "core/rpicam_app.hpp"

namespace libcamlite {

using LowResRawCallback = std::function<void(uint8_t* mem, size_t size)>;

class PostProcRaw {
public:
    PostProcRaw(RPiCamApp* app, LowResRawCallback cb)
        : app_(app), callback_(cb) {}

    void Configure() {
        // Nothing to configure for raw pass-through
    }

    void Process(CompletedRequestPtr& request) {
        // Get the lores stream directly from the completed request
        Stream* lores = app_->LoresStream();
        if (!lores) return;

        // Map the buffer for CPU access
        BufferReadSync r(app_, request->buffers[lores]);
        const std::vector<libcamera::Span<uint8_t>> mem = r.Get();
        if (mem.empty()) return;

        // YUV420 planar: the buffer is contiguous width*height*3/2 bytes
        // Deliver it directly to the callback — zero conversion
        size_t totalSize = 0;
        for (auto& span : mem) totalSize += span.size();

        if (callback_) {
            callback_((uint8_t*)mem[0].data(), totalSize);
        }
    }

private:
    RPiCamApp* app_;
    LowResRawCallback callback_;
};

} // namespace libcamlite
