#include "rovervision/capture.hpp"

#include <cerrno>
#include <cstdio>
#include <memory>
#include <string>

#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <unistd.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavdevice/avdevice.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
}

#include "rovervision/ffmpeg_error.hpp"
#include "rovervision/preview_window.hpp"
#include "rovervision/stream.hpp"

namespace rovervision {
namespace {

int probeVideoCapture(const char* device)
{
    const int fd = open(device, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return AVERROR(errno);
    }

    v4l2_capability capability = {};
    int result;
    do {
        result = ioctl(fd, VIDIOC_QUERYCAP, &capability);
    } while (result < 0 && errno == EINTR);
    const int error = result < 0 ? AVERROR(errno) : 0;
    close(fd);
    if (error < 0) {
        return error;
    }

    // capabilities can describe the entire device, including its other video nodes.
    const auto caps = (capability.capabilities & V4L2_CAP_DEVICE_CAPS)
        ? capability.device_caps : capability.capabilities;
    return (caps & (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_VIDEO_CAPTURE_MPLANE)) &&
           (caps & V4L2_CAP_STREAMING);
}

const AVInputFormat* findVideoInput()
{
    avdevice_register_all();
    const AVInputFormat* input = av_find_input_format("video4linux2");
    if (!input) {
        std::fputs("The vendored FFmpeg build is missing Video4Linux2 support.\n", stderr);
    }
    return input;
}

template <typename Visitor>
int visitCaptureDevices(Visitor visit, bool& found)
{
    const AVInputFormat* input = findVideoInput();
    if (!input) {
        return 1;
    }

    AVDeviceInfoList* devices = nullptr;
    const int count = avdevice_list_input_sources(input, nullptr, nullptr, &devices);
    if (count < 0) {
        return reportError("Could not list video devices", count);
    }
    const auto freeDevices = [](AVDeviceInfoList* list) { avdevice_free_list_devices(&list); };
    const std::unique_ptr<AVDeviceInfoList, decltype(freeDevices)> deviceList(devices, freeDevices);
    for (int index = 0; index < count; ++index) {
        const AVDeviceInfo& device = *devices->devices[index];
        if (probeVideoCapture(device.device_name) > 0) {
            found = true;
            if (visit(device)) {
                break;
            }
        }
    }
    return 0;
}

template <typename Sink>
int runCapture(const char* device, const char* size, const char* format, Sink sink)
{
    const AVInputFormat* input = findVideoInput();
    if (!input) {
        return 1;
    }

    const int capability = probeVideoCapture(device);
    if (capability < 0) {
        return reportError("Could not open capture device", capability);
    }
    if (capability == 0) {
        std::fprintf(stderr, "%s does not provide a video stream for preview. Run --list to find capture devices.\n",
                     device);
        return 1;
    }

    AVDictionary* options = nullptr;
    int result = av_dict_set(&options, "framerate", "30", 0);
    if (result >= 0 && size) {
        result = av_dict_set(&options, "video_size", size, 0);
    }
    if (result >= 0 && format) {
        result = av_dict_set(&options, "input_format", format, 0);
    }
    if (result < 0) {
        av_dict_free(&options);
        return reportError("Could not set capture options", result);
    }

    AVFormatContext* context = avformat_alloc_context();
    if (!context) {
        av_dict_free(&options);
        return reportError("Could not allocate capture context", AVERROR(ENOMEM));
    }
    context->flags |= AVFMT_FLAG_NONBLOCK;
    result = avformat_open_input(&context, device, input, &options);
    av_dict_free(&options);
    if (result < 0) {
        return reportError("Could not open capture device", result);
    }
    const auto closeCapture = [](AVFormatContext* capture) { avformat_close_input(&capture); };
    const std::unique_ptr<AVFormatContext, decltype(closeCapture)> capture(context, closeCapture);

    const AVCodec* codec = nullptr;
    const int streamIndex = av_find_best_stream(capture.get(), AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    if (streamIndex < 0) {
        return reportError("Could not find a supported video stream", streamIndex);
    }
    AVStream& stream = *capture->streams[streamIndex];
    const auto freeDecoder = [](AVCodecContext* decoder) { avcodec_free_context(&decoder); };
    const std::unique_ptr<AVCodecContext, decltype(freeDecoder)> decoder(avcodec_alloc_context3(codec), freeDecoder);
    if (!decoder) {
        return reportError("Could not allocate decoder", AVERROR(ENOMEM));
    }
    result = avcodec_parameters_to_context(decoder.get(), stream.codecpar);
    if (result >= 0) {
        decoder->pkt_timebase = stream.time_base;
        decoder->thread_count = 1;
        result = avcodec_open2(decoder.get(), codec, nullptr);
    }
    if (result < 0) {
        return reportError("Could not initialize capture decoder", result);
    }

    std::fprintf(stderr, "%s: %dx%d", device, decoder->width, decoder->height);
    if (stream.avg_frame_rate.num > 0 && stream.avg_frame_rate.den > 0) {
        std::fprintf(stderr, " at %.2f fps", av_q2d(stream.avg_frame_rate));
    }
    std::fputc('\n', stderr);
    return sink(*capture, streamIndex, *decoder);
}

}  // namespace

int listDevices()
{
    bool found = false;
    const int status = visitCaptureDevices([](const AVDeviceInfo& device) {
        std::printf("%s  %s\n", device.device_name, device.device_description);
        return false;
    }, found);
    if (status == 0 && !found) {
        std::puts("No accessible video capture devices found.");
    }
    return status;
}

int preview(const char* device, const char* size, const char* format)
{
    return runCapture(device, size, format, showPreview);
}

int broadcast(const char* device, const char* size, const char* format, const char* audioDevice)
{
    const char* captureSize = size ? size : "640x480";
    const auto stream = [&](const char* videoDevice) {
        return runCapture(videoDevice, captureSize, format,
                          [&](AVFormatContext& capture, int index, AVCodecContext& decoder) {
            return streamVideo(capture, index, decoder, videoDevice, audioDevice);
        });
    };
    if (device) {
        return stream(device);
    }

    std::string firstDevice;
    bool found = false;
    const int status = visitCaptureDevices([&firstDevice](const AVDeviceInfo& input) {
        firstDevice = input.device_name;
        return true;
    }, found);
    if (status != 0) {
        return status;
    }
    if (!found) {
        std::fputs("No accessible video capture devices found. Connect a capture device and try again.\n",
                   stderr);
        return 1;
    }

    return stream(firstDevice.c_str());
}

}  // namespace rovervision
