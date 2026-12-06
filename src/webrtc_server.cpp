#include "webrtc_server.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include <strings.h>

#include <microhttpd.h>
#include <rtc/rtc.hpp>

namespace rovervision {
namespace {

constexpr std::size_t maxOfferBytes = 32 * 1024;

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

struct OfferUpload {
    std::string sdp;
    bool tooLarge = false;
};

struct Viewer {
    std::shared_ptr<rtc::PeerConnection> peer;
    std::shared_ptr<rtc::Track> track;
    std::shared_ptr<rtc::Track> audioTrack;
};

int findPayload(const rtc::Description::Media& media, const char* codec, int clockRate)
{
    for (const int type : media.payloadTypes()) {
        const auto* mapping = media.rtpMap(type);
        if (mapping && strcasecmp(mapping->format.c_str(), codec) == 0 && mapping->clockRate == clockRate &&
            type >= 96 && type <= 127) {
            return type;
        }
    }
    return -1;
}

}  // namespace

class WebRtcServer::Impl {
public:
    explicit Impl(bool audioEnabled)
        : audioEnabled_(audioEnabled), daemon_(MHD_start_daemon(MHD_USE_INTERNAL_POLLING_THREAD, httpPort, nullptr, nullptr,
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
            if (std::strcmp(url, "/offer") != 0 || std::strcmp(method, "POST") != 0) {
                return respond(connection, MHD_HTTP_NOT_FOUND, "Not found");
            }
            const char* type = MHD_lookup_connection_value(connection, MHD_HEADER_KIND,
                                                            MHD_HTTP_HEADER_CONTENT_TYPE);
            if (!type || std::strcmp(type, "application/sdp") != 0) {
                return respond(connection, MHD_HTTP_UNSUPPORTED_MEDIA_TYPE, "Send an application/sdp offer.");
            }

            if (*request == nullptr) {
                *request = new OfferUpload;
                return MHD_YES;
            }
            auto& offer = *static_cast<OfferUpload*>(*request);
            if (*size != 0) {
                if (*size > maxOfferBytes - offer.sdp.size()) {
                    offer.tooLarge = true;
                }
                if (!offer.tooLarge) {
                    offer.sdp.append(data, *size);
                }
                *size = 0;
                return MHD_YES;
            }
            if (offer.tooLarge) {
                return respond(connection, 413, "SDP offer is too large.");
            }
            auto& server = *static_cast<Impl*>(context);
            return respond(connection, MHD_HTTP_OK, server.answer(offer.sdp), "application/sdp");
        } catch (const std::exception& error) {
            std::fprintf(stderr, "WebRTC signaling: %s\n", error.what());
            try {
                return respond(connection, MHD_HTTP_BAD_REQUEST, "Could not negotiate a VP8 video stream.");
            } catch (...) {
                return MHD_NO;
            }
        }
    }

    static void complete(void*, MHD_Connection*, void** request, MHD_RequestTerminationCode)
    {
        delete static_cast<OfferUpload*>(*request);
        *request = nullptr;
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
        const int payloadType = videoOffer ? findPayload(*videoOffer, "VP8", 90000) : -1;
        if (payloadType < 0) {
            throw std::runtime_error("The viewer did not offer VP8");
        }

        rtc::Configuration configuration;
        configuration.portRangeBegin = 50000;
        configuration.portRangeEnd = 50100;
        auto peer = std::make_shared<rtc::PeerConnection>(configuration);

        const rtc::SSRC ssrc = std::random_device{}();
        rtc::Description::Video video(videoOffer->mid(), rtc::Description::Direction::SendOnly);
        video.addVP8Codec(payloadType);
        video.addSSRC(ssrc, "rovervision", "rovervision", "camera");
        auto track = peer->addTrack(video);

        auto rtp = std::make_shared<rtc::RtpPacketizationConfig>(ssrc, "rovervision", payloadType, 90000);
        auto packetizer = std::make_shared<rtc::VP8RtpPacketizer>(rtp);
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
    mutable std::mutex viewerMutex_;
    Viewer viewer_;
    // Stop HTTP callbacks before destroying the viewer and mutex.
    std::unique_ptr<MHD_Daemon, decltype(&MHD_stop_daemon)> daemon_;
};

WebRtcServer::WebRtcServer(bool audioEnabled) : impl_(std::make_unique<Impl>(audioEnabled)) {}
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
