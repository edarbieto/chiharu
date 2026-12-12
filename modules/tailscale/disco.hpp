#pragma once

#include "crypto.hpp"
#include "netmap.hpp"

#include <array>
#include <optional>
#include <vector>

// The wire formats for finding a direct path to a peer: Tailscale's disco
// messages (ping, pong, call-me-maybe, sealed with the disco keys) and the
// STUN binding request that tells this device its address as the internet
// sees it.
namespace chiharu::tailscale::disco {

using TxId = std::array<std::uint8_t, 12>;

enum class Type : std::uint8_t
{
    ping        = 1,
    pong        = 2,
    callMeMaybe = 3,
};

struct Message
{
    Type type = Type::ping;
    TxId tx{};
    Endpoint source;                 // pong: where the pinged side saw the ping from
    std::vector<Endpoint> endpoints; // call-me-maybe: where to ping the sender
};

bool looksLikeDisco(Bytes packet);
// The sender's disco key of a packet looksLikeDisco() accepted.
Key senderOf(Bytes packet);

// A message sealed from `own` to `peer`, ready to send.
std::vector<std::uint8_t> seal(const KeyPair& own, const Key& peer, const Message& message, const Key& nodeKey);
// The message in a packet from `peer`; nothing when it isn't valid or known.
std::optional<Message> open(const KeyPair& own, const Key& peer, Bytes packet);

std::vector<std::uint8_t> stunRequest(const TxId& tx);
bool looksLikeStun(Bytes packet);
// The mapped address of a binding response to `tx`.
std::optional<Endpoint> stunResponse(Bytes packet, const TxId& tx);

} // namespace chiharu::tailscale::disco
