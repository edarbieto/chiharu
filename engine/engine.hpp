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
#include <stop_token>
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

// What the console says it is. A Pro answers like the base model.
enum class Generation
{
    ps4,
    ps5,
};

struct ConsoleInfo
{
    std::string id; // hardware id: stable across renames and address changes
    std::string name;
    std::string host; // the last address it answered from
    Generation generation;
    // not_nearby: paired, but not answering on this network.
    Presence presence;
    bool paired;
    bool added_by_hand = false; // its address is one of Engine::addresses()
    std::optional<float> ping_ms; // round trip to its address, while nearby
};

// A paired console that doesn't answer at home is played through PSN.
inline bool overInternet(const ConsoleInfo& console)
{
    return console.paired && console.presence == Presence::not_nearby;
}

struct NetworkState
{
    std::vector<ConsoleInfo> consoles; // nearby first, then paired ones away
    // Addresses added by hand that no console answers from.
    std::vector<std::string> silent_addresses;
    bool network_available;
    bool failed; // the search stopped on an error, not on request
};

enum class AddressError
{
    invalid, // not an IPv4 address a console can have
    too_many,
    not_saved,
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
    reaching, // opening a path to the console through PSN: the slow part
    starting, // the console is starting the stream
    playing,
    menu_requested, // L, R, L3 and R3 pressed together: show the stream menu
    // The last event of a stream is one of these:
    left, // by stopStream()
    finished, // the console ended it normally
    console_in_use,
    not_paired,
    unreachable,
    busy, // the last stream, left while connecting, is still closing
    sign_in_needed, // over the internet: the PSN sign-in is missing or expired
    remote_play_disabled, // PSN lists the console with Remote Play off
    failed,
};

// The last full second of a stream, but stalled_ms, which is live. "Shown"
// is when a picture is drawn into the UI's frame; the screen shows it at
// its next refresh. Times on this side are averages over the frames of
// the second, so they say nothing when none came: see fps and stalled_ms.
struct StreamStats
{
    // The picture, as the console describes it.
    std::uint32_t width = 0, height = 0, fps = 0;
    bool hevc           = false;
    bool over_internet  = false; // through PSN
    bool through_tunnel = false; // through Tailscale
    float mbps          = 0; // video received

    // The network, as the session measures it; nullopt until it has.
    std::optional<float> round_trip_ms;
    std::optional<float> round_trip_max_ms; // the largest of the last ten seconds
    std::optional<float> jitter_ms; // how unevenly packets arrive
    std::optional<float> loss_percent; // packets lost in the last second

    // Frames.
    float fps_decoded = 0, fps_shown = 0;
    std::uint32_t dropped = 0; // lost on this side: decoded but never shown
    float stalled_ms      = 0; // since the last new picture, once that is long

    // This side.
    float decode_ms        = 0; // in the hardware decoder, with its queue
    float decoded_shown_ms = 0; // waiting for the UI's frame
    float arrival_shown_ms = 0;
    float fps_ui = 0, ui_worst_ms = 0; // the UI's frames, and its longest gap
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
    // Over the internet, through PSN: the console's upload and the
    // network's limits rule, and more than fits piles up as seconds of
    // delay. Frame rate and codec are shared.
    std::uint32_t away_height       = 720;
    std::uint32_t away_bitrate_kbps = 5000;
    bool hevc                  = false; // H.265 instead of H.264
    bool frame_pacing          = true; // smoother, at up to a frame more delay
    bool swap_buttons          = false; // A/B and X/Y by label, not by position
    std::uint32_t vibration    = 1; // 0 off, 1 low, 2 mid, 3 high
    bool show_stats            = false;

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

// This device on the user's tailnet (Tailscale), reaching their home
// network from away through a device there that routes it.
struct TailscaleStatus
{
    enum class State
    {
        off,         // not signed in
        connecting,
        needs_login, // login_url is where to approve this device
        connected,
        failed,      // retrying on its own; error says why
    };
    State state = State::off;
    std::string login_url;
    std::string error;
    std::string address;             // this device's, once connected
    std::vector<std::string> routes; // networks reachable through the tailnet, "192.168.1.0/24"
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

    // The search runs on its own from open() on: it watches the network
    // and measures the round trip to each console nearby every few
    // seconds. The listener gets the current state at once and then each
    // change; an empty one stops listening. Never waits for the search.
    using NetworkListener = std::function<void(const NetworkState&)>;
    void watchNetwork(NetworkListener listener);
    // Asks the network again at once, for a console just turned on.
    void refreshSearch();

    // Addresses searched one by one besides the broadcast, for a console
    // a broadcast doesn't reach (another subnet, say). Saved; a change
    // restarts a running search.
    std::vector<std::string> addresses() const;
    std::expected<void, AddressError> addAddress(const std::string& address);
    bool removeAddress(const std::string& address);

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

    // Whether this build has Tailscale at all.
    static bool hasTailscale();
    // Calls listener at once and on every change until replaced (an empty
    // listener stops it).
    using TailscaleListener = std::function<void(const TailscaleStatus&)>;
    void watchTailscale(TailscaleListener listener);
    // Joins the tailnet: the status asks for approval at a URL the first
    // time. Once approved, it reconnects on every start until signed out.
    void tailscaleSignIn();
    // Removes this device from the tailnet.
    void tailscaleSignOut();

    // Plays on a paired console: on this network when it answers here,
    // through PSN when not (see overInternet). Events arrive on an engine
    // thread, ending with one of the last ones; a refused start reports
    // that alone. Starting a stream ends the one before.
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
    // On the search service's thread.
    void serveSearch(std::stop_token stop);
    void startSearch();
    void stopSearch();
    void restartSearch(); // any thread: asks the service

    struct Impl;
    explicit Engine(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl;
};

} // namespace chiharu
