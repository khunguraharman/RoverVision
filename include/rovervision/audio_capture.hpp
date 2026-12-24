#pragma once

#include <array>
#include <chrono>
#include <memory>
#include <string>

#include <alsa/asoundlib.h>
#include <opus.h>

namespace rtc {
class Track;
}

namespace rovervision {

class AudioPlayback;

std::string findUsbCaptureAudio(const char* videoDevice);

class AudioCapture {
public:
    explicit AudioCapture(const char* device);
    void sendAvailable(const std::shared_ptr<rtc::Track>& track,
                       std::chrono::steady_clock::time_point start, AudioPlayback& playback);

private:
    static constexpr int sampleRate = 48000;
    static constexpr int channels = 2;
    static constexpr int frameSamples = sampleRate / 50;  // 20 ms of audio

    std::unique_ptr<snd_pcm_t, decltype(&snd_pcm_close)> capture_{nullptr, snd_pcm_close};
    std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder_{nullptr, opus_encoder_destroy};
    std::array<opus_int16, frameSamples * channels> samples_{};
    int buffered_ = 0;
    std::chrono::duration<double> timestamp_{};
    bool haveTimestamp_ = false;
};

}  // namespace rovervision
