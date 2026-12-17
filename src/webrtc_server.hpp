#pragma once

#include <memory>
#include <string>

namespace rtc {
class Track;
}

namespace rovervision {

class WebRtcServer {
public:
    static constexpr unsigned short httpPort = 8080;

    explicit WebRtcServer(bool audioEnabled, std::string h264ProfileLevelId = {});
    ~WebRtcServer();
    std::shared_ptr<rtc::Track> openTrack() const;
    std::shared_ptr<rtc::Track> openAudioTrack() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace rovervision
