#include "rovervision/preview_window.hpp"

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>

#include "rovervision/ffmpeg_error.hpp"

namespace rovervision {
namespace {

AVPixelFormat imageFormat(const XImage& image)
{
    const bool littleEndian = image.byte_order == LSBFirst;
    if (image.red_mask == 0xff0000 && image.green_mask == 0xff00 && image.blue_mask == 0xff) {
        if (image.bits_per_pixel == 32) {
            return littleEndian ? AV_PIX_FMT_BGR0 : AV_PIX_FMT_0RGB;
        }
        if (image.bits_per_pixel == 24) {
            return littleEndian ? AV_PIX_FMT_BGR24 : AV_PIX_FMT_RGB24;
        }
    }
    if (image.bits_per_pixel == 16 && image.red_mask == 0xf800 &&
        image.green_mask == 0x07e0 && image.blue_mask == 0x001f) {
        return littleEndian ? AV_PIX_FMT_RGB565LE : AV_PIX_FMT_RGB565BE;
    }
    return AV_PIX_FMT_NONE;
}

}  // namespace

int showPreview(AVFormatContext& capture, int streamIndex, AVCodecContext& decoder)
{
    const std::unique_ptr<Display, decltype(&XCloseDisplay)> display(XOpenDisplay(nullptr), XCloseDisplay);
    if (!display) {
        std::fputs("Could not open an X11 display for the preview.\n", stderr);
        return 1;
    }

    const int screen = DefaultScreen(display.get());
    const int width = decoder.width;
    const int height = decoder.height;
    const auto destroyImage = [](XImage* image) { XDestroyImage(image); };
    const std::unique_ptr<XImage, decltype(destroyImage)> image(
        XCreateImage(display.get(), DefaultVisual(display.get(), screen),
                     DefaultDepth(display.get(), screen), ZPixmap, 0, nullptr, width, height, 32, 0),
        destroyImage);
    const AVPixelFormat pixelFormat = image ? imageFormat(*image) : AV_PIX_FMT_NONE;
    if (pixelFormat == AV_PIX_FMT_NONE) {
        std::fputs("Unsupported X11 display pixel format.\n", stderr);
        return 1;
    }
    const auto imageBytes = static_cast<std::size_t>(image->bytes_per_line) * height;
    // Leave padding for wide writes during pixel conversion.
    image->data = static_cast<char*>(std::calloc(imageBytes + 64, 1));
    const auto freePacket = [](AVPacket* packet) { av_packet_free(&packet); };
    const auto freeFrame = [](AVFrame* frame) { av_frame_free(&frame); };
    const std::unique_ptr<AVPacket, decltype(freePacket)> packet(av_packet_alloc(), freePacket);
    const std::unique_ptr<AVFrame, decltype(freeFrame)> frame(av_frame_alloc(), freeFrame);
    const auto freeScaler = [](SwsContext* scaler) { sws_free_context(&scaler); };
    std::unique_ptr<SwsContext, decltype(freeScaler)> scaler(nullptr, freeScaler);
    if (!image->data || !packet || !frame) {
        return reportError("Could not allocate preview buffers", AVERROR(ENOMEM));
    }

    const Window window = XCreateSimpleWindow(display.get(), RootWindow(display.get(), screen),
                                              0, 0, width, height, 0, 0, 0);
    XStoreName(display.get(), window, "RoverVision Live View");
    XSelectInput(display.get(), window, ExposureMask | KeyPressMask);
    Atom closeWindow = XInternAtom(display.get(), "WM_DELETE_WINDOW", False);
    XSetWMProtocols(display.get(), window, &closeWindow, 1);
    XSizeHints sizeHints = {};
    sizeHints.flags = PMinSize | PMaxSize;
    sizeHints.min_width = sizeHints.max_width = width;
    sizeHints.min_height = sizeHints.max_height = height;
    XSetWMNormalHints(display.get(), window, &sizeHints);
    XMapWindow(display.get(), window);

    const auto drawFrame = [&] {
        XPutImage(display.get(), window, DefaultGC(display.get(), screen), image.get(),
                  0, 0, 0, 0, width, height);
        XFlush(display.get());
    };

    while (true) {
        while (XPending(display.get())) {
            XEvent event;
            XNextEvent(display.get(), &event);
            if ((event.type == ClientMessage && static_cast<Atom>(event.xclient.data.l[0]) == closeWindow) ||
                (event.type == KeyPress && XLookupKeysym(&event.xkey, 0) == XK_q)) {
                return 0;
            }
            if (event.type == Expose && event.xexpose.count == 0) {
                drawFrame();
            }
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

        result = avcodec_send_packet(&decoder, packet.get());
        av_packet_unref(packet.get());
        if (result < 0) {
            return reportError("Could not submit capture packet to decoder", result);
        }
        while ((result = avcodec_receive_frame(&decoder, frame.get())) >= 0) {
            scaler.reset(sws_getCachedContext(scaler.release(), frame->width, frame->height,
                                              static_cast<AVPixelFormat>(frame->format), width, height,
                                              pixelFormat, SWS_BILINEAR, nullptr, nullptr, nullptr));
            if (!scaler) {
                std::fputs("Could not initialize preview pixel conversion.\n", stderr);
                return 1;
            }
            std::uint8_t* destination[] = {reinterpret_cast<std::uint8_t*>(image->data), nullptr, nullptr, nullptr};
            const int strides[] = {image->bytes_per_line, 0, 0, 0};
            const int converted = sws_scale(scaler.get(), frame->data, frame->linesize, 0,
                                            frame->height, destination, strides);
            if (converted < 0) {
                return reportError("Could not convert capture frame", converted);
            }
            drawFrame();
            av_frame_unref(frame.get());
        }
        if (result != AVERROR(EAGAIN)) {
            return reportError("Could not decode capture frame", result);
        }
    }
}

}  // namespace rovervision
