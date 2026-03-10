/**
 * frigate_stream.cpp
 *
 * Dual RTSP H264 streamer for Frigate.
 *
 *  HQ: 1920x1080 H264 from libcamlite hardware encoder -> remux to RTSP
 *  LQ:  320x180  raw YUV420 from ISP -> h264_v4l2m2m (Pi hw encoder)
 *                                     -> remux to RTSP
 *
 * The LQ stream is encoded in a dedicated thread using libavcodec with the
 * h264_v4l2m2m encoder (Pi's V4L2 hardware H264 encoder, same silicon as
 * used by rpicam-apps, just accessed through a different code path since
 * RPiCamEncoder only supports one stream at a time).
 *
 * CPU target: ~10-15% on Pi Zero 2W (no software encoding anywhere).
 *
 * Runtime requirement: MediaMTX must be running before this starts.
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
}

#include "libcamlite.hpp"

using namespace libcamlite;

// ═══════════════════════════════════════════════════════════════════════════
// Configuration
// ═══════════════════════════════════════════════════════════════════════════

static const std::string RTSP_USER = "tichef";
static const std::string RTSP_PASS = "didjeu";
static const std::string RTSP_HOST = "localhost";
static const int         RTSP_PORT = 8554;

static const int         HQ_WIDTH   = 1920;
static const int         HQ_HEIGHT  = 1080;
static const int         HQ_FPS     = 15;
static const std::string HQ_BITRATE = "2000000bps";
static const int         HQ_INTRA   = 50;
static const std::string HQ_PROFILE = "high";
static const std::string HQ_PATH    = "/hqstream";

static const int         LQ_WIDTH   = 320;
static const int         LQ_HEIGHT  = 180;
static const int         LQ_FPS     = 5; //HQ_FPS;  // lores follows main framerate
static const int         LQ_BITRATE = 500000;   // bits/sec
static const int         LQ_INTRA   = 30;
static const std::string LQ_PATH    = "/lqstream";

static const bool   HFLIP               = true;
static const bool   VFLIP               = true;
static const double STATS_INTERVAL_SECS = 5.0;

// ═══════════════════════════════════════════════════════════════════════════
// Helpers
// ═══════════════════════════════════════════════════════════════════════════

static std::string makeUrl(const std::string& path){
    return "rtsp://" + RTSP_USER + ":" + RTSP_PASS +
           "@" + RTSP_HOST + ":" + std::to_string(RTSP_PORT) + path;
}

static void avCheck(int ret, const char* ctx){
    if (ret < 0){
        char buf[128]; av_strerror(ret, buf, sizeof(buf));
        throw std::runtime_error(std::string(ctx) + ": " + buf);
    }
}

// ═══════════════════════════════════════════════════════════════════════════
// RtspRemuxer
// Receives ready-made H264 NALUs and pushes them to an RTSP server.
// Zero encoding — libavformat just wraps them in RTP/RTSP.
// Opens connection lazily on the first keyframe (which carries SPS/PPS
// because libcamlite sets inline_headers=true).
// ═══════════════════════════════════════════════════════════════════════════

class RtspRemuxer {
public:
    RtspRemuxer() = default;
    ~RtspRemuxer(){ close(); }
    RtspRemuxer(const RtspRemuxer&)            = delete;
    RtspRemuxer& operator=(const RtspRemuxer&) = delete;

    void open(const std::string& url, int fps, int width, int height){
        url_ = url; fps_ = fps; width_ = width; height_ = height;
    }

    void push(const uint8_t* data, size_t size,
              int64_t timestamp_us, bool keyframe){
        std::lock_guard<std::mutex> lk(mu_);
        if (!fmtCtx_){
            if (!keyframe) return;
            openContext(data, size);
            if (!fmtCtx_) return;
        }
        AVPacket* pkt     = av_packet_alloc();
        pkt->data         = (uint8_t*)data;
        pkt->size         = (int)size;
        pkt->stream_index = 0;
        pkt->pts = av_rescale_q(timestamp_us,
                                {1, 1000000},
                                fmtCtx_->streams[0]->time_base);
        pkt->dts          = pkt->pts;
        if (keyframe) pkt->flags |= AV_PKT_FLAG_KEY;
        // gemini optimisation because  no audio no interleave
	//av_interleaved_write_frame(fmtCtx_, pkt);
	av_write_frame(fmtCtx_, pkt);
	// end mod
        av_packet_free(&pkt);
    }

    void close(){
        std::lock_guard<std::mutex> lk(mu_);
        if (!fmtCtx_) return;
        av_write_trailer(fmtCtx_);
        if (!(fmtCtx_->oformat->flags & AVFMT_NOFILE))
            avio_closep(&fmtCtx_->pb);
        avformat_free_context(fmtCtx_);
        fmtCtx_ = nullptr;
    }

private:
    std::string      url_;
    int              fps_ = 0, width_ = 0, height_ = 0;
    AVFormatContext* fmtCtx_ = nullptr;
    std::mutex       mu_;

    void openContext(const uint8_t* firstNal, size_t nalSize){
        int ret = avformat_alloc_output_context2(
            &fmtCtx_, nullptr, "rtsp", url_.c_str());
        if (ret < 0){ avErr("alloc_output_context", ret); fmtCtx_=nullptr; return; }

        av_opt_set(fmtCtx_->priv_data, "rtsp_transport", "udp", 0);

        AVStream* st = avformat_new_stream(fmtCtx_, nullptr);
        if (!st){ fprintf(stderr,"new_stream failed\n"); return; }

        st->codecpar->codec_type     = AVMEDIA_TYPE_VIDEO;
        st->codecpar->codec_id       = AV_CODEC_ID_H264;
        st->codecpar->width          = width_;
        st->codecpar->height         = height_;
        st->codecpar->extradata      = (uint8_t*)av_mallocz(
            nalSize + AV_INPUT_BUFFER_PADDING_SIZE);
        memcpy(st->codecpar->extradata, firstNal, nalSize);
        st->codecpar->extradata_size = (int)nalSize;
        st->time_base                = {1, fps_ * 1000};

        if (!(fmtCtx_->oformat->flags & AVFMT_NOFILE)){
            ret = avio_open(&fmtCtx_->pb, url_.c_str(), AVIO_FLAG_WRITE);
            if (ret < 0){ avErr("avio_open", ret); return; }
        }
        ret = avformat_write_header(fmtCtx_, nullptr);
        if (ret < 0) avErr("write_header", ret);
    }

    static void avErr(const char* ctx, int ret){
        char buf[128]; av_strerror(ret, buf, sizeof(buf));
        fprintf(stderr, "[remux] %s: %s\n", ctx, buf);
    }
};

// ═══════════════════════════════════════════════════════════════════════════
// LqEncoder
//
// Receives raw YUV420 frames on the calling thread, encodes them with
// h264_v4l2m2m (Pi hardware H264 encoder) in a dedicated worker thread,
// and forwards H264 NALUs to an RtspRemuxer.
//
// Why a separate thread: v4l2m2m encoding is asynchronous — avcodec_send_frame
// queues the frame to the kernel driver, and avcodec_receive_packet collects
// the result. Running this in the libcamlite ISP callback thread would stall
// the ISP. The worker thread drains the encoder output independently.
// ═══════════════════════════════════════════════════════════════════════════

class LqEncoder {
public:
    LqEncoder() = default;
    ~LqEncoder(){ stop(); }
    LqEncoder(const LqEncoder&)            = delete;
    LqEncoder& operator=(const LqEncoder&) = delete;

    void open(RtspRemuxer* remuxer,
              int width, int height, int fps, int bitrate, int gopSize){
        remuxer_ = remuxer;
        width_   = width;
        height_  = height;
        fps_     = fps;

        // Try hardware encoder first, fall back to software
        const char* encoderNames[] = {"h264_v4l2m2m", "libx264", nullptr};
        const AVCodec* codec = nullptr;
        for (int i = 0; encoderNames[i]; i++){
            codec = avcodec_find_encoder_by_name(encoderNames[i]);
            if (codec){ fprintf(stderr,"[LQ] encoder: %s\n", codec->name); break; }
        }
        if (!codec) throw std::runtime_error("No H264 encoder found");

        encCtx_ = avcodec_alloc_context3(codec);
        if (!encCtx_) throw std::runtime_error("avcodec_alloc_context3");

        encCtx_->width        = width;
        encCtx_->height       = height;
        encCtx_->pix_fmt      = AV_PIX_FMT_YUV420P;
        encCtx_->time_base    = {1, fps};
        encCtx_->framerate    = {fps, 1};
        encCtx_->bit_rate     = bitrate;
        encCtx_->gop_size     = gopSize;
        encCtx_->max_b_frames = 0;
	// from gemini
	// Minimize internal FFmpeg buffering
	//encCtx_->thread_count = 1; // Pi Zero 2W has 4 cores, but 1 is enough for this
	//encCtx_->flags |= AV_CODEC_FLAG_LOW_DELAY;

        if (std::string(codec->name) == "libx264"){
            av_opt_set(encCtx_->priv_data, "preset", "ultrafast", 0);
            av_opt_set(encCtx_->priv_data, "tune",   "zerolatency", 0);
        }
        avCheck(avcodec_open2(encCtx_, codec, nullptr), "avcodec_open2 LQ");

        running_   = true;
        frameIdx_  = 0;
        worker_    = std::thread(&LqEncoder::drainLoop, this);
    }

    // Called from the libcamlite ISP callback thread.
    // Copies the YUV frame into a queue and returns immediately.
    void pushFrame(const uint8_t* data, size_t size){
        if (!encCtx_) return;

        // Copy the frame bytes (the callback buffer is transient)
        std::vector<uint8_t> buf(data, data + size);

        {
            std::lock_guard<std::mutex> lk(mu_);
            // Drop frames if queue is too deep (encoder falling behind)
            if (queue_.size() < 4)
                queue_.push({std::move(buf), frameIdx_++});
        }
        cv_.notify_one();
    }

    void stop(){
        if (!running_) return;
        {
            std::lock_guard<std::mutex> lk(mu_);
            running_ = false;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
        if (encCtx_){ avcodec_free_context(&encCtx_); encCtx_ = nullptr; }
    }

private:
    struct Frame { std::vector<uint8_t> data; int64_t idx; };

    RtspRemuxer*     remuxer_ = nullptr;
    AVCodecContext*  encCtx_  = nullptr;
    int width_ = 0, height_ = 0, fps_ = 0;
    int64_t frameIdx_ = 0;

    std::queue<Frame>       queue_;
    std::mutex              mu_;
    std::condition_variable cv_;
    std::thread             worker_;
    bool                    running_ = false;

    // Worker thread: dequeues frames, sends to encoder, collects packets
    void drainLoop(){
        while (true){
            Frame frame;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this]{ return !queue_.empty() || !running_; });
                if (queue_.empty() && !running_) break;
                if (queue_.empty()) continue;
                frame = std::move(queue_.front());
                queue_.pop();
            }
            encodeFrame(frame);
        }
        // Flush encoder
        flushEncoder();
    }

    void encodeFrame(const Frame& f){
        AVFrame* avf  = av_frame_alloc();
        avf->format   = AV_PIX_FMT_YUV420P;
        avf->width    = width_;
        avf->height   = height_;
        avf->pts      = f.idx;

        int ySize         = width_ * height_;
        int uvSize        = ySize / 4;
        avf->data[0]      = (uint8_t*)f.data.data();
        avf->data[1]      = (uint8_t*)f.data.data() + ySize;
        avf->data[2]      = (uint8_t*)f.data.data() + ySize + uvSize;
        avf->linesize[0]  = width_;
        avf->linesize[1]  = width_ / 2;
        avf->linesize[2]  = width_ / 2;

        if (avcodec_send_frame(encCtx_, avf) < 0){
            av_frame_free(&avf);
            return;
        }
        av_frame_free(&avf);
        collectPackets();
    }

    void flushEncoder(){
        avcodec_send_frame(encCtx_, nullptr);
        collectPackets();
    }

    void collectPackets(){
        AVPacket* pkt = av_packet_alloc();
        while (avcodec_receive_packet(encCtx_, pkt) == 0){
            bool keyframe = pkt->flags & AV_PKT_FLAG_KEY;
            // Convert pts from encoder timebase {1,fps} to microseconds
            int64_t ts_us = pkt->pts * 1000000 / fps_;
            remuxer_->push(pkt->data, pkt->size, ts_us, keyframe);
            av_packet_unref(pkt);
        }
        av_packet_free(&pkt);
    }
};

// ═══════════════════════════════════════════════════════════════════════════
// FrigateStreamer
// ═══════════════════════════════════════════════════════════════════════════

class FrigateStreamer {
public:
    FrigateStreamer()
        : hqFrames_(0), lqFrames_(0),
          lastStats_(std::chrono::steady_clock::now()) {}

    void setup(){
        using namespace std::placeholders;

        libcam_.setTransform(HFLIP, VFLIP);

        // HQ: hardware H264 from libcamlite -> remux
        H264Params hqCfg;
        hqCfg.stream.width     = HQ_WIDTH;
        hqCfg.stream.height    = HQ_HEIGHT;
        hqCfg.stream.framerate = HQ_FPS;
        hqCfg.bitrate          = HQ_BITRATE;
        hqCfg.intraPeriod      = HQ_INTRA;
        hqCfg.profile          = HQ_PROFILE;
        libcam_.setupH264Stream(hqCfg,
            std::bind(&FrigateStreamer::onHqH264, this, _1, _2, _3, _4));

        // LQ: raw YUV420 from ISP, no RGB conversion
        LowResParams lqCfg;
        lqCfg.stream.width  = LQ_WIDTH;
        lqCfg.stream.height = LQ_HEIGHT;
        libcam_.setupLowresRawStream(lqCfg,
            std::bind(&FrigateStreamer::onLqYuv, this, _1, _2));

        // HQ remuxer: lazy open on first keyframe
        hqRemuxer_.open(makeUrl(HQ_PATH), HQ_FPS, HQ_WIDTH, HQ_HEIGHT);

        // LQ: hardware encoder + remuxer
        lqRemuxer_.open(makeUrl(LQ_PATH), LQ_FPS, LQ_WIDTH, LQ_HEIGHT);
        lqEncoder_.open(&lqRemuxer_,
                        LQ_WIDTH, LQ_HEIGHT, LQ_FPS, LQ_BITRATE, LQ_INTRA);

        printf("\n  FrigateStreamer ready\n");
        printf("  HQ  %dx%d @%dfps  -> %s\n",
               HQ_WIDTH, HQ_HEIGHT, HQ_FPS, makeUrl(HQ_PATH).c_str());
        printf("  LQ  %dx%d @%dfps  -> %s\n",
               LQ_WIDTH, LQ_HEIGHT, LQ_FPS, makeUrl(LQ_PATH).c_str());
        printf("  hflip=%d vflip=%d (ISP, zero CPU)\n\n", HFLIP, VFLIP);
    }

    void run()  { libcam_.start(/*detach=*/true); }

    void stop(){
        printf("\n[signal] shutting down...\n");
        libcam_.stop();
        lqEncoder_.stop();
        hqRemuxer_.close();
        lqRemuxer_.close();
        printf("[signal] done.\n");
    }

private:
    LibCamLite  libcam_;
    RtspRemuxer hqRemuxer_;
    RtspRemuxer lqRemuxer_;
    LqEncoder   lqEncoder_;

    std::atomic<unsigned int> hqFrames_;
    std::atomic<unsigned int> lqFrames_;
    std::chrono::time_point<std::chrono::steady_clock> lastStats_;

    void onHqH264(uint8_t* mem, size_t size, int64_t ts_us, bool keyframe){
        hqRemuxer_.push(mem, size, ts_us, keyframe);
        ++hqFrames_;
       // maybeStats();
    }

    void onLqYuv(uint8_t* mem, size_t size){
        lqEncoder_.pushFrame(mem, size);
        ++lqFrames_;
    }

    void maybeStats(){
        auto now = std::chrono::steady_clock::now();
        double dt = std::chrono::duration<double>(now - lastStats_).count();
        if (dt >= STATS_INTERVAL_SECS){
            printf("[stats] HQ %.1f fps | LQ %.1f fps\n",
                   hqFrames_.load() / dt, lqFrames_.load() / dt);
            hqFrames_ = 0;
            lqFrames_ = 0;
            lastStats_ = now;
        }
    }
};

// ═══════════════════════════════════════════════════════════════════════════
// Signal handling + main
// ═══════════════════════════════════════════════════════════════════════════

static FrigateStreamer* g_streamer = nullptr;
static std::atomic<bool> g_running{true};

static void onSignal(int signum){
    printf("\n[signal] caught %d\n", signum);
    g_running = false;
    if (g_streamer) g_streamer->stop();
}

int main(){
    av_log_set_level(AV_LOG_ERROR);

    try {
        FrigateStreamer streamer;
        g_streamer = &streamer;

        std::signal(SIGINT,  onSignal);
        std::signal(SIGTERM, onSignal);

        streamer.setup();
        streamer.run();

        while (g_running)
            std::this_thread::sleep_for(std::chrono::milliseconds(200));

        g_streamer = nullptr;
    } catch (const std::exception& e){
        fprintf(stderr, "Fatal: %s\n", e.what());
        return 1;
    }
    return 0;
}
