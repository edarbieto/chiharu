#include "dataplane.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstring>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace chiharu::tailscale {

namespace {

using namespace std::chrono_literals;

constexpr std::size_t maxWaiting = 32;
constexpr std::size_t maxLearned = 8;
// Tailscale's own timings: a direct path is trusted for a while after a
// pong, kept alive with a ping every few seconds, and given up when the
// pongs stop.
constexpr auto trustFor      = 6500ms;
constexpr auto heartbeat     = 3s;
constexpr auto searchEvery   = 2s;  // pings to every candidate, no path yet
constexpr auto upgradeEvery  = 30s; // ... with one, for a better one
constexpr auto callMeEvery   = 5s;
constexpr auto pingTimeout   = 5s;
constexpr auto stunEvery     = 30s;
constexpr auto stunRetry     = 3s;
// Where a ping that came through the relay is said to come from.
constexpr std::uint32_t derpMagicIp = 0x7f030328; // 127.3.3.40

std::uint32_t destinationOf(Bytes packet)
{
    if (packet.size() < 20 || (packet[0] >> 4) != 4)
        return 0;
    return std::uint32_t(packet[16]) << 24 | std::uint32_t(packet[17]) << 16 | std::uint32_t(packet[18]) << 8 | packet[19];
}

std::uint64_t sourceKey(const Endpoint& endpoint)
{
    return std::uint64_t(endpoint.ip) << 16 | endpoint.port;
}

std::string text(const Endpoint& endpoint)
{
    return ipText(endpoint.ip) + ":" + std::to_string(endpoint.port);
}

sockaddr_in socketAddress(const Endpoint& endpoint)
{
    sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_port        = htons(endpoint.port);
    address.sin_addr.s_addr = htonl(endpoint.ip);
    return address;
}

// The address this device sends from towards `to`: connecting a UDP
// socket sends nothing, it only picks the route.
std::uint32_t localAddressTowards(const Endpoint& to)
{
    int probe = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (probe < 0)
        return 0;
    auto address = socketAddress(to);
    std::uint32_t local = 0;
    sockaddr_in own{};
    socklen_t length = sizeof own;
    if (::connect(probe, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0
        && ::getsockname(probe, reinterpret_cast<sockaddr*>(&own), &length) == 0)
        local = ntohl(own.sin_addr.s_addr);
    ::close(probe);
    return local;
}

bool pause(std::stop_token stop, std::chrono::milliseconds time)
{
    std::mutex mutex;
    std::condition_variable_any wake;
    std::unique_lock lock(mutex);
    return !wake.wait_for(lock, stop, time, [] { return false; });
}

} // namespace

DataPlane::DataPlane(const KeyPair& nodeKeys, const KeyPair& discoKeys, Announce onAnnounce)
    : node(nodeKeys)
    , disco(discoKeys)
    , announce(std::move(onAnnounce))
{
    socket = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (socket >= 0)
    {
        sockaddr_in any{};
        any.sin_family = AF_INET;
        // A stream's video arrives in bursts, all through this socket.
        int size = 1 << 20;
        ::setsockopt(socket, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
        sockaddr_in bound{};
        socklen_t length = sizeof bound;
        if (::bind(socket, reinterpret_cast<sockaddr*>(&any), sizeof any) == 0
            && ::getsockname(socket, reinterpret_cast<sockaddr*>(&bound), &length) == 0)
        {
            localPort = ntohs(bound.sin_port);
            ::fcntl(socket, F_SETFL, ::fcntl(socket, F_GETFL, 0) | O_NONBLOCK);
            socketThread = std::jthread([this](std::stop_token stop) { readSocket(stop); });
        }
        else
        {
            ::close(socket);
            socket = -1;
        }
    }
    if (socket < 0)
        std::printf("tailscale: no UDP socket, relay only\n");
    thread = std::jthread([this](std::stop_token stop) { run(stop); });
}

DataPlane::~DataPlane()
{
    thread       = {};
    socketThread = {};
    derp.close();
    if (socket >= 0)
        ::close(socket);
}

void DataPlane::update(const NetMap& newMap)
{
    std::scoped_lock lock(mutex);
    map = newMap;
    // Sessions and paths of peers that left, or changed keys, go.
    auto gone = [&](const Key& key) {
        return std::ranges::none_of(map.peers, [&](const auto& peer) { return peer.second.key == key; });
    };
    std::erase_if(sessions, [&](const auto& entry) { return gone(entry.first); });
    std::erase_if(paths, [&](const auto& entry) { return gone(entry.first); });
    std::erase_if(sources, [&](const auto& entry) { return gone(entry.second); });
}

void DataPlane::setNode(const KeyPair& nodeKeys)
{
    {
        std::scoped_lock lock(mutex);
        node = nodeKeys;
        sessions.clear();
        waiting.clear();
        paths.clear();
        sources.clear();
    }
    derp.close(); // the run thread reconnects with the new key
}

void DataPlane::setReceiver(modules::Tunnel::Receiver newReceiver)
{
    std::scoped_lock lock(mutex);
    receiver = std::move(newReceiver);
}

std::uint32_t DataPlane::address() const
{
    if (!relayUp)
        return 0;
    std::scoped_lock lock(mutex);
    for (const auto& own : map.self_addresses)
        if (own.bits == 32)
            return own.address;
    return 0;
}

std::vector<Route> DataPlane::routes() const
{
    std::scoped_lock lock(mutex);
    return map.routes();
}

const Peer* DataPlane::peerByKey(const Key& key) const
{
    for (const auto& [id, peer] : map.peers)
        if (peer.key == key)
            return &peer;
    return nullptr;
}

WireGuard* DataPlane::sessionFor(const Key& key)
{
    auto found = sessions.find(key);
    if (found != sessions.end())
        return found->second.get();
    if (!peerByKey(key))
        return nullptr;
    return sessions.emplace(key, std::make_unique<WireGuard>(node, key)).first->second.get();
}

std::optional<Endpoint> DataPlane::directFor(const Key& peer, Clock::time_point now) const
{
    auto found = paths.find(peer);
    if (found == paths.end() || !found->second.best || now - found->second.confirmed > trustFor)
        return std::nullopt;
    return found->second.best;
}

bool DataPlane::send(Bytes packet)
{
    std::vector<Outgoing> out(1);
    {
        std::scoped_lock lock(mutex);
        auto* peer = map.peerFor(destinationOf(packet));
        if (!peer)
            return false;
        auto& next    = out.front();
        next.peer     = peer->key;
        auto* session = sessionFor(next.peer);
        if (!session)
            return false;
        if (!session->encrypt(packet, next.message))
        {
            auto& queue = waiting[next.peer];
            if (queue.size() >= maxWaiting)
                queue.pop_front();
            queue.emplace_back(packet.begin(), packet.end());
            next.message = session->handshake(Clock::now());
            if (next.message.empty())
                return true; // one already on its way
        }
        next.direct = directFor(next.peer, Clock::now());
    }
    transmit(out);
    return true;
}

void DataPlane::transmit(const std::vector<Outgoing>& out)
{
    for (const auto& next : out)
    {
        if (next.direct && socket >= 0)
        {
            auto address = socketAddress(*next.direct);
            ::sendto(socket, next.message.data(), next.message.size(), 0, reinterpret_cast<sockaddr*>(&address),
                sizeof address);
        }
        else
            derp.send(next.peer, next.message);
    }
}

void DataPlane::onWireGuard(const Key& from, Bytes message, std::vector<Outgoing>& out, std::vector<std::uint8_t>& packet)
{
    WireGuard::Incoming incoming;
    auto* session = sessionFor(from);
    if (!session || !session->receive(message, incoming))
        return;
    auto direct = directFor(from, Clock::now());
    if (!incoming.reply.empty())
        out.push_back({ from, std::move(incoming.reply), direct });
    if (incoming.established)
    {
        auto& queue = waiting[from];
        for (auto& waited : queue)
        {
            std::vector<std::uint8_t> wire;
            if (session->encrypt(waited, wire))
                out.push_back({ from, std::move(wire), direct });
        }
        queue.clear();
    }
    packet = std::move(incoming.packet);
}

void DataPlane::onRelayed(const Key& from, Bytes message)
{
    std::vector<Outgoing> out;
    std::vector<std::uint8_t> packet;
    modules::Tunnel::Receiver deliver;
    {
        std::scoped_lock lock(mutex);
        if (disco::looksLikeDisco(message))
            onDisco(message, std::nullopt, out);
        else
            onWireGuard(from, message, out, packet);
        deliver = receiver;
    }
    transmit(out);
    if (!packet.empty() && deliver)
        deliver(packet);
}

void DataPlane::onDatagram(const Endpoint& from, Bytes datagram)
{
    std::vector<Outgoing> out;
    std::vector<std::uint8_t> packet;
    modules::Tunnel::Receiver deliver;
    {
        std::scoped_lock lock(mutex);
        if (disco::looksLikeStun(datagram))
        {
            if (auto seen = disco::stunResponse(datagram, stunTx))
                stunned = seen;
            return;
        }
        if (disco::looksLikeDisco(datagram))
            onDisco(datagram, from, out);
        else if (auto known = sources.find(sourceKey(from)); known != sources.end())
            onWireGuard(known->second, datagram, out, packet);
        deliver = receiver;
    }
    transmit(out);
    if (!packet.empty() && deliver)
        deliver(packet);
}

void DataPlane::onDisco(Bytes packet, const std::optional<Endpoint>& from, std::vector<Outgoing>& out)
{
    auto sender      = disco::senderOf(packet);
    const Peer* peer = nullptr;
    for (const auto& [id, candidate] : map.peers)
        if (candidate.disco == sender)
            peer = &candidate;
    if (!peer)
        return;
    auto message = disco::open(disco, sender, packet);
    if (!message)
        return;
    auto now   = Clock::now();
    auto& path = paths[peer->key];

    switch (message->type)
    {
        case disco::Type::ping:
        {
            disco::Message pong;
            pong.type   = disco::Type::pong;
            pong.tx     = message->tx;
            pong.source = from.value_or(Endpoint{ derpMagicIp, std::uint16_t(derpRegion) });
            out.push_back({ peer->key, disco::seal(disco, sender, pong, node.pub), from });
            if (from)
            {
                // It reached us there: try that way back.
                sources[sourceKey(*from)] = peer->key;
                if (std::ranges::find(path.learned, *from) == path.learned.end() && path.learned.size() < maxLearned)
                    path.learned.push_back(*from);
                if (!directFor(peer->key, now))
                    path.lastPing = {};
            }
            break;
        }
        case disco::Type::pong:
        {
            auto sent = pings.find(message->tx);
            if (sent == pings.end() || !from || sent->second.to != *from || sent->second.peer != peer->key)
                return;
            auto latency = now - sent->second.sent;
            pings.erase(sent);
            sources[sourceKey(*from)] = peer->key;
            bool fresh = directFor(peer->key, now).has_value();
            // A clearly faster endpoint wins; small differences don't flip it.
            if (!fresh || path.best == *from || latency * 10 < path.latency * 8)
            {
                if (path.best != *from || !fresh)
                    std::printf("tailscale: direct path to %s at %s, %lld ms\n", peer->name.c_str(), text(*from).c_str(),
                        static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(latency).count()));
                path.best      = *from;
                path.latency   = latency;
                path.confirmed = now;
            }
            break;
        }
        case disco::Type::callMeMaybe:
            for (const auto& endpoint : message->endpoints)
                if (std::ranges::find(path.learned, endpoint) == path.learned.end() && path.learned.size() < maxLearned)
                    path.learned.push_back(endpoint);
            path.lastPing = {}; // ping them all now: the peer is pinging us too
            break;
    }
}

void DataPlane::discover(Clock::time_point now, std::vector<Outgoing>& out)
{
    std::erase_if(pings, [&](const auto& entry) { return now - entry.second.sent > pingTimeout; });
    if (socket < 0)
        return;
    auto ping = [&](const Peer& peer, const Endpoint& to) {
        disco::Message message;
        message.type = disco::Type::ping;
        randomBytes(message.tx);
        pings[message.tx] = { peer.key, to, now };
        out.push_back({ peer.key, disco::seal(disco, peer.disco, message, node.pub), to });
    };
    static constexpr Key none{};
    for (auto& [key, session] : sessions)
    {
        // Only peers in use: an idle tailnet stays quiet.
        if (waiting[key].empty() && !session->hasSession(now))
            continue;
        const auto* peer = peerByKey(key);
        if (!peer || peer->disco == none)
            continue;
        auto& path = paths[key];
        if (path.best && !directFor(key, now))
        {
            std::printf("tailscale: direct path to %s lost, through the relay\n", peer->name.c_str());
            path.best.reset();
        }
        auto candidates = peer->endpoints;
        for (const auto& endpoint : path.learned)
            if (std::ranges::find(candidates, endpoint) == candidates.end())
                candidates.push_back(endpoint);

        if (path.best)
        {
            if (now - path.lastHeartbeat >= heartbeat)
            {
                path.lastHeartbeat = now;
                ping(*peer, *path.best);
            }
            if (now - path.lastPing < upgradeEvery)
                continue;
        }
        else if (now - path.lastPing < searchEvery)
            continue;
        path.lastPing = now;
        for (const auto& endpoint : candidates)
            if (endpoint != path.best)
                ping(*peer, endpoint);
        // Behind NATs both sides must send for either to get through: the
        // peer starts pinging us when told where we are.
        if (!path.best && !ownEndpoints.empty() && now - path.lastCallMeMaybe >= callMeEvery)
        {
            path.lastCallMeMaybe = now;
            disco::Message call;
            call.type      = disco::Type::callMeMaybe;
            call.endpoints = ownEndpoints;
            out.push_back({ key, disco::seal(disco, peer->disco, call, node.pub), std::nullopt });
        }
    }
}

void DataPlane::tick(Clock::time_point now)
{
    std::vector<Outgoing> out;
    {
        std::scoped_lock lock(mutex);
        for (auto& [key, session] : sessions)
        {
            auto direct = directFor(key, now);
            if (auto keepalive = session->keepalive(now); !keepalive.empty())
                out.push_back({ key, std::move(keepalive), direct });
            // Renew a session in use before it expires; retry a handshake
            // for packets still waiting.
            bool inUse = !waiting[key].empty() || session->hasSession(now);
            if (inUse)
                if (auto initiation = session->handshake(now); !initiation.empty())
                    out.push_back({ key, std::move(initiation), direct });
        }
        discover(now, out);
    }
    transmit(out);
}

// Where peers can reach us: our own address on the network we are on, and
// the one a STUN server (the home relay's) sees through any NAT.
void DataPlane::probeOwnEndpoints(Clock::time_point now)
{
    if (socket < 0)
        return;
    std::optional<Endpoint> server;
    std::vector<Endpoint> endpoints;
    bool due   = false;
    int home   = 0;
    {
        std::scoped_lock lock(mutex);
        due = now - lastStun >= (stunned ? stunEvery : stunRetry);
        if (auto region = map.derp.find(derpRegion); region != map.derp.end())
            for (const auto& relay : region->second.nodes)
            {
                Endpoint endpoint;
                if (relay.stun_port > 0 && parseEndpoint(relay.ipv4 + ":" + std::to_string(relay.stun_port), endpoint))
                {
                    server = endpoint;
                    break;
                }
            }
        if (!server)
            return;
        if (due)
        {
            lastStun = now;
            randomBytes(stunTx);
        }
    }
    if (due)
    {
        auto request = disco::stunRequest(stunTx);
        auto address = socketAddress(*server);
        ::sendto(socket, request.data(), request.size(), 0, reinterpret_cast<sockaddr*>(&address), sizeof address);
        if (auto local = localAddressTowards(*server))
            endpoints.push_back({ local, localPort });
    }
    bool changed = false;
    {
        std::scoped_lock lock(mutex);
        if (!due)
            endpoints = ownEndpoints; // the local one stays until the next probe
        else if (!ownEndpoints.empty() && endpoints.empty())
            endpoints.push_back(ownEndpoints.front());
        std::erase_if(endpoints, [&](const Endpoint& e) { return stunned && e == *stunned; });
        if (stunned)
            endpoints.push_back(*stunned);
        changed = endpoints != ownEndpoints;
        if (changed)
            ownEndpoints = endpoints;
        home = derpRegion;
    }
    if (changed)
    {
        std::string list;
        for (const auto& endpoint : endpoints)
            list += " " + text(endpoint);
        std::printf("tailscale: reachable at%s\n", list.c_str());
        announce(home, endpoints);
    }
}

// The timers run here, not on the relay's thread: reconnecting to a relay
// blocks for seconds, and pings missed meanwhile would drop a direct path
// that still works.
void DataPlane::readSocket(std::stop_token stop)
{
    std::vector<std::uint8_t> buffer(2048);
    auto lastTick = Clock::now();
    while (!stop.stop_requested())
    {
        if (auto now = Clock::now(); now - lastTick >= 100ms)
        {
            tick(now);
            probeOwnEndpoints(now);
            lastTick = now;
        }
        pollfd wait{ socket, POLLIN, 0 };
        if (::poll(&wait, 1, 50) <= 0)
            continue;
        // Everything that has arrived, before waiting again.
        for (;;)
        {
            sockaddr_in source{};
            socklen_t length = sizeof source;
            auto size = ::recvfrom(socket, buffer.data(), buffer.size(), 0, reinterpret_cast<sockaddr*>(&source), &length);
            if (size <= 0)
                break;
            onDatagram({ ntohl(source.sin_addr.s_addr), ntohs(source.sin_port) },
                Bytes(buffer.data(), static_cast<std::size_t>(size)));
        }
    }
}

int DataPlane::wantedRegion() const
{
    // The home relay of a peer that routes for us: our packets then take
    // one relay, not two.
    for (const auto& [id, peer] : map.peers)
        if (peer.derp_region != 0 && map.derp.contains(peer.derp_region)
            && std::ranges::any_of(peer.allowed, [&](const Route& route) {
                   return std::ranges::none_of(peer.addresses, [&](const Route& own) { return own.address == route.address; });
               }))
            return peer.derp_region;
    return map.derp.empty() ? 0 : map.derp.begin()->first;
}

void DataPlane::run(std::stop_token stop)
{
    auto onPacket = [this](const Key& from, Bytes message) { onRelayed(from, message); };
    auto lastTick = Clock::now();
    while (!stop.stop_requested())
    {
        if (!derp.isOpen())
        {
            relayUp = false;
            DerpRegion region;
            KeyPair key;
            {
                std::scoped_lock lock(mutex);
                key = node;
                int wanted = wantedRegion();
                if (wanted != 0)
                    region = map.derp.at(wanted);
            }
            if (region.id == 0)
            {
                pause(stop, 500ms);
                continue;
            }
            std::string error;
            if (!derp.connect(region, key, error))
            {
                std::printf("tailscale: relay %s: %s\n", region.code.c_str(), error.c_str());
                pause(stop, 3s);
                continue;
            }
            std::printf("tailscale: relay %s connected\n", region.code.c_str());
            relayUp = true;
            if (region.id != derpRegion)
            {
                std::vector<Endpoint> endpoints;
                {
                    std::scoped_lock lock(mutex);
                    derpRegion = region.id;
                    endpoints  = ownEndpoints;
                }
                announce(region.id, endpoints);
            }
        }
        derp.receive(50, onPacket);
        // Without a socket of our own the timers run here.
        if (auto now = Clock::now(); socket < 0 && now - lastTick >= 100ms)
        {
            tick(now);
            lastTick = now;
        }
    }
}

} // namespace chiharu::tailscale
