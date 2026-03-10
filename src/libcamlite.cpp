#include "libcamlite.hpp"

#include <functional>
#include <thread>

#include "core/rpicam_app.hpp"
#include "core/rpicam_encoder.hpp"

#include "post_proc.hpp"

#include <libcamera/transform.h>

namespace libcamlite {

class LibCamLite::Impl {
	friend LibCamLite;

	Impl(): app(std::make_unique<RPiCamEncoder>()),
		running(false), transform(libcamera::Transform::Identity), rawYuv(false) {}

	std::unique_ptr<RPiCamEncoder> app;

	std::unique_ptr<H264Params> h264Params;
	H264Callback h264Callback;

	std::unique_ptr<LowResParams> lowResParams;
	LowResCallback    lowResCallback;  // original: RGB via PostProc
	LowResRawCallback lowResRawCallback; // new: raw YUV420, no conversion

	std::unique_ptr<PostProc> proc;
	std::unique_ptr<std::thread> runner;
	bool running;
	libcamera::Transform transform;
	bool rawYuv; // true = deliver YUV420 directly, bypassing PostProc

	void run();
	void deliverLoresRaw(CompletedRequestPtr &completed_request);
};

LibCamLite::LibCamLite():impl(new Impl){}

void LibCamLite::setTransform(bool hflip, bool vflip){
	int t = static_cast<int>(libcamera::Transform::Identity);
	if (hflip) t |= static_cast<int>(libcamera::Transform::HFlip);
	if (vflip) t |= static_cast<int>(libcamera::Transform::VFlip);
	impl->transform = static_cast<libcamera::Transform>(t);
}

// Original API: RGB callback via PostProc (kept for backward compatibility)
void LibCamLite::setupLowresStream(LowResParams lowresParams, LowResCallback callback){
	impl->lowResParams   = std::make_unique<LowResParams>(lowresParams);
	impl->lowResCallback = callback;
	impl->rawYuv         = false;
}

// New API: raw YUV420 callback, no PostProc, no RGB conversion
void LibCamLite::setupLowresRawStream(LowResParams lowresParams, LowResRawCallback callback){
	impl->lowResParams      = std::make_unique<LowResParams>(lowresParams);
	impl->lowResRawCallback = callback;
	impl->rawYuv            = true;
}

void LibCamLite::setupH264Stream(H264Params h264Params, H264Callback callback){
	impl->h264Params   = std::make_unique<H264Params>(h264Params);
	impl->h264Callback = callback;
}

void LibCamLite::start(bool detach){
	VideoOptions *options = impl->app->GetOptions();
	int argc = 1;
	const char* argv[] = {"libcamlite", nullptr};
	options->Parse(argc, (char**)argv);

	TimeVal<std::chrono::milliseconds> tv;
	tv.set("0sec");
	options->Set().timeout           = tv;
	options->Set().segment           = 0;
	options->Set().roi               = "0,0,0,0";
	options->Set().viewfinder_height = 0;
	options->Set().afMode            = "default";
	options->Set().afWindow          = "0,0,0,0";
	options->Set().hdr               = false;
	options->Set().sharpness         = 1;
	options->Set().qt_preview        = false;
	options->Set().preview           = "0,0,0,0";
	options->Set().denoise           = "auto";
	options->Set().codec             = "h264";
	options->Set().metering          = "centre";
	options->Set().exposure          = "normal";
	options->Set().contrast          = 1;
	options->Set().saturation        = 1;
	options->Set().afRange           = "normal";
	options->Set().afSpeed           = "normal";
	options->Set().inline_headers    = true;
	// Flip applied in the ISP via libcamera Transform — zero CPU cost
	options->Set().transform         = impl->transform;

	if (impl->lowResParams){
		options->Set().lores_width  = impl->lowResParams->stream.width;
		options->Set().lores_height = impl->lowResParams->stream.height;

		if (!impl->rawYuv){
			// Original path: PostProc converts YUV->RGB
			impl->proc = std::make_unique<PostProc>(impl->app.get(),
			                                        impl->lowResCallback);
		}
		// rawYuv path: no PostProc, handled directly in run()
	}

	if (impl->h264Params){
		options->Set().framerate = impl->h264Params->stream.framerate;
		options->Set().width     = impl->h264Params->stream.width;
		options->Set().height    = impl->h264Params->stream.height;
		options->Set().intra     = impl->h264Params->intraPeriod;
		options->Set().profile   = impl->h264Params->profile;
		Bitrate bitrate;
		bitrate.set(impl->h264Params->bitrate);
		options->Set().bitrate   = bitrate;

		std::function<void(void*, size_t, int64_t, bool)> cb =
			[this](void* mem, size_t size, int64_t timestamp_us, bool keyframe){
				impl->h264Callback((uint8_t*)mem, size, timestamp_us, keyframe);
			};
		impl->app->SetEncodeOutputReadyCallback(cb);
	}

	impl->app->OpenCamera();
	impl->app->ConfigureVideo(RPiCamEncoder::FLAG_VIDEO_NONE);
	impl->app->StartEncoder();
	impl->app->StartCamera();
	if (impl->proc){
		impl->proc->Configure();
	}

	impl->running = true;
	impl->runner = std::make_unique<std::thread>([this]() { impl->run(); });
	if (!detach){
		impl->runner->join();
	}
}

// Read the lores buffer directly as raw YUV420 and fire the callback.
// Bypasses PostProc's YUV->RGB conversion entirely.
void LibCamLite::Impl::deliverLoresRaw(CompletedRequestPtr &completed_request){
	libcamera::Stream *lores = app->LoresStream();
	if (!lores) return;

	BufferReadSync r(app.get(), completed_request->buffers[lores]);
	const std::vector<libcamera::Span<uint8_t>> mem = r.Get();
	if (mem.empty()) return;

	// YUV420 is contiguous: Y plane then U then V
	// Total size = width * height * 3 / 2
	size_t totalSize = 0;
	for (auto &span : mem) totalSize += span.size();

	lowResRawCallback((uint8_t*)mem[0].data(), totalSize);
}

void LibCamLite::Impl::run(){
	while (running) {
		RPiCamEncoder::Msg msg = app->Wait();
		if (msg.type == RPiCamApp::MsgType::Timeout)
		{
			LOG_ERROR("ERROR: Device timeout detected, attempting a restart!!!");
			app->StopCamera();
			app->StartCamera();
			continue;
		}
		if (msg.type == RPiCamEncoder::MsgType::Quit)
			return;
		else if (msg.type != RPiCamEncoder::MsgType::RequestComplete)
			throw std::runtime_error("unrecognised message!");

		CompletedRequestPtr &completed_request = std::get<CompletedRequestPtr>(msg.payload);

		if (proc){
			// Original RGB path
			proc->Process(completed_request);
		} else if (rawYuv && lowResRawCallback){
			// Raw YUV420 path — no conversion
			deliverLoresRaw(completed_request);
		}

		app->EncodeBuffer(completed_request, app->VideoStream());
	}
}

void LibCamLite::stop(){
	impl->running = false;
	impl->app->StopCamera();
	impl->app->StopEncoder();
	impl->runner->join();
}

} // namespace libcamlite
