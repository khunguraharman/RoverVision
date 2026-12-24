#include "rovervision/audio_capture.hpp"
#include "rovervision/remote_media.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <system_error>

#include <rtc/track.hpp>

namespace rovervision {
namespace {

namespace fs = std::filesystem;

fs::path usbDevice(fs::path path)
{
    std::error_code error;
    path = fs::canonical(path, error);
    while (!path.empty() && path != path.root_path()) {
        if (fs::exists(path / "idVendor", error) && fs::exists(path / "idProduct", error)) {
            return path;
        }
        path = path.parent_path();
    }
    return {};
}

void checkAlsa(int result, const std::string& action)
{
    if (result < 0) {
        throw std::runtime_error(action + ": " + snd_strerror(result));
    }
}

}  // namespace

std::string findUsbCaptureAudio(const char* videoDevice)
{
    std::error_code error;
    const auto video = fs::canonical(videoDevice, error).filename();
    if (video.empty()) {
        return {};
    }
    const auto usb = usbDevice("/sys/class/video4linux" / video / "device");
    if (usb.empty()) {
        return {};
    }

    std::string match;
    for (auto input = fs::directory_iterator("/sys/class/sound", error);
         !error && input != fs::directory_iterator(); input.increment(error)) {
        const auto name = input->path().filename().string();
        unsigned card = 0;
        unsigned device = 0;
        int length = 0;
        if (std::sscanf(name.c_str(), "pcmC%uD%uc%n", &card, &device, &length) != 2 ||
            length != static_cast<int>(name.size()) || usbDevice(input->path()) != usb) {
            continue;
        }
        if (!match.empty()) {
            return {};  // Multiple inputs require an explicit selection.
        }
        match = "plughw:" + std::to_string(card) + "," + std::to_string(device);
    }
    return match;
}

AudioCapture::AudioCapture(const char* device)
{
    snd_pcm_t* capture = nullptr;
    checkAlsa(snd_pcm_open(&capture, device, SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK),
              std::string("Could not open ALSA input ") + device);
    capture_.reset(capture);
    checkAlsa(snd_pcm_set_params(capture_.get(), SND_PCM_FORMAT_S16, SND_PCM_ACCESS_RW_INTERLEAVED,
                                 channels, sampleRate, 1, 80000),
              std::string("Could not configure ALSA input ") + device);

    int status = OPUS_OK;
    encoder_.reset(opus_encoder_create(sampleRate, channels, OPUS_APPLICATION_AUDIO, &status));
    if (status != OPUS_OK) {
        throw std::runtime_error(std::string("Could not initialize Opus encoder: ") + opus_strerror(status));
    }
    checkAlsa(snd_pcm_start(capture_.get()), std::string("Could not start ALSA input ") + device);
}

void AudioCapture::sendAvailable(const std::shared_ptr<rtc::Track>& track,
                                 std::chrono::steady_clock::time_point start, AudioPlayback& playback)
{
    constexpr std::chrono::milliseconds frameDuration{20};
    // Limit work per call so a backlog cannot starve video.
    for (int packet = 0; packet < 5; ++packet) {
        const auto count = snd_pcm_readi(capture_.get(), samples_.data() + buffered_ * channels,
                                         frameSamples - buffered_);
        if (count == -EAGAIN || count == 0) {
            return;
        }
        if (count < 0) {
            checkAlsa(snd_pcm_recover(capture_.get(), static_cast<int>(count), 1),
                      "Could not recover ALSA capture");
            if (snd_pcm_state(capture_.get()) == SND_PCM_STATE_PREPARED) {
                checkAlsa(snd_pcm_start(capture_.get()), "Could not restart ALSA capture");
            }
            buffered_ = 0;
            haveTimestamp_ = false;
            return;
        }
        buffered_ += static_cast<int>(count);
        if (buffered_ < frameSamples) {
            return;
        }
        buffered_ = 0;
        if (!haveTimestamp_) {
            timestamp_ = std::chrono::steady_clock::now() - start;
            haveTimestamp_ = true;
        }
        if (track && track->isOpen()) {
            snd_pcm_sframes_t delay = 0;
            if (snd_pcm_delay(capture_.get(), &delay) < 0) {
                delay = 0;
            }
            // APM processes two 10 ms blocks per 20 ms Opus packet.
            playback.cancelEcho(samples_.data(), delay / 48 + 10);
            playback.cancelEcho(samples_.data() + frameSamples / 2 * channels, delay / 48);
            std::array<unsigned char, 1275> encoded;
            const int bytes = opus_encode(encoder_.get(), samples_.data(), frameSamples,
                                          encoded.data(), encoded.size());
            if (bytes < 0) {
                throw std::runtime_error(std::string("Could not encode audio: ") + opus_strerror(bytes));
            }
            try {
                track->sendFrame(reinterpret_cast<const std::byte*>(encoded.data()), bytes,
                                 rtc::FrameInfo{timestamp_});
            } catch (const std::exception&) {
                if (track->isOpen()) {
                    throw;
                }
            }
        }
        timestamp_ += frameDuration;
    }
}

}  // namespace rovervision
