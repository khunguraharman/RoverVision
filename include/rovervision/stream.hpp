#pragma once

struct AVCodecContext;
struct AVFormatContext;

namespace rovervision {

int listenForClient();

int streamVideo(AVFormatContext& capture, int streamIndex, AVCodecContext& decoder,
                const char* videoDevice, const char* audioDevice);

}  // namespace rovervision
