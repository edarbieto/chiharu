// SPDX-License-Identifier: AGPL-3.0-only
//
// The engine's public face. It keeps the core's headers out of the shell:
// only plain types cross this line, and the engine never calls the shell.

#pragma once

#include <deko3d.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace chiharu
{

enum class Presence
{
    unknown,
    ready,
    standby,
    not_nearby,
};

struct ConsoleInfo
{
    std::string id; // hardware id: stable across renames and address changes
    std::string name;
    std::string host;
    Presence presence;
    bool paired;
};

struct NetworkState
{
    std::vector<ConsoleInfo> consoles;
    bool network_available;
    bool failed; // the search stopped on an error, not on request
};

enum class SignInStep
{
    preparing,
    awaiting_approval, // url and code are set: show them as a QR code
    signing_in,
};

struct SignInPrompt
{
    SignInStep step;
    std::string url;
    std::string code;
};

enum class SignInError
{
    cancelled,
    declined,
    expired,
    network,
    failed,
};

enum class PairError
{
    bad_pin, // not eight digits; nothing was sent
    not_signed_in,
    unknown_console,
    refused, // usually a wrong PIN
    unreachable,
    timed_out,
    cancelled,
    not_saved,
    failed,
};

enum class StreamEvent
{
    connecting,
    waking, // the console was in rest mode
    playing,
    menu_requested, // L, R, L3 and R3 pressed together: show the stream menu
    // The last event of a stream is one of these:
    left, // by stopStream()
    finished, // the console ended it normally
    console_in_use,
    not_paired,
    unreachable,
    failed,
};

// One second of a stream, seen from this side. "Shown" is when a picture
// is drawn into the UI's frame; the screen shows it at its next refresh.
struct StreamStats
{
    std::uint32_t width = 0, height = 0;
    float fps_decoded = 0, fps_shown = 0;
    float fps_ui = 0; // frames the UI drew
    float ui_worst_ms = 0; // the longest gap between two of them
    float mbps = 0; // video received
    float decode_ms = 0; // in the hardware decoder
    float arrival_decoded_ms = 0; // from arrival: waiting, then decoding
    float decoded_shown_ms = 0; // waiting for the UI's frame
    float arrival_shown_ms = 0;
    std::uint32_t dropped = 0; // frames lost on this side
    float round_trip_ms = 0; // network, as the session measures it; 0 if unknown
};

// The virtual touchpad on the touch screen, in screen pixels (1280x720).
// The touchpad area stands for the whole DualSense touchpad; touching the
// bar under it clicks the touchpad, alone or with a finger on the area.
struct TouchArea
{
    std::uint32_t x, y, width, height;
};
inline constexpr TouchArea touchpadArea{ 320, 24, 640, 320 }; // ~2:1, as the real one
inline constexpr TouchArea touchClickArea{ 320, 360, 640, 80 };

// How streams are played; saved on the SD card. A change applies to the
// next stream.
struct Settings
{
    std::uint32_t height       = 720; // 360, 540, 720 or 1080
    std::uint32_t fps          = 60; // 30 or 60
    std::uint32_t bitrate_kbps = 0; // 0: picked for the resolution
    bool hevc                  = false; // H.265 instead of H.264
    bool frame_pacing          = false; // smoother, at up to a frame more delay
    bool swap_buttons          = false; // A/B and X/Y by label, not by position
    std::uint32_t vibration    = 1; // 0 off, 1 low, 2 mid, 3 high
    // On by default while latency is being measured.
    bool show_stats            = true;

    bool operator==(const Settings&) const = default;
};

// Where the stream is drawn: the renderer's deko3d objects, lent for one
// frame. The picture fills the framebuffer.
struct VideoTarget
{
    DkDevice device;
    DkQueue queue;
    std::uint32_t width, height; // framebuffer, in pixels
    // Two slots of the image descriptor set the renderer keeps bound, a way
    // to write them, and a linear, clamped sampler of its sampler set.
    std::array<std::uint32_t, 2> images;
    std::uint32_t sampler;
    std::function<void(DkCmdBuf, std::uint32_t slot, const DkImageDescriptor&)> writeImage;
};

class Engine
{
  public:
    enum class OpenError
    {
        no_crypto,
        no_http,
        storage,
    };

    // data_dir holds the engine's records; it is created when missing.
    static std::expected<std::unique_ptr<Engine>, OpenError> open(const std::string& data_dir);
    ~Engine();

    Engine(const Engine&)            = delete;
    Engine& operator=(const Engine&) = delete;

    // Callbacks below run on engine threads, never on the caller's.

    // Searches the local network until stopSearch(), once per change.
    using NetworkListener = std::function<void(const NetworkState&)>;
    void startSearch(NetworkListener listener);
    void stopSearch();

    Settings settings() const;
    // False if it couldn't be written; it still applies until the app
    // closes.
    bool saveSettings(const Settings& settings);

    // The signed-in PSN account's online id, if any.
    std::optional<std::string> account() const;
    void signOut();

    // Sign-in and pairing share one task thread: starting either cancels
    // the one running, and cancelTask() ends it.
    using SignInProgress = std::function<void(const SignInPrompt&)>;
    using SignInDone     = std::function<void(std::expected<std::string, SignInError>)>; // online id
    void startSignIn(SignInProgress progress, SignInDone done);

    // The console must be showing its PIN (Settings > System > Remote Play
    // > Pair Device). On success the console comes back paired.
    using PairDone = std::function<void(std::expected<ConsoleInfo, PairError>)>;
    void startPairing(const std::string& console_id, const std::string& pin, PairDone done);

    void cancelTask();

    // Plays on a paired console. Events arrive on the session's thread,
    // ending with one of the last ones; a refused start reports that alone.
    // Starting a stream ends the one before.
    using StreamListener = std::function<void(StreamEvent)>;
    void startStream(const std::string& console_id, StreamListener listener);
    // Ends the stream and waits for the session to end. rest asks the
    // console to enter rest mode first.
    void stopStream(bool rest = false);

    // While paused the console sees an idle controller: for UI shown over
    // the stream, such as its menu.
    void pauseInput(bool paused);

    // Sends the PS button: a short press opens the console's control
    // center, a held one its home screen.
    void pressPs(bool held);

    // When a finger was last on the virtual touchpad: the shell shows the
    // areas for a moment after. The clock's epoch when never.
    std::chrono::steady_clock::time_point lastTouch() const;

    // The stream's last full second; nothing without a stream.
    std::optional<StreamStats> streamStats();

    // Draws the newest picture into the frame being rendered, before the
    // UI is drawn over it. Render thread only. False while there is none.
    bool drawVideo(const VideoTarget& target);

  private:
    struct Impl;
    explicit Engine(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl;
};

} // namespace chiharu
