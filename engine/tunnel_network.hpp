// SPDX-License-Identifier: AGPL-3.0-only
//
// The core's network with a tunnel beside the real one: sockets go through
// the tunnel (a network module, such as Tailscale) when their destination
// is on one of its routes and not on the network this Switch is on, and
// through the system's sockets otherwise. TCP/IP inside the tunnel is
// lwIP's. With no tunnel attached everything is the system's, as before.

#pragma once

#include <tunnel.hpp>

#include <libchiaking/platform/net/default.hpp>

#include <functional>
#include <memory>
#include <vector>

namespace chiharu::detail
{

namespace lcp = libchiaking::platform;

class TunnelNetwork final : public lcp::NetworkProvider
{
  public:
    TunnelNetwork(lcp::ThreadingProvider& threading, const lcp::ClockProvider& clock);
    ~TunnelNetwork() override;

    // nullptr detaches. The tunnel must outlive its attachment.
    void attach(modules::Tunnel* tunnel);
    // What the tunnel reaches right now (empty while it is down).
    std::vector<modules::TunnelRoute> routes() const;
    // Called on the network's own thread when routes() changes. Clearing
    // it waits for a call under way.
    void onRoutesChanged(std::function<void()> callback);
    // Whether sockets to this destination go through the tunnel.
    bool carries(const lcp::IpAddress& destination) const;

    lcp::SocketProvider& sockets() noexcept override;
    lcp::PollerProvider& pollers() noexcept override;
    lcp::DnsProvider& dns() noexcept override;
    lcp::InterfacesProvider& interfaces() noexcept override;
    lcp::NetworkCapabilities capabilities() const noexcept override;

    struct Impl; // shared with the sockets and pollers it makes

  private:
    std::unique_ptr<Impl> impl;
};

} // namespace chiharu::detail
