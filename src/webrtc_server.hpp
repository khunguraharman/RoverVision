#pragma once

#include <memory>

namespace rtc {
class Track;
}

namespace rovervision {

class WebRtcServer {
public:
    static constexpr unsigned short httpPort = 8080;

    WebRtcServer();
    ~WebRtcServer();
    std::shared_ptr<rtc::Track> openTrack() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace rovervision
