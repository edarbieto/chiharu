// SPDX-License-Identifier: AGPL-3.0-only
//
// The engine's public face. It keeps the core's headers out of the shell:
// only plain types cross this line, and the engine never calls the shell.

#pragma once

#include <expected>
#include <functional>
#include <memory>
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

    // Searches the local network on an engine thread until stopSearch().
    // The listener runs on that thread, once per change.
    using NetworkListener = std::function<void(const NetworkState&)>;
    void startSearch(NetworkListener listener);
    void stopSearch();

  private:
    struct Impl;
    explicit Engine(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl;
};

} // namespace chiharu
