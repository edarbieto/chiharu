#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <vector>

// What a network module gives the engine: a tunnel that carries IPv4
// packets to some networks (routes) from an address of its own. The
// engine runs the TCP/IP on top and plugs it into the core's network.
namespace chiharu::modules {

struct TunnelRoute
{
    std::uint32_t address = 0; // host order
    int bits              = 0;
    bool contains(std::uint32_t ip) const
    {
        auto mask = bits == 0 ? 0u : ~0u << (32 - bits);
        return (ip & mask) == (address & mask);
    }
};

class Tunnel
{
public:
    virtual ~Tunnel() = default;

    // Packets out of the tunnel, for this device. Called on the tunnel's
    // thread; set before sending anything.
    using Receiver = std::function<void(std::span<const std::uint8_t> packet)>;
    virtual void setReceiver(Receiver receiver) = 0;

    // A packet into the tunnel. Any thread; false when it can't go (no
    // route, or the tunnel is down), as a dropped packet.
    virtual bool send(std::span<const std::uint8_t> packet) = 0;

    // This device's address inside, 0 while the tunnel is down.
    virtual std::uint32_t address() const = 0;
    virtual std::vector<TunnelRoute> routes() const = 0;
    // The largest packet send() takes.
    virtual int mtu() const = 0;
};

} // namespace chiharu::modules
