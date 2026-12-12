#include "dataplane.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstring>

namespace chiharu::tailscale {

namespace {

// Disco messages ("TS💬" + sender's disco key + sealed box) share the relay
// with WireGuard; not handled yet.
constexpr std::string_view discoMagic = "TS\xf0\x9f\x92\xac";
constexpr std::size_t maxWaiting      = 32;

std::uint32_t destinationOf(Bytes packet)
{
    if (packet.size() < 20 || (packet[0] >> 4) != 4)
        return 0;
    return std::uint32_t(packet[16]) << 24 | std::uint32_t(packet[17]) << 16 | std::uint32_t(packet[18]) << 8 | packet[19];
}

bool pause(std::stop_token stop, std::chrono::milliseconds time)
{
    std::mutex mutex;
    std::condition_variable_any wake;
    std::unique_lock lock(mutex);
    return !wake.wait_for(lock, stop, time, [] { return false; });
}

} // namespace

DataPlane::DataPlane(const KeyPair& nodeKeys, std::function<void(int)> onHome)
    : node(nodeKeys)
    , homeChanged(std::move(onHome))
{
    thread = std::jthread([this](std::stop_token stop) { run(stop); });
}

DataPlane::~DataPlane()
{
    thread = {};
    derp.close();
}

void DataPlane::update(const NetMap& newMap)
{
    std::scoped_lock lock(mutex);
    map = newMap;
    // Sessions with peers that left, or changed keys, go.
    std::erase_if(sessions, [&](const auto& entry) {
        return std::ranges::none_of(map.peers, [&](const auto& peer) { return peer.second.key == entry.first; });
    });
}

void DataPlane::setNode(const KeyPair& nodeKeys)
{
    {
        std::scoped_lock lock(mutex);
        node = nodeKeys;
        sessions.clear();
        waiting.clear();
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

WireGuard* DataPlane::sessionFor(const Key& key)
{
    auto found = sessions.find(key);
    if (found != sessions.end())
        return found->second.get();
    if (std::ranges::none_of(map.peers, [&](const auto& peer) { return peer.second.key == key; }))
        return nullptr;
    return sessions.emplace(key, std::make_unique<WireGuard>(node, key)).first->second.get();
}

bool DataPlane::send(Bytes packet)
{
    std::vector<std::uint8_t> wire;
    Key to;
    {
        std::scoped_lock lock(mutex);
        auto* peer = map.peerFor(destinationOf(packet));
        if (!peer)
            return false;
        to            = peer->key;
        auto* session = sessionFor(to);
        if (!session)
            return false;
        if (!session->encrypt(packet, wire))
        {
            auto& queue = waiting[to];
            if (queue.size() >= maxWaiting)
                queue.pop_front();
            queue.emplace_back(packet.begin(), packet.end());
            wire = session->handshake(Clock::now());
            if (wire.empty())
                return true; // one already on its way
        }
    }
    return derp.send(to, wire);
}

void DataPlane::onRelayed(const Key& from, Bytes message)
{
    if (message.size() >= discoMagic.size()
        && std::memcmp(message.data(), discoMagic.data(), discoMagic.size()) == 0)
        return;
    WireGuard::Incoming incoming;
    std::vector<std::vector<std::uint8_t>> flushed;
    modules::Tunnel::Receiver deliver;
    {
        std::scoped_lock lock(mutex);
        auto* session = sessionFor(from);
        if (!session || !session->receive(message, incoming))
            return;
        if (incoming.established)
        {
            auto& queue = waiting[from];
            for (auto& packet : queue)
            {
                std::vector<std::uint8_t> wire;
                if (session->encrypt(packet, wire))
                    flushed.push_back(std::move(wire));
            }
            queue.clear();
        }
        deliver = receiver;
    }
    if (!incoming.reply.empty())
        derp.send(from, incoming.reply);
    for (const auto& wire : flushed)
        derp.send(from, wire);
    if (!incoming.packet.empty() && deliver)
        deliver(incoming.packet);
}

void DataPlane::tick(Clock::time_point now)
{
    std::vector<std::pair<Key, std::vector<std::uint8_t>>> out;
    {
        std::scoped_lock lock(mutex);
        for (auto& [key, session] : sessions)
        {
            if (auto keepalive = session->keepalive(now); !keepalive.empty())
                out.emplace_back(key, std::move(keepalive));
            // Renew a session in use before it expires; retry a handshake
            // for packets still waiting.
            bool inUse = !waiting[key].empty() || session->hasSession(now);
            if (inUse)
                if (auto initiation = session->handshake(now); !initiation.empty())
                    out.emplace_back(key, std::move(initiation));
        }
    }
    for (const auto& [key, message] : out)
        derp.send(key, message);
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
                pause(stop, std::chrono::milliseconds(500));
                continue;
            }
            std::string error;
            if (!derp.connect(region, key, error))
            {
                std::printf("tailscale: relay %s: %s\n", region.code.c_str(), error.c_str());
                pause(stop, std::chrono::seconds(3));
                continue;
            }
            std::printf("tailscale: relay %s connected\n", region.code.c_str());
            relayUp = true;
            if (region.id != derpRegion)
            {
                derpRegion = region.id;
                homeChanged(region.id);
            }
        }
        derp.receive(50, onPacket);
        if (auto now = Clock::now(); now - lastTick >= std::chrono::milliseconds(100))
        {
            tick(now);
            lastTick = now;
        }
    }
}

} // namespace chiharu::tailscale
