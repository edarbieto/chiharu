#include "derp.hpp"

#include <poll.h>

#include <chrono>
#include <cstring>

namespace chiharu::tailscale {

namespace {

constexpr std::uint8_t frameServerKey    = 0x01;
constexpr std::uint8_t frameClientInfo   = 0x02;
constexpr std::uint8_t frameServerInfo   = 0x03;
constexpr std::uint8_t frameSendPacket   = 0x04;
constexpr std::uint8_t frameRecvPacket   = 0x05;
constexpr std::uint8_t frameNotePreferred = 0x07;
constexpr std::uint8_t framePing         = 0x12;
constexpr std::uint8_t framePong         = 0x13;
constexpr std::uint8_t frameRestarting   = 0x15;
constexpr std::string_view magic         = "DERP\xf0\x9f\x94\x91";
constexpr std::size_t maxFrame           = 64 * 1024 + 64;

} // namespace

bool Derp::connect(const DerpRegion& region, const KeyPair& node, std::string& error)
{
    std::scoped_lock lock(mutex);
    link.close();
    buffer.clear();
    for (const auto& server : region.nodes)
    {
        if (server.stun_only)
            continue;
        if (!link.open("https://" + server.host + ":" + std::to_string(server.port), error))
            continue;
        std::string request = "GET /derp HTTP/1.1\r\nHost: " + server.host
                              + "\r\nUpgrade: DERP\r\nConnection: Upgrade\r\nUser-Agent: chiharu\r\n\r\n";
        if (!link.sendAll(request))
            continue;
        std::string reply;
        std::uint8_t chunk[2048];
        std::size_t end = std::string::npos;
        for (int waited = 0; end == std::string::npos && waited < 10000; waited += 250)
        {
            auto got = link.receive(chunk, 250);
            if (got < 0)
                break;
            reply.append(reinterpret_cast<char*>(chunk), static_cast<std::size_t>(got));
            end = reply.find("\r\n\r\n");
        }
        if (end == std::string::npos || !reply.starts_with("HTTP/1.1 101"))
        {
            error = "no DERP upgrade from " + server.host + ": " + reply.substr(0, reply.find("\r\n"));
            link.close();
            continue;
        }
        buffer.assign(reply.begin() + static_cast<long>(end) + 4, reply.end());

        // The server's key, then our key and a sealed hello.
        std::uint8_t type = 0;
        std::vector<std::uint8_t> payload;
        Key serverKey;
        if (!readFrame(type, payload, 10000) || type != frameServerKey || payload.size() < 40
            || std::memcmp(payload.data(), magic.data(), magic.size()) != 0)
        {
            error = "bad DERP server key from " + server.host;
            link.close();
            continue;
        }
        std::memcpy(serverKey.data(), payload.data() + 8, 32);
        static constexpr std::string_view hello = R"({"version":2,"CanAckPings":true})";
        std::array<std::uint8_t, 24> nonce;
        randomBytes(nonce);
        std::vector<std::uint8_t> info(32 + 24 + hello.size() + 16);
        std::memcpy(info.data(), node.pub.data(), 32);
        std::memcpy(info.data() + 32, nonce.data(), 24);
        boxSeal(node.priv, serverKey, nonce, { reinterpret_cast<const std::uint8_t*>(hello.data()), hello.size() },
            info.data() + 56);
        if (!writeFrame(frameClientInfo, info) || !readFrame(type, payload, 10000) || type != frameServerInfo)
        {
            error = "DERP hello refused by " + server.host;
            link.close();
            continue;
        }
        // This relay is our home: peers reach us here.
        std::uint8_t preferred = 1;
        writeFrame(frameNotePreferred, { &preferred, 1 });
        return true;
    }
    if (error.empty())
        error = "no DERP server in region " + region.code;
    return false;
}

void Derp::close()
{
    std::scoped_lock lock(mutex);
    link.close();
}

bool Derp::isOpen()
{
    std::scoped_lock lock(mutex);
    return link.isOpen();
}

bool Derp::writeFrame(std::uint8_t type, Bytes payload)
{
    std::vector<std::uint8_t> frame(5 + payload.size());
    frame[0] = type;
    auto size = static_cast<std::uint32_t>(payload.size());
    for (int i = 0; i < 4; ++i)
        frame[1 + i] = static_cast<std::uint8_t>(size >> (24 - 8 * i));
    if (!payload.empty())
        std::memcpy(frame.data() + 5, payload.data(), payload.size());
    return link.sendAll(frame);
}

// Under the lock, during the handshake only.
bool Derp::readFrame(std::uint8_t& type, std::vector<std::uint8_t>& payload, int timeoutMs)
{
    std::uint8_t chunk[4096];
    for (int waited = 0;; waited += 100)
    {
        if (buffer.size() >= 5)
        {
            std::size_t size = std::size_t(buffer[1]) << 24 | std::size_t(buffer[2]) << 16 | std::size_t(buffer[3]) << 8 | buffer[4];
            if (size > maxFrame)
                return false;
            if (buffer.size() >= 5 + size)
            {
                type = buffer[0];
                payload.assign(buffer.begin() + 5, buffer.begin() + 5 + static_cast<long>(size));
                buffer.erase(buffer.begin(), buffer.begin() + 5 + static_cast<long>(size));
                return true;
            }
        }
        if (waited >= timeoutMs)
            return false;
        auto got = link.receive(chunk, 100);
        if (got < 0)
            return false;
        buffer.insert(buffer.end(), chunk, chunk + got);
    }
}

bool Derp::send(const Key& to, Bytes packet)
{
    std::vector<std::uint8_t> payload(32 + packet.size());
    std::memcpy(payload.data(), to.data(), 32);
    std::memcpy(payload.data() + 32, packet.data(), packet.size());
    std::scoped_lock lock(mutex);
    return link.isOpen() && writeFrame(frameSendPacket, payload);
}

bool Derp::receive(int timeoutMs, const OnPacket& onPacket)
{
    int fd = -1;
    {
        std::scoped_lock lock(mutex);
        if (!link.isOpen())
            return false;
        fd = link.descriptor();
    }
    // Wait without the lock, so senders aren't held up; TLS may already
    // hold decrypted bytes, so a read is tried either way.
    pollfd entry{ fd, POLLIN, 0 };
    poll(&entry, 1, timeoutMs);

    std::vector<std::pair<std::uint8_t, std::vector<std::uint8_t>>> frames;
    {
        std::scoped_lock lock(mutex);
        std::uint8_t chunk[16384];
        for (;;)
        {
            auto got = link.receiveNow(chunk);
            if (got < 0)
            {
                link.close();
                return false;
            }
            if (got == 0)
                break;
            buffer.insert(buffer.end(), chunk, chunk + got);
        }
        std::size_t offset = 0;
        while (buffer.size() - offset >= 5)
        {
            std::size_t size = std::size_t(buffer[offset + 1]) << 24 | std::size_t(buffer[offset + 2]) << 16
                               | std::size_t(buffer[offset + 3]) << 8 | buffer[offset + 4];
            if (size > maxFrame)
            {
                link.close();
                return false;
            }
            if (buffer.size() - offset < 5 + size)
                break;
            frames.emplace_back(buffer[offset], std::vector<std::uint8_t>(buffer.begin() + static_cast<long>(offset) + 5,
                                                    buffer.begin() + static_cast<long>(offset + 5 + size)));
            offset += 5 + size;
        }
        buffer.erase(buffer.begin(), buffer.begin() + static_cast<long>(offset));

        for (const auto& [type, payload] : frames)
        {
            if (type == framePing && payload.size() == 8)
                writeFrame(framePong, payload);
            else if (type == frameRestarting)
            {
                link.close();
                return false;
            }
        }
    }
    for (const auto& [type, payload] : frames)
        if (type == frameRecvPacket && payload.size() > 32)
        {
            Key from;
            std::memcpy(from.data(), payload.data(), 32);
            onPacket(from, { payload.data() + 32, payload.size() - 32 });
        }
    return true;
}

} // namespace chiharu::tailscale
