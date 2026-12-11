// SPDX-License-Identifier: AGPL-3.0-only

#include "input.hpp"

#include <switch.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <variant>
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

// Plays the console's feedback on the HD rumble of the controller in use.
// Rumble (PS4 games) is a steady level per motor until changed. Haptics
// (PS5 games) are 3 kHz audio for the DualSense's actuators: each burst is
// turned into its loudness every 5 ms and played back step by step, at
// most 100 ms behind, so a slow burst can't leave the rumble lagging.
class Vibration
{
  public:
    // level: 1 low, 2 mid, 3 high. The Switch's HD rumble is stronger
    // than a DualSense's: full scale felt too strong, even 35% a lot.
    explicit Vibration(std::uint32_t level)
        : strength(level == 1 ? 0.25f : level == 2 ? 0.45f : 0.7f)
    {
        hidInitializeVibrationDevices(handheld.data(), 2, HidNpadIdType_Handheld, HidNpadStyleTag_NpadHandheld);
        hidInitializeVibrationDevices(fullKey.data(), 2, HidNpadIdType_No1, HidNpadStyleTag_NpadFullKey);
        hidInitializeVibrationDevices(joyDual.data(), 2, HidNpadIdType_No1, HidNpadStyleTag_NpadJoyDual);
    }

    ~Vibration()
    {
        for (auto* handles : { &handheld, &fullKey, &joyDual })
            send(*handles, {});
    }

    Vibration(const Vibration&)            = delete;
    Vibration& operator=(const Vibration&) = delete;

    void feedback(const libchiaking::controllers::ControllerFeedback& feedback)
    {
        namespace lcc = libchiaking::controllers;
        std::scoped_lock lock(mutex);
        if (const auto* rumble = std::get_if<lcc::Rumble>(&feedback.fact))
            steady = { rumble->left / 255.0f, rumble->right / 255.0f };
        else if (const auto* haptics = std::get_if<lcc::HapticAudio>(&feedback.fact); haptics && haptics->playable())
        {
            auto samples = haptics->pcm.size() / sizeof(std::int16_t);
            for (std::size_t start = 0; start < samples; start += stepSamples)
            {
                Level level;
                std::size_t count = 0;
                for (std::size_t i = start; i < std::min(samples, start + stepSamples) - 1; i += 2, ++count)
                {
                    level.left += std::abs(sample(haptics->pcm, i));
                    level.right += std::abs(sample(haptics->pcm, i + 1));
                }
                if (count)
                    steps.push_back({ std::min(1.0f, level.left / count * gain), std::min(1.0f, level.right / count * gain) });
            }
            while (steps.size() > maxSteps)
                steps.pop_front();
        }
    }

    // On the input thread, every poll.
    void update(PadState& pad, Clock::time_point now, bool paused)
    {
        Level level;
        {
            std::scoped_lock lock(mutex);
            if (now >= nextStep)
            {
                playing = {};
                if (!steps.empty())
                {
                    playing = steps.front();
                    steps.pop_front();
                    nextStep = now + stepTime;
                }
            }
            level = { std::max(steady.left, playing.left) * strength, std::max(steady.right, playing.right) * strength };
        }
        if (paused)
            level = {};

        auto styles  = padGetStyleSet(&pad);
        auto* target = (styles & HidNpadStyleTag_NpadHandheld) ? &handheld
            : (styles & HidNpadStyleTag_NpadFullKey)           ? &fullKey
            : (styles & HidNpadStyleTag_NpadJoyDual)           ? &joyDual
                                                               : nullptr;
        if (target != current)
        {
            if (current)
                send(*current, {});
            current = target;
            sent.reset();
        }
        if (current && sent != level)
        {
            send(*current, level);
            sent = level;
        }
    }

  private:
    struct Level
    {
        float left = 0, right = 0;
        bool operator==(const Level&) const = default;
    };

    using Handles = std::array<HidVibrationDeviceHandle, 2>;

    // The frequencies libnx's examples use: a low thump and a higher buzz.
    static void send(const Handles& handles, Level level)
    {
        std::array<HidVibrationValue, 2> values{};
        values[0] = { level.left, 160.0f, level.left, 320.0f };
        values[1] = { level.right, 160.0f, level.right, 320.0f };
        hidSendVibrationValues(handles.data(), values.data(), 2);
    }

    static float sample(std::span<const std::byte> pcm, std::size_t index)
    {
        std::int16_t value;
        std::memcpy(&value, pcm.data() + index * sizeof value, sizeof value);
        return value / 32768.0f;
    }

    static constexpr auto stepTime          = std::chrono::milliseconds(5);
    static constexpr std::size_t stepSamples = 3000 / 200 * 2; // 5 ms of stereo at 3 kHz
    static constexpr std::size_t maxSteps    = 20; // 100 ms
    // Haptic audio is quiet next to a full-scale rumble.
    static constexpr float gain = 3.0f;

    float strength;
    Handles handheld{}, fullKey{}, joyDual{};
    const Handles* current = nullptr;
    std::optional<Level> sent;

    std::mutex mutex; // feedback arrives on the session's thread
    Level steady, playing;
    std::deque<Level> steps;
    Clock::time_point nextStep;
};

Input::Input(Send send, Menu menu, const Settings& settings)
    : send(std::move(send))
    , menu(std::move(menu))
    , swapButtons(settings.swap_buttons)
    , vibration(settings.vibration ? std::make_unique<Vibration>(settings.vibration) : nullptr)
{
    thread = std::jthread([this](std::stop_token stop) { run(stop); });
}

Input::~Input()
{
    thread.request_stop();
    thread.join();
}

void Input::feedback(const libchiaking::controllers::ControllerFeedback& feedback)
{
    if (vibration)
        vibration->feedback(feedback);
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

        if (vibration)
            vibration->update(pad, now, paused);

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
