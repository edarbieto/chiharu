#pragma once

#include "crypto.hpp"
#include "tailscale.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

// The tailnet as the coordination server describes it: this device, its
// peers and the DERP relays. Built from the first map response and kept
// up to date by the deltas that follow.
namespace chiharu::tailscale {

struct Endpoint
{
    std::uint32_t ip = 0; // host order
    std::uint16_t port = 0;
    bool operator==(const Endpoint&) const = default;
};

struct Peer
{
    std::int64_t id = 0;
    std::string name;
    Key key{};
    Key disco{};
    std::vector<Route> addresses; // its own, on the tailnet
    std::vector<Route> allowed;   // those and the routes reachable through it
    std::vector<Endpoint> endpoints;
    int derp_region = 0;
};

struct DerpNode
{
    std::string host;
    std::string ipv4;
    int port      = 443;
    int stun_port = 3478;
    bool stun_only = false;
};

struct DerpRegion
{
    int id = 0;
    std::string code;
    std::vector<DerpNode> nodes;
};

struct NetMap
{
    std::vector<Route> self_addresses;
    std::string login;
    std::map<std::int64_t, Peer> peers;
    std::map<int, DerpRegion> derp;

    // One map response (JSON). False when it can't be read.
    bool apply(std::string_view json);

    std::vector<Route> routes() const; // what peers carry beyond their own address
    const Peer* peerFor(std::uint32_t ip) const;
};

bool parseRoute(std::string_view text, Route& route);
bool parseEndpoint(std::string_view text, Endpoint& endpoint);
std::string ipText(std::uint32_t ip);

} // namespace chiharu::tailscale
