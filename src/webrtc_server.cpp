#include "rovervision/webrtc_server.hpp"
#include "rovervision/remote_media.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string_view>
#include <string>
#include <thread>
#include <utility>

#include <strings.h>

#include <gpiod.hpp>
#include <microhttpd.h>
#include <rtc/rtc.hpp>

namespace rovervision {
namespace {

constexpr std::size_t maxOfferBytes = 32 * 1024;
constexpr unsigned int focusLine = 27;
constexpr unsigned int recordLine = 17;
constexpr auto focusPressDuration = std::chrono::milliseconds(200);
constexpr auto recordPressDuration = std::chrono::milliseconds(200);

std::optional<gpiod::line_request> requestCameraLines()
{
    const char* path = std::getenv("ROVERVISION_GPIO_CHIP");
    if (!path || !*path) {
        path = "/dev/gpiochip0";
    }
    try {
        gpiod::chip chip(path);
        gpiod::line_settings settings;
        settings.set_direction(gpiod::line::direction::OUTPUT)
                .set_output_value(gpiod::line::value::INACTIVE);
        return chip.prepare_request()
                   .set_consumer("rovervision")
                   .add_line_settings({focusLine, recordLine}, settings)
                   .do_request();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Camera GPIO unavailable on %s: %s\n", path, error.what());
        return std::nullopt;
    }
}

MHD_Result respond(MHD_Connection* connection, unsigned int status, const std::string& body,
                   const char* contentType = "text/plain; charset=utf-8")
{
    auto* response = MHD_create_response_from_buffer(body.size(), const_cast<char*>(body.data()),
                                                     MHD_RESPMEM_MUST_COPY);
    if (!response) {
        return MHD_NO;
    }
    MHD_add_response_header(response, MHD_HTTP_HEADER_CONTENT_TYPE, contentType);
    MHD_add_response_header(response, MHD_HTTP_HEADER_CACHE_CONTROL, "no-store");
    const auto result = MHD_queue_response(connection, status, response);
    MHD_destroy_response(response);
    return result;
}

struct RequestBody {
    std::string data;
    bool tooLarge = false;
};

struct Viewer {
    std::shared_ptr<rtc::PeerConnection> peer;
    std::shared_ptr<rtc::Track> track;
    std::shared_ptr<rtc::Track> audioTrack;
    std::shared_ptr<rtc::Track> videoInput, audioInput;
    std::shared_ptr<IncomingFrames> videoFrames, audioFrames;
};

using Direction = rtc::Description::Direction;

void receive(const std::shared_ptr<rtc::Track>& track, bool audio,
             std::shared_ptr<IncomingFrames>& frames)
{
    frames = std::make_shared<IncomingFrames>(audio ? 12 : 6);
    if (audio) {
        track->chainMediaHandler(std::make_shared<rtc::OpusRtpDepacketizer>());
    } else {
        track->chainMediaHandler(std::make_shared<rtc::H264RtpDepacketizer>());
    }
    track->chainMediaHandler(std::make_shared<rtc::RtcpReceivingSession>());
    track->onFrame([frames, audio](rtc::binary data, rtc::FrameInfo) {
        if (!data.empty() && data.size() <= (audio ? 4096u : 4194304u)) {
            frames->push(std::move(data));
        }
    });
}

constexpr const char* videoCodec =
#ifdef ROVERVISION_ENABLE_H264
    "H264";
#else
    "VP8";
#endif

bool supportsH264(const std::vector<std::string>& fmtps, const std::string& localProfileLevelId)
{
    bool packetizationMode1 = false;
    std::string_view profileLevelId;
    for (std::string_view fmtp : fmtps) {
        while (!fmtp.empty()) {
            const auto separator = fmtp.find(';');
            auto field = fmtp.substr(0, separator);
            const auto first = field.find_first_not_of(" \t");
            if (first != std::string_view::npos) {
                field = field.substr(first, field.find_last_not_of(" \t") - first + 1);
            }
            constexpr std::string_view key = "profile-level-id=";
            if (field == "packetization-mode=1") {
                packetizationMode1 = true;
            } else if (field.substr(0, key.size()) == key) {
                profileLevelId = field.substr(key.size());
            }
            if (separator == std::string_view::npos) {
                break;
            }
            fmtp.remove_prefix(separator + 1);
        }
    }
    if (!packetizationMode1 || profileLevelId.size() != 6 ||
        profileLevelId.find_first_not_of("0123456789abcdefABCDEF") != std::string_view::npos) {
        return false;
    }

    const auto offered = std::stoul(std::string(profileLevelId), nullptr, 16);
    const auto local = std::stoul(localProfileLevelId, nullptr, 16);
    // RFC 6184 permits equivalent constrained-baseline profile identifiers.
    const auto profile = offered >> 8;
    const bool constrainedBaseline = (profile & 0xff4f) == 0x4240 ||
                                     (profile & 0xff8f) == 0x4d80 ||
                                     (profile & 0xffcf) == 0x58c0;
    return constrainedBaseline && (offered & 0xff) >= (local & 0xff);
}

int findPayload(const rtc::Description::Media& media, const char* codec, int clockRate,
                const std::string& h264ProfileLevelId = {})
{
    for (const int type : media.payloadTypes()) {
        const auto* mapping = media.rtpMap(type);
        if (mapping && strcasecmp(mapping->format.c_str(), codec) == 0 && mapping->clockRate == clockRate &&
            type >= 96 && type <= 127 &&
            (h264ProfileLevelId.empty() || supportsH264(mapping->fmtps, h264ProfileLevelId))) {
            return type;
        }
    }
    return -1;
}

}  // namespace

class WebRtcServer::Impl {
public:
    Impl(bool audioEnabled, std::string h264ProfileLevelId, bool listenOnly)
        : listenOnly_(listenOnly), audioEnabled_(audioEnabled),
          h264ProfileLevelId_(std::move(h264ProfileLevelId)),
          cameraLines_(listenOnly ? std::nullopt : requestCameraLines()),
          daemon_(MHD_start_daemon(MHD_USE_INTERNAL_POLLING_THREAD | MHD_USE_THREAD_PER_CONNECTION,
                                    httpPort, nullptr, nullptr,
                                    handle, this, MHD_OPTION_CONNECTION_LIMIT, 16u,
                                    MHD_OPTION_CONNECTION_TIMEOUT, 10u,
                                    MHD_OPTION_NOTIFY_COMPLETED, complete, nullptr, MHD_OPTION_END),
                  MHD_stop_daemon)
    {
        if (!daemon_) {
            throw std::runtime_error("Could not start the WebRTC HTTP server on port 8080");
        }
    }

    std::shared_ptr<rtc::Track> openTrack(bool audio) const
    {
        std::lock_guard<std::mutex> lock(viewerMutex_);
        const auto& track = audio ? viewer_.audioTrack : viewer_.track;
        return track && track->isOpen() ? track : nullptr;
    }

    std::shared_ptr<IncomingFrames> incoming(bool audio) const
    {
        std::lock_guard<std::mutex> lock(viewerMutex_);
        const auto& track = audio ? viewer_.audioInput : viewer_.videoInput;
        return track && track->isOpen() ? (audio ? viewer_.audioFrames : viewer_.videoFrames) : nullptr;
    }

private:
    static MHD_Result handle(void* context, MHD_Connection* connection, const char* url,
                             const char* method, const char*, const char* data,
                             std::size_t* size, void** request) noexcept
    {
        try {
            const bool focus = std::strcmp(url, "/focus") == 0;
            const bool record = std::strcmp(url, "/record") == 0;
            const bool cameraCommand = focus || record;
            if (std::strcmp(method, "POST") != 0 ||
                (!cameraCommand && std::strcmp(url, "/offer") != 0)) {
                return respond(connection, MHD_HTTP_NOT_FOUND, "Not found");
            }
            const char* type = MHD_lookup_connection_value(connection, MHD_HEADER_KIND,
                                                            MHD_HTTP_HEADER_CONTENT_TYPE);
            const char* expectedType = cameraCommand ? "application/json" : "application/sdp";
            if (!type || strcasecmp(type, expectedType) != 0) {
                return respond(connection, MHD_HTTP_UNSUPPORTED_MEDIA_TYPE, expectedType);
            }

            if (*request == nullptr) {
                *request = new RequestBody;
                return MHD_YES;
            }
            auto& body = *static_cast<RequestBody*>(*request);
            if (*size != 0) {
                const std::size_t limit = cameraCommand ? 2 : maxOfferBytes;
                if (*size > limit - body.data.size()) {
                    body.tooLarge = true;
                }
                if (!body.tooLarge) {
                    body.data.append(data, *size);
                }
                *size = 0;
                return MHD_YES;
            }
            if (body.tooLarge) {
                return respond(connection, 413, "Request body is too large.");
            }
            auto& server = *static_cast<Impl*>(context);
            if (cameraCommand) {
                if (body.data != "{}") {
                    return respond(connection, MHD_HTTP_BAD_REQUEST, "Expected an empty JSON object.");
                }
                return server.pulseCameraLines(connection, record);
            }
            std::lock_guard<std::mutex> lock(server.signalingMutex_);
            return respond(connection, MHD_HTTP_OK, server.answer(body.data), "application/sdp");
        } catch (const std::exception& error) {
            std::fprintf(stderr, "HTTP request: %s\n", error.what());
            try {
                return respond(connection, MHD_HTTP_BAD_REQUEST, "Could not negotiate WebRTC media.");
            } catch (...) {
                return MHD_NO;
            }
        }
    }

    static void complete(void*, MHD_Connection*, void** request, MHD_RequestTerminationCode)
    {
        delete static_cast<RequestBody*>(*request);
        *request = nullptr;
    }

    MHD_Result pulseCameraLines(MHD_Connection* connection, bool record)
    {
        if (!cameraLines_) {
            return respond(connection, MHD_HTTP_SERVICE_UNAVAILABLE, "Camera GPIO unavailable.");
        }

        try {
            std::unique_lock<std::mutex> lock(cameraMutex_, std::try_to_lock);
            if (!lock.owns_lock()) {
                return respond(connection, MHD_HTTP_CONFLICT, "Camera GPIO is busy.");
            }
            using Value = gpiod::line::value;
            cameraLines_->set_values({{focusLine, Value::ACTIVE},
                                      {recordLine, record ? Value::ACTIVE : Value::INACTIVE}});
            std::this_thread::sleep_for(record ? recordPressDuration : focusPressDuration);
            cameraLines_->set_values({{focusLine, Value::INACTIVE}, {recordLine, Value::INACTIVE}});
        } catch (const std::exception& error) {
            std::fprintf(stderr, "Could not pulse camera GPIO for %s: %s\n",
                         record ? "record" : "focus", error.what());
            return respond(connection, MHD_HTTP_INTERNAL_SERVER_ERROR, "Could not pulse camera GPIO.");
        }
        return respond(connection, MHD_HTTP_NO_CONTENT, "");
    }

    std::string answer(const std::string& offerSdp)
    {
        const rtc::Description offer(offerSdp, rtc::Description::Type::Offer);
        rtc::Configuration configuration;
        configuration.portRangeBegin = 50000;
        configuration.portRangeEnd = 50100;
        Viewer next;
        auto peer = next.peer = std::make_shared<rtc::PeerConnection>(configuration);
        std::vector<std::shared_ptr<rtc::Track>> rejected;
        for (int index = 0; index < offer.mediaCount(); ++index) {
            const auto entry = offer.media(index);
            const auto* ptr = std::get_if<const rtc::Description::Media*>(&entry);
            if (!ptr || (*ptr)->isRemoved()) {
                throw std::runtime_error("Expected active audio/video tracks");
            }
            const auto& media = **ptr;
            const bool audio = media.type() == "audio";
            if (!audio && media.type() != "video") {
                throw std::runtime_error("Unsupported media type");
            }
            const auto direction = media.direction();
            const bool wantsInput = direction == Direction::SendOnly || direction == Direction::SendRecv;
            const bool wantsOutput = direction == Direction::RecvOnly || direction == Direction::SendRecv;
            const int incoming = audio ? findPayload(media, "opus", 48000) : findPayload(media, "H264", 90000);
            const int outgoing = audio ? incoming : findPayload(media, videoCodec, 90000, h264ProfileLevelId_);
            bool send = wantsOutput && !listenOnly_ && (!audio || audioEnabled_) && outgoing >= 0;
            const bool recv = wantsInput && incoming >= 0;
            // A single bidirectional m-line uses one negotiated codec.
            if (recv && send && !audio && std::string_view(videoCodec) != "H264") {
                send = false;
            }
            if (!send && !recv) {
                auto inactive = media.reciprocate();
                inactive.setDirection(Direction::Inactive);
                inactive.markRemoved();
                rejected.push_back(peer->addTrack(std::move(inactive)));
                continue;
            }
            auto& output = audio ? next.audioTrack : next.track;
            auto& input = audio ? next.audioInput : next.videoInput;
            if ((send && output) || (recv && input)) {
                throw std::runtime_error("Duplicate media direction");
            }
            const auto local = send ? (recv ? Direction::SendRecv : Direction::SendOnly) : Direction::RecvOnly;
            const int payload = send ? outgoing : incoming;
            const rtc::SSRC ssrc = std::random_device{}();
            std::shared_ptr<rtc::Track> track;
            if (audio) {
                rtc::Description::Audio description(media.mid(), local);
                description.addOpusCodec(payload);
                if (send) {
                    description.addSSRC(ssrc, "rovervision", "rovervision", "microphone");
                }
                track = peer->addTrack(description);
            } else {
                rtc::Description::Video description(media.mid(), local);
                if (!send) {
                    const auto& params = media.rtpMap(payload)->fmtps;
                    description.addH264Codec(payload, params.empty() ? std::nullopt :
                                              std::make_optional(params.front()));
                } else {
#ifdef ROVERVISION_ENABLE_H264
                    description.addH264Codec(payload, "profile-level-id=" + h264ProfileLevelId_ +
                                                       ";packetization-mode=1");
#else
                    description.addVP8Codec(payload);
#endif
                    description.addSSRC(ssrc, "rovervision", "rovervision", "camera");
                }
                track = peer->addTrack(description);
            }
            if (send) {
                output = track;
                auto rtp = std::make_shared<rtc::RtpPacketizationConfig>(
                    ssrc, "rovervision", payload, audio ? 48000 : 90000);
                if (audio) {
                    track->setMediaHandler(std::make_shared<rtc::OpusRtpPacketizer>(rtp));
                } else {
#ifdef ROVERVISION_ENABLE_H264
                    track->setMediaHandler(std::make_shared<rtc::H264RtpPacketizer>(
                        rtc::NalUnit::Separator::StartSequence, rtp));
#else
                    track->setMediaHandler(std::make_shared<rtc::VP8RtpPacketizer>(rtp));
#endif
                }
                track->chainMediaHandler(std::make_shared<rtc::RtcpSrReporter>(rtp));
                if (!audio) {
                    track->chainMediaHandler(std::make_shared<rtc::RtcpNackResponder>());
                }
            }
            if (recv) {
                input = track;
                receive(track, audio, audio ? next.audioFrames : next.videoFrames);
            }
        }
        if (!next.track && !next.videoInput) {
            throw std::runtime_error("No compatible video track");
        }
        peer->setRemoteDescription(offer);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (peer->gatheringState() != rtc::PeerConnection::GatheringState::Complete) {
            if (std::chrono::steady_clock::now() >= deadline) {
                throw std::runtime_error("Timed out gathering LAN ICE candidates");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const auto answer = peer->localDescription();
        if (!answer) {
            throw std::runtime_error("No local SDP answer");
        }
        {
            std::lock_guard<std::mutex> lock(viewerMutex_);
            viewer_ = std::move(next);
        }
        return std::string(*answer);
    }

    bool listenOnly_;
    bool audioEnabled_;
    std::string h264ProfileLevelId_;
    std::mutex signalingMutex_;
    mutable std::mutex viewerMutex_;
    Viewer viewer_;
    std::mutex cameraMutex_;
    std::optional<gpiod::line_request> cameraLines_;
    // Stop HTTP callbacks before releasing resources used by the handlers.
    std::unique_ptr<MHD_Daemon, decltype(&MHD_stop_daemon)> daemon_;
};

WebRtcServer::WebRtcServer(bool audioEnabled, std::string h264ProfileLevelId, bool listenOnly)
    : impl_(std::make_unique<Impl>(audioEnabled, std::move(h264ProfileLevelId), listenOnly)) {}

std::shared_ptr<IncomingFrames> WebRtcServer::incoming(bool audio) const
{
    return impl_->incoming(audio);
}
WebRtcServer::~WebRtcServer() = default;

std::shared_ptr<rtc::Track> WebRtcServer::openTrack() const
{
    return impl_->openTrack(false);
}

std::shared_ptr<rtc::Track> WebRtcServer::openAudioTrack() const
{
    return impl_->openTrack(true);
}

}  // namespace rovervision
