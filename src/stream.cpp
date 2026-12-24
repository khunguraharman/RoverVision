#include "rovervision/stream.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
#ifdef ROVERVISION_ENABLE_H264
#include <x264.h>
#else
#include <vpx/vp8cx.h>
#include <vpx/vpx_encoder.h>
#endif
}

#include <rtc/track.hpp>
#include <rtc/global.hpp>

#include "rovervision/audio_capture.hpp"
#include "rovervision/remote_media.hpp"
#include "rovervision/ffmpeg_error.hpp"
#include "rovervision/webrtc_server.hpp"

namespace rovervision {
namespace {

volatile std::sig_atomic_t stopping = 0;

void stopStreaming(int)
{
    stopping = 1;
}

void sendEncodedFrame(const std::shared_ptr<rtc::Track>& track, const void* data, std::size_t size,
                      std::chrono::milliseconds timestamp, bool keyFrame)
{
    if (!track->isOpen()) {
        return;
    }
    rtc::FrameInfo info{std::chrono::duration<double>(timestamp)};
    info.isKeyFrame = keyFrame;
    try {
        track->sendFrame(static_cast<const std::byte*>(data), size, info);
    } catch (const std::exception&) {
        if (track->isOpen()) {
            throw;
        }
    }
}

#ifdef ROVERVISION_ENABLE_H264
class VideoEncoder {
public:
    VideoEncoder(int width, int height, std::chrono::steady_clock::time_point start)
        : width_(width & ~1), height_(height & ~1), start_(start)
    {
        x264_param_t params{};
        if (x264_param_default_preset(&params, "ultrafast", "zerolatency") < 0) {
            throw std::runtime_error("Could not configure H.264 encoder");
        }
        params.i_width = width_;
        params.i_height = height_;
        params.i_csp = X264_CSP_I420;
        params.i_fps_num = 30;
        params.i_fps_den = 1;
        params.i_timebase_num = 1;
        params.i_timebase_den = 1000;
        params.b_vfr_input = 1;
        params.i_threads = 2;
        params.i_keyint_max = 30;
        params.b_annexb = 1;
        params.b_repeat_headers = 1;
        params.rc.i_rc_method = X264_RC_ABR;
        params.rc.i_bitrate = std::max(600, width_ * height_ / 500);
        params.rc.i_vbv_max_bitrate = params.rc.i_bitrate;
        params.rc.i_vbv_buffer_size = params.rc.i_bitrate / 2;
        if (x264_param_apply_profile(&params, "baseline") < 0) {
            throw std::runtime_error("Could not apply H.264 baseline profile");
        }
        codec_.reset(x264_encoder_open(&params));
        if (!codec_) {
            throw std::runtime_error("Could not open H.264 encoder");
        }

        x264_nal_t* nals = nullptr;
        int count = 0;
        if (x264_encoder_headers(codec_.get(), &nals, &count) < 0) {
            throw std::runtime_error("Could not read H.264 encoder headers");
        }
        for (int i = 0; i < count; ++i) {
            if (nals[i].i_type == NAL_SPS && nals[i].i_payload >= 8) {
                // Skip the four-byte Annex B start code and the NAL header.
                const auto* sps = nals[i].p_payload + 5;
                char profile[7];
                std::snprintf(profile, sizeof(profile), "%02x%02x%02x",
                              unsigned(sps[0]), unsigned(sps[1]), unsigned(sps[2]));
                profileLevelId_ = profile;
                break;
            }
        }
        if (profileLevelId_.empty()) {
            throw std::runtime_error("Could not determine H.264 profile and level");
        }
        if (x264_picture_alloc(&image_, X264_CSP_I420, width_, height_) < 0) {
            throw std::runtime_error("Could not allocate H.264 input image");
        }
    }

    ~VideoEncoder() { x264_picture_clean(&image_); }

    const std::string& profileLevelId() const { return profileLevelId_; }

    void send(const AVFrame& frame, const std::shared_ptr<rtc::Track>& track)
    {
        scaler_.reset(sws_getCachedContext(scaler_.release(), frame.width, frame.height,
                                          static_cast<AVPixelFormat>(frame.format), width_, height_,
                                          AV_PIX_FMT_YUV420P, SWS_BILINEAR, nullptr, nullptr, nullptr));
        if (!scaler_ || sws_scale(scaler_.get(), frame.data, frame.linesize, 0, frame.height,
                                  image_.img.plane, image_.img.i_stride) < 0) {
            throw std::runtime_error("Could not convert video for H.264");
        }
        const auto timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start_);
        image_.i_pts = timestamp.count();
        image_.i_type = lastTrack_.lock() != track ? X264_TYPE_IDR : X264_TYPE_AUTO;

        x264_nal_t* nals = nullptr;
        int count = 0;
        x264_picture_t output{};
        const int bytes = x264_encoder_encode(codec_.get(), &nals, &count, &image_, &output);
        if (bytes < 0) {
            throw std::runtime_error("Could not encode H.264 frame");
        }
        if (bytes > 0) {
            // x264 returns all NAL units for the access unit in a contiguous buffer.
            sendEncodedFrame(track, nals[0].p_payload, bytes,
                             std::chrono::milliseconds(output.i_pts), output.b_keyframe);
            lastTrack_ = track;
        }
    }

private:
    int width_;
    int height_;
    std::chrono::steady_clock::time_point start_;
    std::unique_ptr<x264_t, decltype(&x264_encoder_close)> codec_{nullptr, x264_encoder_close};
    x264_picture_t image_{};
    std::unique_ptr<SwsContext, decltype(&sws_freeContext)> scaler_{nullptr, sws_freeContext};
    std::weak_ptr<rtc::Track> lastTrack_;
    std::string profileLevelId_;
};
#else
class VideoEncoder {
public:
    VideoEncoder(int width, int height, std::chrono::steady_clock::time_point start)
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

    ~VideoEncoder()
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
            if (packet->kind == VPX_CODEC_CX_FRAME_PKT) {
                sendEncodedFrame(track, packet->data.frame.buf, packet->data.frame.sz, timestamp,
                                 (packet->data.frame.flags & VPX_FRAME_IS_KEY) != 0);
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

#endif

class AudioWorker {
public:
    AudioWorker(WebRtcServer& server, AudioCapture* capture, std::chrono::steady_clock::time_point start)
        : worker_([this, &server, capture, start] {
            try {
                AudioPlayback playback;
                while (!done_) {
                    playback.poll(server.incoming(true));
                    if (capture) {
                        capture->sendAvailable(server.openAudioTrack(), start, playback);
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
            } catch (const std::exception& error) {
                std::fprintf(stderr, "Audio stopped: %s\n", error.what());
            }
        }) {}

    ~AudioWorker()
    {
        done_ = true;
        worker_.join();
    }

private:
    std::atomic<bool> done_{false};
    std::thread worker_;
};

}  // namespace

int listenForClient()
{
    try {
        rtc::InitLogger(rtc::LogLevel::Warning);
        std::signal(SIGINT, stopStreaming);
        std::signal(SIGTERM, stopStreaming);
        WebRtcServer server(false, {}, true);
        AudioWorker worker(server, nullptr, std::chrono::steady_clock::now());
        RemoteVideo video;
        std::fprintf(stderr, "Listening for H.264 WebRTC offers on TCP port %hu.\n", WebRtcServer::httpPort);
        while (!stopping && video.poll(server.incoming(false))) {
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Could not receive: %s\n", error.what());
        return 1;
    }
}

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
        VideoEncoder encoder(decoder.width, decoder.height, start);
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
#ifdef ROVERVISION_ENABLE_H264
        WebRtcServer server(static_cast<bool>(audio), encoder.profileLevelId());
#else
        WebRtcServer server(static_cast<bool>(audio));
#endif
        std::fprintf(stderr, "WebRTC signaling is on TCP port %hu. Connect using RoverClientApp. Ctrl+C to stop.\n",
                     WebRtcServer::httpPort);
        AudioWorker worker(server, audio.get(), start);
        RemoteVideo video;
        while (!stopping && video.poll(server.incoming(false))) {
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
