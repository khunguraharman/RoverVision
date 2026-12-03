#pragma once

struct AVCodecContext;
struct AVFormatContext;

namespace rovervision {

int showPreview(AVFormatContext& capture, int streamIndex, AVCodecContext& decoder);

}  // namespace rovervision
