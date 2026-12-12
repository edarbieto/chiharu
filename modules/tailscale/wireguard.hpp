#pragma once

#include "crypto.hpp"

#include <bitset>
#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

// WireGuard with one peer: the Noise IKpsk2 handshake (either side may
// start it) and the transport that carries IP packets. Tailscale's data
// plane is plain WireGuard keyed with the node keys; how the messages
// travel (DERP, direct UDP) is the caller's business.
namespace chiharu::tailscale {

using Clock = std::chrono::steady_clock;

class WireGuard
{
public:
    WireGuard(const KeyPair& local, const Key& remote);

    static std::optional<std::uint32_t> receiverIndex(Bytes message);

    // What came in, and anything to send back.
    struct Incoming
    {
        std::vector<std::uint8_t> packet;  // a decrypted IP packet (empty for a keepalive)
        std::vector<std::uint8_t> reply;   // a handshake response to send
        bool established = false;          // a session just became usable
    };
    // A message from the peer, any type. False when it isn't valid.
    bool receive(Bytes message, Incoming& incoming);

    // An IP packet for the peer. False while there is no session: the
    // caller sends handshake() and retries after it completes.
    bool encrypt(Bytes packet, std::vector<std::uint8_t>& out);

    // A handshake initiation when one is due (no session, or one about to
    // expire, and none sent in the last few seconds); empty otherwise.
    std::vector<std::uint8_t> handshake(Clock::time_point now);
    // An empty transport message when the peer would otherwise think us
    // gone: data received, nothing sent for a while.
    std::vector<std::uint8_t> keepalive(Clock::time_point now);

    bool hasSession(Clock::time_point now) const;
    const Key& remoteKey() const { return remote; }

private:
    struct Keys
    {
        Key send{}, receive{};
        std::uint32_t localIndex = 0, remoteIndex = 0;
        std::uint64_t sendCounter = 0;
        std::uint64_t highest     = 0; // highest counter received
        std::bitset<2048> seen;        // received counters below highest
        bool anyReceived = false;
        Clock::time_point created;
        bool initiator = false;
        bool accept(std::uint64_t counter);
    };

    bool consumeInitiation(Bytes message, Incoming& incoming);
    bool consumeResponse(Bytes message, Incoming& incoming);
    bool decrypt(Keys& keys, Bytes message, Incoming& incoming);
    void addMacs(std::vector<std::uint8_t>& message) const;

    KeyPair local;
    Key remote;
    Key precomputedStatic{}; // DH(local, remote), the same every handshake
    Key mac1Key{};           // for messages we send
    Key ownMac1Key{};        // for checking messages we receive

    // An initiation in flight.
    struct Pending
    {
        std::uint32_t index = 0;
        KeyPair ephemeral;
        Key h{}, ck{};
        Clock::time_point sent;
    };
    std::optional<Pending> pending;
    std::array<std::uint8_t, 12> lastTimestamp{}; // newest initiation from the peer

    std::optional<Keys> current, previous;
    Clock::time_point lastSent, lastReceived;
};

} // namespace chiharu::tailscale
