#pragma once

struct AVCodecContext;
struct AVFormatContext;

namespace rovervision {

int streamVideo(AVFormatContext& capture, int streamIndex, AVCodecContext& decoder);

}  // namespace rovervision
