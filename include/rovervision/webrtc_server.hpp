#pragma once

#include <memory>
#include <string>

namespace rtc {
class Track;
}

namespace rovervision {

class IncomingFrames;

class WebRtcServer {
public:
    static constexpr unsigned short httpPort = 8080;

    explicit WebRtcServer(bool audioEnabled, std::string h264ProfileLevelId = {}, bool listenOnly = false);
    ~WebRtcServer();
    std::shared_ptr<rtc::Track> openTrack() const;
    std::shared_ptr<rtc::Track> openAudioTrack() const;
    std::shared_ptr<IncomingFrames> incoming(bool audio) const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace rovervision
