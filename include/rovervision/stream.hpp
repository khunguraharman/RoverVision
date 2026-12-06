#pragma once

struct AVCodecContext;
struct AVFormatContext;

namespace rovervision {

int streamVideo(AVFormatContext& capture, int streamIndex, AVCodecContext& decoder,
                const char* videoDevice, const char* audioDevice);

}  // namespace rovervision
