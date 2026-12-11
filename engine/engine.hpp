// SPDX-License-Identifier: AGPL-3.0-only
//
// The engine's public face. It keeps the core's headers out of the shell:
// only plain types cross this line, and the engine never calls the shell.

#pragma once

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
    // The last event of a stream is one of these:
    left, // by stopStream()
    finished, // the console ended it normally
    console_in_use,
    not_paired,
    unreachable,
    failed,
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
    // Leaves the console as it is and waits for the session to end.
    void stopStream();

  private:
    struct Impl;
    explicit Engine(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl;
};

} // namespace chiharu
