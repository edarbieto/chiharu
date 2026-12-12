// SPDX-License-Identifier: AGPL-3.0-only
//
// The services the core runs on: the core's stock curl services, put
// together here instead of through CurlPlatformServices only to choose
// the network. With a tunnel module built in, it is the TunnelNetwork.

#pragma once

#include <libchiaking/platform/default_factory.hpp>
#include <libchiaking/platform/diagnostics/default.hpp>
#include <libchiaking/platform/http/curl/provider.hpp>
#include <libchiaking/platform/storage/default.hpp>
#include <libchiaking/platform/websocket/curl/provider.hpp>

#ifdef CHIHARU_TUNNEL
#include "tunnel_network.hpp"
#endif

#include <memory>
#include <string>

namespace chiharu::detail
{

namespace lcp = libchiaking::platform;

class Platform
{
  public:
#ifdef CHIHARU_TUNNEL
    using Network = TunnelNetwork;
#else
    using Network = lcp::DefaultNetworkProvider;
#endif

    Platform(std::string storageRoot, std::unique_ptr<lcp::CryptoProvider> crypto)
        : network_(threading_, clock_)
        , crypto_(std::move(crypto))
        , storage_(std::move(storageRoot))
        , diagnostics_("chiharu", "engine")
        , http_(threading_)
        , websocket_(threading_, clock_)
        , factory_(lcp::PlatformProviders{
              .threading   = &threading_,
              .clock       = &clock_,
              .network     = &network_,
              .crypto      = crypto_.get(),
              .http        = &http_,
              .websocket   = &websocket_,
              .diagnostics = &diagnostics_,
          })
    {
    }

    Platform(const Platform&)            = delete;
    Platform& operator=(const Platform&) = delete;

    lcp::PlatformFactory& factory() noexcept { return factory_; }
    lcp::DefaultStorageProvider& storage() noexcept { return storage_; }
    Network& network() noexcept { return network_; }

  private:
    lcp::DefaultThreadingProvider threading_;
    lcp::SteadyClock clock_;
    Network network_;
    std::unique_ptr<lcp::CryptoProvider> crypto_;
    lcp::DefaultStorageProvider storage_;
    lcp::DefaultDiagnosticsProvider diagnostics_;
    lcp::CurlHttpProvider http_;
    lcp::CurlWebSocketProvider websocket_;
    lcp::DefaultPlatformFactory factory_;
};

} // namespace chiharu::detail
