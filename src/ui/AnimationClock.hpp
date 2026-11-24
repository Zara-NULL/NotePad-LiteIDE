// SPDX-License-Identifier: MIT
// Event-driven micro-animation controller (GUI-SYS-05 / GUI-NFR-03).
// A tiny fixed channel array interpolates UI values (hover opacity, scrollbar
// expansion, panel slide offset ...). A 16 ms timer exists ONLY while at least
// one channel is still travelling; the moment everything converges the timer is
// killed, so an idle window schedules zero animation wake-ups. System
// SPI_GETCLIENTAREAANIMATION is honoured (disabled -> values snap instantly).
#pragma once

#include <windows.h>

#include <functional>

namespace npide::ui {

class AnimationClock {
public:
    using FrameCallback = std::function<void()>;

    static constexpr int kChannelCount = 8;

    // `timerId` must be unique inside `hwnd`; `onFrame` is invoked each tick
    // (typically InvalidateRect of the animated area).
    void initialize(HWND hwnd, UINT_PTR timerId, FrameCallback onFrame);
    void shutdown();

    // Registers/updates one animated scalar. Returns immediately when animations
    // are disabled or the target already equals the current value.
    void animate(int channel, float target, float unitsPerSecond = 8.0f);
    void snap(int channel, float value);
    float value(int channel) const;

    bool running() const { return running_; }
    bool animating() const;
    // Called from WM_TIMER for `timerId`; returns true when it handled the tick.
    bool tick(UINT_PTR timerId);

    static bool systemAnimationsEnabled();

private:
    struct Channel {
        float current = 0.0f;
        float target = 0.0f;
        float speed = 8.0f;
        bool active = false;
    };

    void startTimer();
    void stopTimer();

    HWND hwnd_ = nullptr;
    UINT_PTR timerId_ = 0;
    FrameCallback onFrame_;
    Channel channels_[kChannelCount]{};
    bool running_ = false;
    bool animationsEnabled_ = true;
    LARGE_INTEGER lastTick_{};
    LARGE_INTEGER frequency_{};
};

}  // namespace npide::ui
