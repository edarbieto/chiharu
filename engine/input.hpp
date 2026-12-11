// SPDX-License-Identifier: AGPL-3.0-only
//
// Reads the Switch's controller on its own thread, apart from rendering, so
// a press reaches the console without waiting for the next UI frame.

#pragma once

#include "engine.hpp"

#include <libchiaking/chiaki_ng.hpp>

#include <atomic>
#include <chrono>
#include <functional>
#include <thread>

namespace chiharu::detail
{

class Input
{
  public:
    // Both run on the input thread. send gets each new state; menu fires
    // when L, R, L3 and R3 are pressed together.
    using Send = std::function<void(const libchiaking::controllers::ControllerState&)>;
    using Menu = std::function<void()>;

    // swapButtons maps A/B and X/Y by label (A is cross) rather than by
    // position (B, at the bottom, is cross).
    Input(Send send, Menu menu, bool swapButtons);
    ~Input();

    Input(const Input&)            = delete;
    Input& operator=(const Input&) = delete;

    // While paused the console sees an idle controller, so the UI can use
    // the controller without the console reacting.
    void pause(bool paused);

    // Presses PS for the given time, on top of the controller. The Switch
    // has no button to spare for it: Home and the length of a Capture press
    // never reach an app.
    void pressPs(std::chrono::milliseconds hold);

    // When a finger was last on the virtual touchpad.
    std::chrono::steady_clock::time_point lastTouch() const
    {
        return std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(touchedAt.load()));
    }

  private:
    void run(std::stop_token stop);

    Send send;
    Menu menu;
    bool swapButtons;
    std::atomic<bool> paused{ false };
    std::atomic<int> psHold{ 0 }; // ms of a PS press not started yet
    std::atomic<std::chrono::steady_clock::rep> touchedAt{ 0 };
    std::jthread thread;
};

} // namespace chiharu::detail
