#pragma once

#include <algorithm>

namespace vitahle {

// Input events and guest PCM submissions share the guest scheduler lock.
// SDL consumes only the samples already queued by the port.
class PlaybackVolume {
    int level_ = 100;
    bool muted_ = false;
public:
    int percent() const { return level_; }
    bool muted() const { return muted_; }
    int effective_percent() const { return muted_ ? 0 : level_; }
    void toggle_mute() { muted_ = !muted_; }
    void adjust(int delta) {
        level_ += std::clamp(delta, -level_, 100 - level_);
        muted_ = false;
    }
};

inline PlaybackVolume playback_volume;

// Five-millisecond ramps avoid discontinuities. Advance once per stereo or
// mono frame and preserve progress across short guest buffers.
class PlaybackGain {
    int current_, target_, remaining_ = 0;
public:
    static constexpr int unity = 32768;
    explicit PlaybackGain(const PlaybackVolume &volume)
        : current_(volume.effective_percent() * unity / 100), target_(current_) {}

    void update(const PlaybackVolume &volume, unsigned rate) {
        const int target = volume.effective_percent() * unity / 100;
        if (target == target_) return;
        target_ = target;
        remaining_ = std::max(1, static_cast<int>(rate / 200));
    }
    int next() {
        if (remaining_) {
            current_ += (target_ - current_) / remaining_;
            --remaining_;
        }
        return current_;
    }
    bool full() const { return current_ == unity && target_ == unity; }
};

} // namespace vitahle
