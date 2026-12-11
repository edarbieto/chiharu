// SPDX-License-Identifier: AGPL-3.0-only

#include "engine.hpp"
#include "memory_stores.hpp"

#include <libchiaking/chiaki_ng.hpp>
#include <libchiaking/platform/crypto/libnx/provider.hpp>
#include <libchiaking/platform/curl/services.hpp>
#include <libchiaking/platform/runtime/random_provider.hpp>

#include <filesystem>
#include <optional>
#include <thread>

namespace chiharu
{

namespace lc = libchiaking;

namespace
{

Presence toPresence(lc::consoles::Presence presence)
{
    switch (presence)
    {
        case lc::consoles::Presence::ready:
            return Presence::ready;
        case lc::consoles::Presence::rest_mode:
            return Presence::standby;
        case lc::consoles::Presence::not_nearby:
            return Presence::not_nearby;
        case lc::consoles::Presence::unknown:
            break;
    }
    return Presence::unknown;
}

ConsoleInfo toInfo(const lc::consoles::Console& console)
{
    auto address = console.last_address();
    return ConsoleInfo{
        .id       = console.hardware_id().text(),
        .name     = console.name(),
        .host     = address ? address->text() : std::string{},
        .presence = toPresence(console.presence()),
        .paired   = console.is_paired(),
    };
}

class Watcher final : public lc::consoles::NetworkWatcher
{
  public:
    explicit Watcher(Engine::NetworkListener& listener)
        : listener(listener)
    {
    }

    void on_view(const lc::consoles::NetworkView& view) override
    {
        NetworkState state{ {}, view.network_available, false };
        for (const auto& console : view.nearby)
            state.consoles.push_back(toInfo(*console));
        listener(state);
    }

  private:
    Engine::NetworkListener& listener;
};

} // namespace

struct Engine::Impl
{
    // Declaration order is construction order: the crypto provider borrows
    // random, and the core borrows the services and stores.
    lc::platform::SystemSecureRandom random;
    lc::platform::CurlPlatformServices services;
    detail::MemoryConsoleStore consoleStore;
    detail::MemoryCredentialStore credentialStore;
    detail::MemoryDatacenterStore datacenterStore;
    std::optional<lc::ChiakiNg> core;

    std::optional<lc::platform::StopSource> searchStop;
    std::jthread searchThread;

    explicit Impl(const std::string& data_dir)
        : services(data_dir, "chiharu", "engine",
              std::make_unique<lc::platform::libnx::LibnxCryptoProvider>(random))
    {
    }
};

Engine::Engine(std::unique_ptr<Impl> impl)
    : impl(std::move(impl))
{
}

Engine::~Engine()
{
    stopSearch();
}

std::expected<std::unique_ptr<Engine>, Engine::OpenError> Engine::open(const std::string& data_dir)
{
    std::error_code error;
    std::filesystem::create_directories(data_dir, error);
    if (error)
        return std::unexpected(OpenError::storage);

    auto impl    = std::make_unique<Impl>(data_dir);
    auto opened  = lc::ChiakiNg::open(impl->services.factory(),
        lc::ChiakiNg::Stores{
            .credentials = impl->credentialStore,
            .consoles    = impl->consoleStore,
            .datacenters = impl->datacenterStore,
            .devices     = nullptr,
            .records     = impl->services.storage(),
        });
    if (!opened)
        return std::unexpected(opened.error() == lc::ChiakiNg::Missing::crypto ? OpenError::no_crypto
                                                                               : OpenError::no_http);
    impl->core.emplace(std::move(*opened));
    return std::unique_ptr<Engine>(new Engine(std::move(impl)));
}

void Engine::startSearch(NetworkListener listener)
{
    if (impl->searchThread.joinable())
        return;

    impl->searchStop.emplace();
    impl->searchThread = std::jthread([this, listener = std::move(listener)]() mutable {
        Watcher watcher(listener);
        auto result = impl->core->consoles().find_on_my_network({}, watcher, impl->searchStop->token());
        if (!result)
            listener(NetworkState{ {}, false, true });
    });
}

void Engine::stopSearch()
{
    if (!impl->searchThread.joinable())
        return;
    impl->searchStop->request_stop();
    impl->searchThread.join();
}

} // namespace chiharu
