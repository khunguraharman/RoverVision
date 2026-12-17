#include "webrtc_server.hpp"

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
};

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
    Impl(bool audioEnabled, std::string h264ProfileLevelId)
        : audioEnabled_(audioEnabled), h264ProfileLevelId_(std::move(h264ProfileLevelId)), cameraLines_(requestCameraLines()),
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
                return respond(connection, MHD_HTTP_BAD_REQUEST, std::string("Could not negotiate a ") + videoCodec + " video stream.");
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
        const rtc::Description::Media* videoOffer = nullptr;
        const rtc::Description::Media* audioOffer = nullptr;
        for (int index = 0; index < offer.mediaCount(); ++index) {
            const auto entry = offer.media(index);
            const auto* media = std::get_if<const rtc::Description::Media*>(&entry);
            if (!media || (*media)->isRemoved() ||
                (*media)->direction() != rtc::Description::Direction::RecvOnly) {
                throw std::runtime_error("Expected receive-only media tracks");
            }
            if ((*media)->type() == "video" && !videoOffer) {
                videoOffer = *media;
            } else if ((*media)->type() == "audio" && !audioOffer) {
                audioOffer = *media;
            } else {
                throw std::runtime_error("Expected one video track and up to one audio track");
            }
        }
        const int payloadType = videoOffer ? findPayload(*videoOffer, videoCodec, 90000, h264ProfileLevelId_) : -1;
        if (payloadType < 0) {
            throw std::runtime_error(std::string("The viewer did not offer compatible ") + videoCodec);
        }

        rtc::Configuration configuration;
        configuration.portRangeBegin = 50000;
        configuration.portRangeEnd = 50100;
        auto peer = std::make_shared<rtc::PeerConnection>(configuration);

        const rtc::SSRC ssrc = std::random_device{}();
        rtc::Description::Video video(videoOffer->mid(), rtc::Description::Direction::SendOnly);
#ifdef ROVERVISION_ENABLE_H264
        video.addH264Codec(payloadType, "profile-level-id=" + h264ProfileLevelId_ + ";packetization-mode=1");
#else
        video.addVP8Codec(payloadType);
#endif
        video.addSSRC(ssrc, "rovervision", "rovervision", "camera");
        auto track = peer->addTrack(video);

        auto rtp = std::make_shared<rtc::RtpPacketizationConfig>(ssrc, "rovervision", payloadType, 90000);
#ifdef ROVERVISION_ENABLE_H264
        auto packetizer = std::make_shared<rtc::H264RtpPacketizer>(rtc::NalUnit::Separator::StartSequence, rtp);
#else
        auto packetizer = std::make_shared<rtc::VP8RtpPacketizer>(rtp);
#endif
        packetizer->addToChain(std::make_shared<rtc::RtcpSrReporter>(rtp));
        packetizer->addToChain(std::make_shared<rtc::RtcpNackResponder>());
        track->setMediaHandler(packetizer);
        std::shared_ptr<rtc::Track> audioTrack;
        std::shared_ptr<rtc::Track> rejectedAudioTrack;
        const int opusPayload = audioEnabled_ && audioOffer ? findPayload(*audioOffer, "opus", 48000) : -1;
        if (opusPayload >= 0) {
            const rtc::SSRC audioSsrc = std::random_device{}();
            rtc::Description::Audio audio(audioOffer->mid(), rtc::Description::Direction::SendOnly);
            audio.addOpusCodec(opusPayload);
            audio.addSSRC(audioSsrc, "rovervision", "rovervision", "microphone");
            audioTrack = peer->addTrack(audio);
            auto audioRtp = std::make_shared<rtc::RtpPacketizationConfig>(
                audioSsrc, "rovervision", opusPayload, 48000);
            auto audioPacketizer = std::make_shared<rtc::OpusRtpPacketizer>(audioRtp);
            audioPacketizer->addToChain(std::make_shared<rtc::RtcpSrReporter>(audioRtp));
            audioTrack->setMediaHandler(audioPacketizer);
        } else if (audioOffer) {
            // Keep the rejected section alive through answer generation.
            auto rejected = audioOffer->reciprocate();
            rejected.setDirection(rtc::Description::Direction::Inactive);
            rejected.markRemoved();
            rejectedAudioTrack = peer->addTrack(std::move(rejected));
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
            viewer_ = {std::move(peer), std::move(track), std::move(audioTrack)};
        }
        return std::string(*answer);
    }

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

WebRtcServer::WebRtcServer(bool audioEnabled, std::string h264ProfileLevelId)
    : impl_(std::make_unique<Impl>(audioEnabled, std::move(h264ProfileLevelId))) {}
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
