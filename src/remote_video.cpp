#include "rovervision/remote_media.hpp"

#include <SDL3/SDL.h>
#include <cstring>
#include <cstdio>
#include <stdexcept>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

namespace rovervision {

struct RemoteVideo::Display {
    AVCodecContext* decoder = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    SwsContext* scale = nullptr;
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    SDL_Texture* texture = nullptr;
    int width = 0, height = 0;
    bool yuv = false;

    ~Display()
    {
        SDL_DestroyTexture(texture);
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        sws_freeContext(scale);
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&decoder);
    }

    void start()
    {
        const auto* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
        decoder = avcodec_alloc_context3(codec);
        if (!codec || !decoder || !frame || !packet) {
            throw std::runtime_error("Cannot allocate H.264 decoder");
        }
        decoder->max_pixels = 4096 * 2304;
        decoder->thread_count = 2;
        decoder->thread_type = FF_THREAD_SLICE;
        if (avcodec_open2(decoder, codec, nullptr) < 0) {
            throw std::runtime_error("Cannot start H.264 decoder");
        }
        if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
            throw std::runtime_error(SDL_GetError());
        }
    }

    void render()
    {
        if (!window && !SDL_CreateWindowAndRenderer("RoverClientApp", frame->width, frame->height,
                                                    SDL_WINDOW_RESIZABLE, &window, &renderer)) {
            throw std::runtime_error(SDL_GetError());
        }
        const bool planar = frame->format == AV_PIX_FMT_YUV420P;
        if (width != frame->width || height != frame->height || yuv != planar) {
            width = frame->width;
            height = frame->height;
            yuv = planar;
            SDL_DestroyTexture(texture);
            texture = SDL_CreateTexture(renderer, yuv ? SDL_PIXELFORMAT_IYUV : SDL_PIXELFORMAT_BGRA32,
                                        SDL_TEXTUREACCESS_STREAMING,
                                        width, height);
            if (!texture || !SDL_SetRenderLogicalPresentation(renderer, width, height,
                                                               SDL_LOGICAL_PRESENTATION_LETTERBOX)) {
                throw std::runtime_error(SDL_GetError());
            }
        }
        if (yuv) {
            if (!SDL_UpdateYUVTexture(texture, nullptr, frame->data[0], frame->linesize[0],
                                      frame->data[1], frame->linesize[1], frame->data[2], frame->linesize[2])) {
                throw std::runtime_error(SDL_GetError());
            }
        } else {
            convert();
        }
        if (!SDL_RenderClear(renderer) || !SDL_RenderTexture(renderer, texture, nullptr, nullptr) ||
            !SDL_RenderPresent(renderer)) {
            throw std::runtime_error(SDL_GetError());
        }
        if (!presented) {
            std::fprintf(stderr, "Displaying incoming H.264 video (%dx%d) with SDL3.\n", width, height);
            presented = true;
        }
    }

    bool presented = false;

    void convert()
    {
        scale = sws_getCachedContext(scale, width, height, static_cast<AVPixelFormat>(frame->format),
                                     width, height, AV_PIX_FMT_BGRA, SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
        if (!scale) {
            throw std::runtime_error("Unsupported decoded pixel format");
        }
        void* pixels = nullptr;
        int pitch = 0;
        if (!SDL_LockTexture(texture, nullptr, &pixels, &pitch)) {
            throw std::runtime_error(SDL_GetError());
        }
        uint8_t* planes[] = {static_cast<uint8_t*>(pixels), nullptr, nullptr, nullptr};
        int strides[] = {pitch, 0, 0, 0};
        const int rows = sws_scale(scale, frame->data, frame->linesize, 0, height, planes, strides);
        SDL_UnlockTexture(texture);
        if (rows != height) {
            throw std::runtime_error("Incomplete H.264 pixel conversion");
        }
    }

    void decode(const IncomingFrames::Frame& data)
    {
        // FFmpeg requires zero padding after the Annex B access unit.
        if (av_new_packet(packet, static_cast<int>(data.size())) < 0) {
            throw std::bad_alloc();
        }
        std::memcpy(packet->data, data.data(), data.size());
        const int result = avcodec_send_packet(decoder, packet);
        av_packet_unref(packet);
        if (result >= 0) {
            while (avcodec_receive_frame(decoder, frame) == 0) {
                render();
                av_frame_unref(frame);
            }
        }
    }
};

RemoteVideo::RemoteVideo() = default;
RemoteVideo::~RemoteVideo() = default;

bool RemoteVideo::poll(const std::shared_ptr<IncomingFrames>& frames)
{
    if (frames != frames_) {
        display_.reset();
        frames_ = frames;
        disabled_ = false;
    }
    if (!frames || disabled_) {
        return true;
    }
    try {
        auto data = frames->pop();
        if (!display_ && !data.empty()) {
            display_ = std::make_unique<Display>();
            display_->start();
        }
        if (display_) {
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
                    return false;
                }
            }
            if (!data.empty()) {
                display_->decode(data);
            }
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Incoming video disabled: %s\n", error.what());
        display_.reset();
        disabled_ = true;
    }
    return true;
}

}  // namespace rovervision
