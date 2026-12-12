#pragma once

#include "derp.hpp"
#include "netmap.hpp"
#include "wireguard.hpp"

#include <tunnel.hpp>

#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

// Moves IP packets between this device and its peers: WireGuard sessions
// keyed by node key, carried through a DERP relay. One thread reads the
// relay and runs the timers; send() encrypts on the caller's thread.
namespace chiharu::tailscale {

class DataPlane
{
public:
    // homeChanged: the relay region this device now listens at, for the
    // coordination server to tell peers.
    DataPlane(const KeyPair& node, std::function<void(int region)> homeChanged);
    ~DataPlane();

    void update(const NetMap& map);
    // A new node key (the old one expired): sessions and the relay start over.
    void setNode(const KeyPair& node);
    void setReceiver(modules::Tunnel::Receiver receiver);
    bool send(Bytes packet);
    std::uint32_t address() const;
    std::vector<Route> routes() const;

private:
    void run(std::stop_token stop);
    void onRelayed(const Key& from, Bytes message);
    void tick(Clock::time_point now);
    WireGuard* sessionFor(const Key& key); // under mutex
    int wantedRegion() const;              // under mutex

    KeyPair node;
    std::function<void(int)> homeChanged;
    Derp derp;
    int derpRegion = 0; // run thread only
    std::atomic<bool> relayUp = false;

    mutable std::mutex mutex;
    NetMap map;
    std::map<Key, std::unique_ptr<WireGuard>> sessions;
    std::map<Key, std::deque<std::vector<std::uint8_t>>> waiting; // packets until a session is up
    modules::Tunnel::Receiver receiver;

    std::jthread thread; // last: stops first
};

} // namespace chiharu::tailscale
