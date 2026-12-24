#pragma once

#include <cstdio>

extern "C" {
#include <libavutil/error.h>
}

namespace rovervision {

inline int reportError(const char* action, int error)
{
    char message[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(error, message, sizeof(message));
    std::fprintf(stderr, "%s: %s\n", action, message);
    return 1;
}

}  // namespace rovervision
