#pragma once

#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace rovervision {

// One bounded queue per incoming track. Callbacks never touch SDL or ALSA.
class IncomingFrames {
public:
    using Frame = std::vector<std::byte>;
    explicit IncomingFrames(size_t capacity) : capacity_(capacity) {}
    void push(Frame frame)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (frames_.size() == capacity_) {
            frames_.pop_front();
        }
        frames_.push_back(std::move(frame));
    }
    Frame pop()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (frames_.empty()) {
            return {};
        }
        auto frame = std::move(frames_.front());
        frames_.pop_front();
        return frame;
    }

private:
    const size_t capacity_;
    std::mutex mutex_;
    std::deque<Frame> frames_;
};

class RemoteVideo {
public:
    RemoteVideo();
    ~RemoteVideo();
    bool poll(const std::shared_ptr<IncomingFrames>& frames);

private:
    struct Display;
    std::unique_ptr<Display> display_;
    bool disabled_ = false;
    std::shared_ptr<IncomingFrames> frames_;
};

class AudioPlayback {
public:
    AudioPlayback();
    ~AudioPlayback();
    void poll(const std::shared_ptr<IncomingFrames>& frames);
    void cancelEcho(short* samples, int captureDelayMs);

private:
    struct Output;
    std::unique_ptr<Output> output_;
    std::shared_ptr<IncomingFrames> frames_;
};

}  // namespace rovervision
