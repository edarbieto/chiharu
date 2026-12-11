// SPDX-License-Identifier: AGPL-3.0-only

#include "input.hpp"

#include <switch.h>

#include <algorithm>
#include <array>
#include <numbers>
#include <span>
#include <chrono>
#include <cstdint>
#include <optional>

namespace chiharu::detail
{

namespace
{

using libchiaking::controllers::ControllerButton;
using libchiaking::controllers::ControllerInput;
using libchiaking::controllers::ControllerState;
using libchiaking::controllers::MotionTracker;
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

constexpr auto motionInterval = std::chrono::milliseconds(10);

void copyMotion(const ControllerState& from, ControllerState& to)
{
    to.gyro_x   = from.gyro_x;
    to.gyro_y   = from.gyro_y;
    to.gyro_z   = from.gyro_z;
    to.accel_x  = from.accel_x;
    to.accel_y  = from.accel_y;
    to.accel_z  = from.accel_z;
    to.orient_x = from.orient_x;
    to.orient_y = from.orient_y;
    to.orient_z = from.orient_z;
    to.orient_w = from.orient_w;
}

// The motion sensors of the controller in use: the console in handheld
// mode, else player 1's Pro Controller or Joy-Con pair.
class Motion
{
  public:
    Motion()
    {
        hidGetSixAxisSensorHandles(&handheld, 1, HidNpadIdType_Handheld, HidNpadStyleTag_NpadHandheld);
        hidGetSixAxisSensorHandles(&fullKey, 1, HidNpadIdType_No1, HidNpadStyleTag_NpadFullKey);
        hidGetSixAxisSensorHandles(joyDual.data(), 2, HidNpadIdType_No1, HidNpadStyleTag_NpadJoyDual);
        for (auto handle : all())
            hidStartSixAxisSensor(handle);
    }

    ~Motion()
    {
        for (auto handle : all())
            hidStopSixAxisSensor(handle);
    }

    Motion(const Motion&)            = delete;
    Motion& operator=(const Motion&) = delete;

    // Feeds the newest sample, if new, to the tracker.
    void read(PadState& pad, MotionTracker& tracker)
    {
        auto styles = padGetStyleSet(&pad);
        // Of a Joy-Con pair, the right one: the hand that aims.
        HidSixAxisSensorHandle handle;
        if (styles & HidNpadStyleTag_NpadHandheld)
            handle = handheld;
        else if (styles & HidNpadStyleTag_NpadFullKey)
            handle = fullKey;
        else if (styles & HidNpadStyleTag_NpadJoyDual)
            handle = joyDual[1];
        else
            return;

        HidSixAxisSensorState sample{};
        if (hidGetSixAxisSensorStates(handle, &sample, 1) == 0 || sample.sampling_number == lastSample)
            return;
        lastSample = sample.sampling_number;

        // The Switch measures turns per second with z out of the screen and
        // y towards its top; the DualSense radians per second with y out of
        // its face and z towards the player. The Switch's accelerometer
        // also points the other way: gravity, where the DualSense reports
        // the push holding it up (flat on a table: z -1 here, y +1 there).
        constexpr float turn = 2.0f * std::numbers::pi_v<float>;
        auto time            = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch());
        const auto& gyro     = sample.angular_velocity;
        const auto& accel    = sample.acceleration;
        tracker.gyroscope({ gyro.x * turn, gyro.z * turn, -gyro.y * turn }, time);
        tracker.accelerometer({ -accel.x, -accel.z, accel.y }, time);
    }

  private:
    std::array<HidSixAxisSensorHandle, 4> all() const
    {
        return { handheld, fullKey, joyDual[0], joyDual[1] };
    }

    HidSixAxisSensorHandle handheld{}, fullKey{};
    std::array<HidSixAxisSensorHandle, 2> joyDual{};
    std::uint64_t lastSample = ~std::uint64_t{ 0 };
};

// The touch screen holds a virtual touchpad (see engine.hpp): an area
// standing for the whole DualSense touchpad and, under it, a bar that
// clicks it, since the screen senses no pressure. A finger keeps the role
// of the area it landed in until it lifts; fingers landing anywhere else
// are ignored, so a grip on the screen's edges sends nothing.
class Touchpad
{
  public:
    // Returns whether a finger is on either area.
    bool read(ControllerState& state)
    {
        HidTouchScreenState screen{};
        hidGetTouchScreenStates(&screen, 1);
        auto down = std::span(screen.touches, std::min<std::size_t>(screen.count, std::size(screen.touches)));

        for (auto& finger : fingers)
            if (finger && std::ranges::none_of(down, [&](const HidTouchState& t) { return t.finger_id == finger->finger; }))
            {
                if (finger->role == Role::pad)
                    input.stop_touch(finger->id);
                finger.reset();
            }

        for (const auto& touch : down)
        {
            auto known = std::ranges::find_if(fingers, [&](const auto& f) { return f && f->finger == touch.finger_id; });
            if (known != fingers.end())
            {
                if ((*known)->role == Role::pad)
                    input.move_touch((*known)->id, padX(touch.x), padY(touch.y));
                continue;
            }
            auto free = std::ranges::find_if(fingers, [](const auto& f) { return !f; });
            if (free == fingers.end())
                continue;
            Finger finger{ touch.finger_id, Role::ignored, 0 };
            if (inside(touchpadArea, touch))
            {
                // Both touchpad slots taken: a third finger does nothing.
                if (auto id = input.start_touch(padX(touch.x), padY(touch.y)))
                    finger = { touch.finger_id, Role::pad, *id };
            }
            else if (inside(touchClickArea, touch))
                finger.role = Role::click;
            *free = finger;
        }

        state.touches = input.state().touches;
        if (std::ranges::any_of(fingers, [](const auto& f) { return f && f->role == Role::click; }))
            state.buttons |= static_cast<std::uint32_t>(ControllerButton::touchpad);
        return std::ranges::any_of(fingers, [](const auto& f) { return f && f->role != Role::ignored; });
    }

    void lift()
    {
        input.set_idle();
        fingers = {};
    }

  private:
    enum class Role
    {
        ignored,
        pad,
        click,
    };

    struct Finger
    {
        std::uint32_t finger;
        Role role;
        std::uint8_t id; // touchpad identifier, for Role::pad
    };

    static bool inside(const TouchArea& area, const HidTouchState& touch)
    {
        return touch.x >= area.x && touch.x < area.x + area.width && touch.y >= area.y
            && touch.y < area.y + area.height;
    }

    // Area pixels to touchpad units (1920x1080), clamped: a finger sliding
    // off the area stays on the touchpad's edge.
    static std::uint16_t scale(std::uint32_t value, std::uint32_t start, std::uint32_t size, std::uint32_t units)
    {
        auto offset = std::clamp<std::int64_t>(static_cast<std::int64_t>(value) - start, 0, size - 1);
        return static_cast<std::uint16_t>(offset * (units - 1) / (size - 1));
    }

    static std::uint16_t padX(std::uint32_t x)
    {
        return scale(x, touchpadArea.x, touchpadArea.width, 1920);
    }

    static std::uint16_t padY(std::uint32_t y)
    {
        return scale(y, touchpadArea.y, touchpadArea.height, 1080);
    }

    ControllerInput input;
    std::array<std::optional<Finger>, 16> fingers; // as many as the screen reports
};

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

    Motion motion;
    MotionTracker tracker;
    Touchpad touchpad;
    hidInitializeTouchScreen();

    std::optional<ControllerInput> last;
    Clock::time_point lastSent;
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
            touchpad.lift();
        }
        else
        {
            motion.read(pad, tracker);
            if (tracker.sampled())
                tracker.apply(state);
            if (touchpad.read(state))
                touchedAt = Clock::now().time_since_epoch().count();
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

        // Motion counts as changed past a tiny epsilon, so a controller
        // at rest isn't resent forever. A change of motion alone waits for
        // motionInterval: sent at the sensor's own ~200 Hz it crowds the
        // Wi-Fi enough to make audio packets arrive late.
        ControllerInput current(state);
        if (!last || !current.matches(*last))
        {
            bool motionOnly = false;
            if (last)
            {
                auto stillOtherwise = state;
                copyMotion(last->state(), stillOtherwise);
                motionOnly = ControllerInput(stillOtherwise).matches(*last);
            }
            if (!motionOnly || now - lastSent >= motionInterval)
            {
                send(state);
                last     = current;
                lastSent = now;
            }
        }
        std::this_thread::sleep_for(pollInterval);
    }
}

} // namespace chiharu::detail
