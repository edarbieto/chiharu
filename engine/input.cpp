// SPDX-License-Identifier: AGPL-3.0-only

#include "input.hpp"

#include <switch.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>

namespace chiharu::detail
{

namespace
{

using libchiaking::controllers::ControllerButton;
using libchiaking::controllers::ControllerState;
using Clock = std::chrono::steady_clock;

// Faster than any controller reports (handheld rails are the quickest), so
// a new sample waits at most this long; reading HID shared memory is cheap.
constexpr auto pollInterval = std::chrono::milliseconds(2);

// By position, not by label: the bottom face button is cross on both.
constexpr struct
{
    std::uint64_t npad;
    ControllerButton button;
} buttonMap[] = {
    { HidNpadButton_B, ControllerButton::cross },
    { HidNpadButton_A, ControllerButton::moon },
    { HidNpadButton_Y, ControllerButton::box },
    { HidNpadButton_X, ControllerButton::pyramid },
    { HidNpadButton_Left, ControllerButton::dpad_left },
    { HidNpadButton_Right, ControllerButton::dpad_right },
    { HidNpadButton_Up, ControllerButton::dpad_up },
    { HidNpadButton_Down, ControllerButton::dpad_down },
    { HidNpadButton_L, ControllerButton::l1 },
    { HidNpadButton_R, ControllerButton::r1 },
    { HidNpadButton_StickL, ControllerButton::l3 },
    { HidNpadButton_StickR, ControllerButton::r3 },
    { HidNpadButton_Plus, ControllerButton::options },
    { HidNpadButton_Minus, ControllerButton::share },
};

std::int16_t axis(std::int32_t value)
{
    return static_cast<std::int16_t>(std::clamp(value, -32768, 32767));
}

// A with B, X with Y: the PlayStation face buttons then follow the labels.
std::uint64_t swapped(std::uint64_t buttons)
{
    constexpr std::uint64_t pairs[][2] = {
        { HidNpadButton_A, HidNpadButton_B },
        { HidNpadButton_X, HidNpadButton_Y },
    };
    auto out = buttons;
    for (const auto& [a, b] : pairs)
    {
        out &= ~(a | b);
        if (buttons & a)
            out |= b;
        if (buttons & b)
            out |= a;
    }
    return out;
}

ControllerState read(PadState& pad, bool swap)
{
    auto buttons = padGetButtons(&pad);
    if (swap)
        buttons = swapped(buttons);
    auto left    = padGetStickPos(&pad, 0);
    auto right   = padGetStickPos(&pad, 1);

    ControllerState state;
    for (const auto& entry : buttonMap)
        if (buttons & entry.npad)
            state.buttons |= static_cast<std::uint32_t>(entry.button);
    state.l2      = (buttons & HidNpadButton_ZL) ? 255 : 0;
    state.r2      = (buttons & HidNpadButton_ZR) ? 255 : 0;
    // The Switch's stick y grows upwards, the console's downwards.
    state.left_x  = axis(left.x);
    state.left_y  = axis(-left.y);
    state.right_x = axis(right.x);
    state.right_y = axis(-right.y);
    return state;
}

bool same(const ControllerState& a, const ControllerState& b)
{
    return a.buttons == b.buttons && a.l2 == b.l2 && a.r2 == b.r2 && a.left_x == b.left_x && a.left_y == b.left_y
        && a.right_x == b.right_x && a.right_y == b.right_y;
}

} // namespace

Input::Input(Send send, Menu menu, bool swapButtons)
    : send(std::move(send))
    , menu(std::move(menu))
    , swapButtons(swapButtons)
{
    thread = std::jthread([this](std::stop_token stop) { run(stop); });
}

Input::~Input()
{
    thread.request_stop();
    thread.join();
}

void Input::pause(bool pause)
{
    paused = pause;
}

void Input::pressPs(std::chrono::milliseconds hold)
{
    psHold = static_cast<int>(hold.count());
}

void Input::run(std::stop_token stop)
{
    // Handheld and the first wireless controller, merged.
    PadState pad;
    padInitializeDefault(&pad);

    std::optional<ControllerState> last;
    std::optional<Clock::time_point> psUntil;
    bool comboHeld = false;
    // Buttons still down from UI use (A that picked a menu item, say):
    // the console only sees them after they are let go and pressed again.
    std::uint32_t held = 0;

    while (!stop.stop_requested())
    {
        padUpdate(&pad);
        auto state = read(pad, swapButtons);
        if (paused)
        {
            held  = state.buttons;
            state = {};
        }
        held &= state.buttons;
        state.buttons &= ~held;

        auto now = Clock::now();
        if (psUntil && now >= *psUntil)
            psUntil.reset();
        if (int hold = psHold.exchange(0); hold > 0)
            psUntil = now + std::chrono::milliseconds(hold);
        if (psUntil && !paused)
            state.buttons |= static_cast<std::uint32_t>(ControllerButton::ps);

        // As in chiaki-ng on desktop. Fires once per press of the chord.
        constexpr auto combo = static_cast<std::uint32_t>(ControllerButton::l1)
            | static_cast<std::uint32_t>(ControllerButton::r1) | static_cast<std::uint32_t>(ControllerButton::l3)
            | static_cast<std::uint32_t>(ControllerButton::r3);
        bool chord = (state.buttons & combo) == combo;
        if (chord && !comboHeld)
            menu();
        comboHeld = chord;

        if (!last || !same(state, *last))
        {
            send(state);
            last = state;
        }
        std::this_thread::sleep_for(pollInterval);
    }
}

} // namespace chiharu::detail
