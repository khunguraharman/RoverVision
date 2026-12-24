#include "rovervision/remote_media.hpp"

#include <alsa/asoundlib.h>
#include <opus.h>
#include <modules/audio_processing/include/audio_processing.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

namespace rovervision {
namespace {
constexpr int rate = 48000;
constexpr int channels = 2;
constexpr int block = rate / 100;
}

struct AudioPlayback::Output {
    std::unique_ptr<snd_pcm_t, decltype(&snd_pcm_close)> pcm{nullptr, snd_pcm_close};
    std::unique_ptr<OpusDecoder, decltype(&opus_decoder_destroy)> decoder{nullptr, opus_decoder_destroy};
    rtc::scoped_refptr<webrtc::AudioProcessing> apm = webrtc::AudioProcessingBuilder().Create();
    const webrtc::StreamConfig format{rate, channels};
    // Opus can return up to 120 ms. Keep partial blocks between packets.
    std::array<opus_int16, 13 * block * channels> samples{};
    int buffered = 0;
    int written = 0;

    void start()
    {
        const char* device = std::getenv("ROVERVISION_AUDIO_OUTPUT");
        if (!device || !*device) {
            device = "default";
        }
        snd_pcm_t* handle = nullptr;
        int status = snd_pcm_open(&handle, device, SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);
        if (status < 0) {
            throw std::runtime_error(snd_strerror(status));
        }
        pcm.reset(handle);
        status = snd_pcm_set_params(handle, SND_PCM_FORMAT_S16, SND_PCM_ACCESS_RW_INTERLEAVED,
                                    channels, rate, 1, 60000);
        if (status < 0) {
            throw std::runtime_error(snd_strerror(status));
        }
        decoder.reset(opus_decoder_create(rate, channels, &status));
        if (!decoder || !apm) {
            throw std::runtime_error("Cannot initialize Opus or WebRTC APM");
        }
        webrtc::AudioProcessing::Config config;
        config.echo_canceller.enabled = true;
        config.echo_canceller.mobile_mode = false;
        apm->ApplyConfig(config);
        std::fprintf(stderr, "Playing Opus on ALSA %s with WebRTC AEC3.\n", device);
    }

    void pump(IncomingFrames& frames)
    {
        for (int i = 0; i < 6; ++i) {
            if (buffered < block) {
                auto packet = frames.pop();
                if (packet.empty()) {
                    return;
                }
                const int count = opus_decode(decoder.get(), reinterpret_cast<const unsigned char*>(packet.data()),
                                              packet.size(), samples.data() + buffered * channels, 12 * block, 0);
                if (count > 0) {
                    buffered += count;
                }
                if (buffered < block) {
                    continue;
                }
            }
            const auto count = snd_pcm_writei(pcm.get(), samples.data() + written * channels, block - written);
            if (count == -EAGAIN || count == 0) {
                return;
            }
            if (count < 0) {
                const int error = snd_pcm_recover(pcm.get(), count, 1);
                if (error < 0) {
                    throw std::runtime_error(snd_strerror(error));
                }
                written = 0;
                continue;
            }
            written += count;
            if (written < block) {
                return;
            }
            if (apm->ProcessReverseStream(samples.data(), format, format, samples.data()) != 0) {
                throw std::runtime_error("WebRTC render processing failed");
            }
            written = 0;
            buffered -= block;
            std::move(samples.begin() + block * channels, samples.begin() + (block + buffered) * channels,
                      samples.begin());
        }
    }
};

AudioPlayback::AudioPlayback() = default;
AudioPlayback::~AudioPlayback() = default;

void AudioPlayback::poll(const std::shared_ptr<IncomingFrames>& frames)
{
    try {
        if (frames_ != frames) {
            output_.reset();
            frames_ = frames;
            if (frames) {
                output_ = std::make_unique<Output>();
                output_->start();
            }
        }
        if (output_) {
            output_->pump(*frames);
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Incoming audio disabled: %s\n", error.what());
        output_.reset();
    }
}

void AudioPlayback::cancelEcho(short* samples, int captureDelayMs)
{
    if (!output_) {
        return;
    }
    snd_pcm_sframes_t delay = 0;
    if (snd_pcm_delay(output_->pcm.get(), &delay) < 0) {
        delay = 0;
    }
    auto& out = *output_;
    out.apm->set_stream_delay_ms(std::clamp<int>(captureDelayMs + delay / 48, 0, 500));
    if (out.apm->ProcessStream(samples, out.format, out.format, samples) != 0) {
        throw std::runtime_error("WebRTC capture processing failed");
    }
}

}  // namespace rovervision
