// SPDX-License-Identifier: MIT
// Event-driven micro-animation controller implementation.
#include "ui/AnimationClock.hpp"

#include <algorithm>
#include <cmath>

namespace npide::ui {

void AnimationClock::initialize(HWND hwnd, UINT_PTR timerId, FrameCallback onFrame) {
    shutdown();
    hwnd_ = hwnd;
    timerId_ = timerId;
    onFrame_ = std::move(onFrame);
    animationsEnabled_ = systemAnimationsEnabled();
    ::QueryPerformanceFrequency(&frequency_);
    ::QueryPerformanceCounter(&lastTick_);
}

void AnimationClock::shutdown() {
    stopTimer();
    hwnd_ = nullptr;
    onFrame_ = nullptr;
    for (Channel& channel : channels_) {
        channel = Channel{};
    }
}

bool AnimationClock::systemAnimationsEnabled() {
    BOOL enabled = TRUE;
    if (::SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0) == FALSE) {
        return true;  // assume default animations when the query is unavailable
    }
    return enabled != FALSE;
}

void AnimationClock::startTimer() {
    if (running_ || hwnd_ == nullptr || timerId_ == 0) return;
    running_ = true;
    ::SetTimer(hwnd_, timerId_, 16, nullptr);
    ::QueryPerformanceCounter(&lastTick_);
}

void AnimationClock::stopTimer() {
    if (!running_) return;
    running_ = false;
    if (hwnd_ != nullptr && timerId_ != 0) ::KillTimer(hwnd_, timerId_);
}

void AnimationClock::animate(int channel, float target, float unitsPerSecond) {
    if (channel < 0 || channel >= kChannelCount) return;
    Channel& entry = channels_[channel];
    if (!animationsEnabled_) {
        entry.current = target;
        entry.target = target;
        entry.active = false;
        return;
    }
    entry.target = target;
    entry.speed = std::max(0.1f, unitsPerSecond);
    entry.active = std::fabs(entry.target - entry.current) > 0.0005f;
    if (entry.active) {
        startTimer();
    } else {
        entry.current = target;
    }
}

void AnimationClock::snap(int channel, float value) {
    if (channel < 0 || channel >= kChannelCount) return;
    Channel& entry = channels_[channel];
    entry.current = value;
    entry.target = value;
    entry.active = false;
}

float AnimationClock::value(int channel) const {
    if (channel < 0 || channel >= kChannelCount) return 0.0f;
    return channels_[channel].current;
}

bool AnimationClock::animating() const {
    for (const Channel& channel : channels_) {
        if (channel.active) return true;
    }
    return false;
}

bool AnimationClock::tick(UINT_PTR timerId) {
    if (timerId != timerId_ || !running_) return false;
    LARGE_INTEGER now{};
    ::QueryPerformanceCounter(&now);
    double deltaSeconds = 0.016;
    if (frequency_.QuadPart > 0) {
        deltaSeconds = static_cast<double>(now.QuadPart - lastTick_.QuadPart) /
                       static_cast<double>(frequency_.QuadPart);
    }
    lastTick_ = now;
    // Guard against a stalled message loop producing a huge jump.
    const float delta = static_cast<float>(std::clamp(deltaSeconds, 0.0, 0.05));
    bool stillAnimating = false;
    for (Channel& channel : channels_) {
        if (!channel.active) continue;
        const float step = channel.speed * delta;
        const float remaining = channel.target - channel.current;
        if (std::fabs(remaining) <= step) {
            channel.current = channel.target;
            channel.active = false;
        } else {
            channel.current += remaining > 0.0f ? step : -step;
            stillAnimating = true;
        }
    }
    if (onFrame_) onFrame_();
    if (!stillAnimating) stopTimer();  // SB-UI-P02: idle -> zero timers
    return true;
}

}  // namespace npide::ui
