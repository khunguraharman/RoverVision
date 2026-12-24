#include "rovervision/capture.hpp"
#include "rovervision/stream.hpp"

#include <cstdio>
#include <string_view>

namespace {

constexpr char usage[] =
    "Usage: rovervision-preview [--stream]\n"
    "       rovervision-preview --list\n"
    "       rovervision-preview --listen\n"
    "       rovervision-preview --help\n"
    "       rovervision-preview /dev/videoN [WIDTHxHEIGHT [FORMAT]]\n"
    "       rovervision-preview --stream [/dev/videoN [WIDTHxHEIGHT [FORMAT]]] [--audio ALSA_PCM]\n"
    "       rovervision-preview --preview /dev/videoN [WIDTHxHEIGHT [FORMAT]]\n"
    "Default: rovervision-preview --stream /dev/video0 1920x1080 yuyv422\n";

}  // namespace

int main(int argc, char* argv[])
{
    const std::string_view first = argc > 1 ? argv[1] : "";
    if (argc == 2 && first == "--listen") {
        return rovervision::listenForClient();
    }
    if (argc == 2 && first == "--help") {
        std::fputs(usage, stdout);
        return 0;
    }
    if (argc == 2 && first == "--list") {
        return rovervision::listDevices();
    }

    const bool localPreview = first == "--preview";
    const char* audioDevice = nullptr;
    for (int index = 1; index < argc; ++index) {
        if (std::string_view(argv[index]) != "--audio") {
            continue;
        }
        if (localPreview || index < 2 || index != argc - 2 || argv[index + 1][0] == '\0' ||
            std::string_view(argv[index + 1]).substr(0, 2) == "--") {
            std::fputs(usage, stderr);
            return 2;
        }
        audioDevice = argv[index + 1];
        argc = index;
    }
    if (argc == 1 || (argc == 2 && first == "--stream")) {
        return rovervision::broadcast("/dev/video0", "1920x1080", "yuyv422", audioDevice);
    }

    const int deviceIndex = localPreview || first == "--stream" ? 2 : 1;
    const int remaining = argc - deviceIndex;
    if (remaining < 1 || remaining > 3 ||
        std::string_view(argv[deviceIndex]).substr(0, 5) != "/dev/") {
        std::fputs(usage, stderr);
        return 2;
    }

    const char* device = argv[deviceIndex];
    const char* size = remaining >= 2 ? argv[deviceIndex + 1] : nullptr;
    const char* format = remaining == 3 ? argv[deviceIndex + 2] : nullptr;
    return localPreview ? rovervision::preview(device, size, format)
                        : rovervision::broadcast(device, size, format, audioDevice);
}
