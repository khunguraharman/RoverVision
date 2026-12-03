#include "rovervision/capture.hpp"

#include <cstdio>
#include <string_view>

namespace {

constexpr char usage[] =
    "Usage: rovervision-preview --list\n"
    "       rovervision-preview --help\n"
    "       rovervision-preview /dev/videoN [WIDTHxHEIGHT [FORMAT]]\n"
    "       rovervision-preview --stream /dev/videoN [WIDTHxHEIGHT [FORMAT]]\n"
    "Lists capture devices, opens a local preview, or streams video over WebRTC.\n";

}  // namespace

int main(int argc, char* argv[])
{
    const std::string_view first = argc > 1 ? argv[1] : "";
    if (argc == 2 && first == "--help") {
        std::fputs(usage, stdout);
        return 0;
    }
    if (argc == 1 || (argc == 2 && first == "--list")) {
        return rovervision::listDevices();
    }

    const bool streaming = first == "--stream";
    const int deviceIndex = streaming ? 2 : 1;
    const int remaining = argc - deviceIndex;
    if (remaining < 1 || remaining > 3 ||
        std::string_view(argv[deviceIndex]).substr(0, 5) != "/dev/") {
        std::fputs(usage, stderr);
        return 2;
    }

    const char* device = argv[deviceIndex];
    const char* size = remaining >= 2 ? argv[deviceIndex + 1] : nullptr;
    const char* format = remaining == 3 ? argv[deviceIndex + 2] : nullptr;
    return streaming ? rovervision::broadcast(device, size, format)
                     : rovervision::preview(device, size, format);
}
