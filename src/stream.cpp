#include "rovervision/stream.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
#include <vpx/vp8cx.h>
#include <vpx/vpx_encoder.h>
}

#include <rtc/track.hpp>
#include <rtc/global.hpp>

#include "audio_capture.hpp"
#include "ffmpeg_error.hpp"
#include "webrtc_server.hpp"

namespace rovervision {
namespace {

volatile std::sig_atomic_t stopping = 0;

void stopStreaming(int)
{
    stopping = 1;
}

class Vp8Encoder {
public:
    Vp8Encoder(int width, int height, std::chrono::steady_clock::time_point start)
        : image_(vpx_img_alloc(nullptr, VPX_IMG_FMT_I420, width & ~1, height & ~1, 32), vpx_img_free),
          start_(start)
    {
        if (!image_) {
            throw std::runtime_error("Could not allocate VP8 input image");
        }
        vpx_codec_enc_cfg_t config = {};
        auto* interface = vpx_codec_vp8_cx();
        check(vpx_codec_enc_config_default(interface, &config, 0), "configure VP8 encoder");
        config.g_w = image_->d_w;
        config.g_h = image_->d_h;
        config.g_timebase = {1, 1000};
        config.g_threads = 2;
        config.g_lag_in_frames = 0;
        config.rc_end_usage = VPX_CBR;
        config.rc_target_bitrate = std::max(600u, config.g_w * config.g_h / 500);
        config.kf_max_dist = 30;
        check(vpx_codec_enc_init(&codec_, interface, &config, 0), "open VP8 encoder");
        vpx_codec_control(&codec_, VP8E_SET_CPUUSED, 8);
    }

    ~Vp8Encoder()
    {
        vpx_codec_destroy(&codec_);
    }

    void send(const AVFrame& frame, const std::shared_ptr<rtc::Track>& track)
    {
        scaler_.reset(sws_getCachedContext(scaler_.release(), frame.width, frame.height,
                                          static_cast<AVPixelFormat>(frame.format), image_->d_w,
                                          image_->d_h, AV_PIX_FMT_YUV420P, SWS_BILINEAR,
                                          nullptr, nullptr, nullptr));
        if (!scaler_ || sws_scale(scaler_.get(), frame.data, frame.linesize, 0, frame.height,
                                  image_->planes, image_->stride) < 0) {
            throw std::runtime_error("Could not convert video for VP8");
        }

        const auto now = std::chrono::steady_clock::now();
        const auto timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(now - start_);
        const bool newViewer = lastTrack_.lock() != track;
        check(vpx_codec_encode(&codec_, image_.get(), timestamp.count(), 1,
                               newViewer ? VPX_EFLAG_FORCE_KF : 0, VPX_DL_REALTIME),
              "encode VP8 frame");
        lastTrack_ = track;

        vpx_codec_iter_t iterator = nullptr;
        while (const auto* packet = vpx_codec_get_cx_data(&codec_, &iterator)) {
            if (packet->kind != VPX_CODEC_CX_FRAME_PKT || !track->isOpen()) {
                continue;
            }
            rtc::FrameInfo info{std::chrono::duration<double>(timestamp)};
            info.isKeyFrame = (packet->data.frame.flags & VPX_FRAME_IS_KEY) != 0;
            try {
                track->sendFrame(static_cast<const std::byte*>(packet->data.frame.buf),
                                 packet->data.frame.sz, info);
            } catch (const std::exception&) {
                if (track->isOpen()) {
                    throw;
                }
            }
        }
    }

private:
    static void check(vpx_codec_err_t status, const char* action)
    {
        if (status != VPX_CODEC_OK) {
            throw std::runtime_error(std::string("Could not ") + action + ": " + vpx_codec_err_to_string(status));
        }
    }

    vpx_codec_ctx_t codec_ = {};
    std::unique_ptr<vpx_image_t, decltype(&vpx_img_free)> image_;
    std::unique_ptr<SwsContext, void (*)(SwsContext*)> scaler_{
        nullptr, [](SwsContext* context) { sws_free_context(&context); }};
    std::chrono::steady_clock::time_point start_;
    std::weak_ptr<rtc::Track> lastTrack_;
};

}  // namespace

int streamVideo(AVFormatContext& capture, int streamIndex, AVCodecContext& decoder,
                const char* videoDevice, const char* audioDevice)
{
    try {
        rtc::InitLogger(rtc::LogLevel::Warning);
        std::signal(SIGINT, stopStreaming);
        std::signal(SIGTERM, stopStreaming);
        const auto freePacket = [](AVPacket* packet) { av_packet_free(&packet); };
        const auto freeFrame = [](AVFrame* frame) { av_frame_free(&frame); };
        const std::unique_ptr<AVPacket, decltype(freePacket)> packet(av_packet_alloc(), freePacket);
        const std::unique_ptr<AVFrame, decltype(freeFrame)> frame(av_frame_alloc(), freeFrame);
        if (!packet || !frame) {
            return reportError("Could not allocate streaming buffers", AVERROR(ENOMEM));
        }

        const auto start = std::chrono::steady_clock::now();
        Vp8Encoder encoder(decoder.width, decoder.height, start);
        const std::string input = audioDevice ? audioDevice : findUsbCaptureAudio(videoDevice);
        std::unique_ptr<AudioCapture> audio;
        if (!input.empty()) {
            try {
                audio = std::make_unique<AudioCapture>(input.c_str());
                std::fprintf(stderr, "Streaming audio from ALSA input %s.\n", input.c_str());
            } catch (const std::exception& error) {
                if (audioDevice) {
                    throw;
                }
                std::fprintf(stderr, "%s. Streaming video only.\n", error.what());
            }
        } else {
            std::fputs("No matching USB audio input found. Use --audio ALSA_PCM to select one.\n",
                       stderr);
        }
        WebRtcServer server(static_cast<bool>(audio));
        std::fprintf(stderr, "WebRTC signaling is on TCP port %hu. Connect using RoverClientApp. Ctrl+C to stop.\n",
                     WebRtcServer::httpPort);
        while (!stopping) {
            if (audio) {
                audio->sendAvailable(server.openAudioTrack(), start);
            }
            int result = av_read_frame(&capture, packet.get());
            if (result == AVERROR(EAGAIN)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            if (result < 0) {
                return reportError("Could not read capture frame", result);
            }
            // V4L2 can return an empty packet after discarding a damaged frame.
            if (packet->stream_index != streamIndex || packet->size == 0) {
                av_packet_unref(packet.get());
                continue;
            }
            // Keep the decoder current even while no viewer is connected.
            result = avcodec_send_packet(&decoder, packet.get());
            av_packet_unref(packet.get());
            if (result < 0) {
                return reportError("Could not submit capture packet to decoder", result);
            }
            while ((result = avcodec_receive_frame(&decoder, frame.get())) >= 0) {
                if (auto track = server.openTrack()) {
                    encoder.send(*frame, track);
                }
                av_frame_unref(frame.get());
            }
            if (result != AVERROR(EAGAIN)) {
                return reportError("Could not decode capture frame", result);
            }
        }
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Could not stream: %s\n", error.what());
        return 1;
    }
}

}  // namespace rovervision
