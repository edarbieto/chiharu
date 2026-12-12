#pragma once

#include "crypto.hpp"
#include "link.hpp"
#include "netmap.hpp"

#include <functional>
#include <mutex>
#include <string>
#include <vector>

// A DERP relay: Tailscale's servers that pass packets between nodes by
// their keys, over TLS. It works behind any NAT; the path of last resort
// and the first one a connection uses.
namespace chiharu::tailscale {

class Derp
{
public:
    bool connect(const DerpRegion& region, const KeyPair& node, std::string& error);
    void close();
    bool isOpen();

    // Any thread.
    bool send(const Key& to, Bytes packet);

    // Waits up to timeoutMs for frames and hands each packet to onPacket.
    // Reading thread only. False when the connection is gone.
    using OnPacket = std::function<void(const Key& from, Bytes packet)>;
    bool receive(int timeoutMs, const OnPacket& onPacket);

private:
    bool readFrame(std::uint8_t& type, std::vector<std::uint8_t>& payload, int timeoutMs);
    bool writeFrame(std::uint8_t type, Bytes payload);

    std::mutex mutex; // the link is shared by the reader and senders
    Link link;
    std::vector<std::uint8_t> buffer; // received, not yet whole frames
};

} // namespace chiharu::tailscale
