#pragma once

#include "derp.hpp"
#include "disco.hpp"
#include "netmap.hpp"
#include "wireguard.hpp"

#include <tunnel.hpp>

#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

// Moves IP packets between this device and its peers: WireGuard sessions
// keyed by node key. They start through a DERP relay; disco pings over a
// UDP socket of our own then look for a direct path to each peer in use
// and, once one answers, packets take it instead. One thread reads the
// relay and runs the timers, another reads the socket; send() encrypts on
// the caller's thread.
namespace chiharu::tailscale {

class DataPlane
{
public:
    // announce: the relay region this device listens at and the UDP
    // endpoints it can be reached at, for the coordination server to tell
    // peers. Called when either changes.
    using Announce = std::function<void(int region, const std::vector<Endpoint>& endpoints)>;
    DataPlane(const KeyPair& node, const KeyPair& disco, Announce announce);
    ~DataPlane();

    void update(const NetMap& map);
    // A new node key (the old one expired): sessions and the relay start over.
    void setNode(const KeyPair& node);
    void setReceiver(modules::Tunnel::Receiver receiver);
    bool send(Bytes packet);
    std::uint32_t address() const;
    std::vector<Route> routes() const;

private:
    // Where a peer's packets go: a direct endpoint that answered a ping
    // lately, or the relay.
    struct Path
    {
        std::vector<Endpoint> learned; // from call-me-maybe and pings we got
        std::optional<Endpoint> best;
        Clock::duration latency{};
        Clock::time_point confirmed;     // the last pong from best
        Clock::time_point lastPing;      // to every candidate
        Clock::time_point lastHeartbeat; // to best alone
        Clock::time_point lastCallMeMaybe;
    };
    struct SentPing
    {
        Key peer;
        Endpoint to;
        Clock::time_point sent;
    };
    struct Outgoing
    {
        Key peer;
        std::vector<std::uint8_t> message;
        std::optional<Endpoint> direct; // through the relay when empty
    };

    void run(std::stop_token stop);
    void readSocket(std::stop_token stop);
    void onRelayed(const Key& from, Bytes message);
    void onDatagram(const Endpoint& from, Bytes datagram);
    // Under mutex.
    void onDisco(Bytes packet, const std::optional<Endpoint>& from, std::vector<Outgoing>& out);
    void onWireGuard(const Key& from, Bytes message, std::vector<Outgoing>& out, std::vector<std::uint8_t>& packet);
    void discover(Clock::time_point now, std::vector<Outgoing>& out);
    std::optional<Endpoint> directFor(const Key& peer, Clock::time_point now) const;
    WireGuard* sessionFor(const Key& key);
    const Peer* peerByKey(const Key& key) const;
    int wantedRegion() const;

    void tick(Clock::time_point now);
    void probeOwnEndpoints(Clock::time_point now);
    void transmit(const std::vector<Outgoing>& out);

    KeyPair node;
    const KeyPair disco;
    Announce announce;
    Derp derp;
    int derpRegion = 0; // written by the run thread under mutex
    std::atomic<bool> relayUp = false;
    int socket = -1;
    std::uint16_t localPort = 0;

    mutable std::mutex mutex;
    NetMap map;
    std::map<Key, std::unique_ptr<WireGuard>> sessions;
    std::map<Key, std::deque<std::vector<std::uint8_t>>> waiting; // packets until a session is up
    std::map<Key, Path> paths;
    std::map<disco::TxId, SentPing> pings;
    std::map<std::uint64_t, Key> sources; // a UDP source (ip << 16 | port) and the peer it is
    std::vector<Endpoint> ownEndpoints;   // announced
    std::optional<Endpoint> stunned;      // as a STUN server sees us
    disco::TxId stunTx{};
    Clock::time_point lastStun;
    modules::Tunnel::Receiver receiver;

    std::jthread socketThread;
    std::jthread thread; // last: stops first
};

} // namespace chiharu::tailscale
