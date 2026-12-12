#include "disco.hpp"

#include <cstring>
#include <string_view>

namespace chiharu::tailscale::disco {

namespace {

constexpr std::string_view magic = "TS\xf0\x9f\x92\xac";
constexpr std::size_t nonceLength = 24;
constexpr std::size_t headerLength = magic.size() + 32 + nonceLength;
constexpr std::size_t tagLength = 16;
constexpr std::size_t endpointLength = 18; // an IPv6 (or v4-mapped) address and a port

void putEndpoint(std::uint8_t* out, const Endpoint& endpoint)
{
    std::memset(out, 0, 10);
    out[10] = out[11] = 0xff;
    out[12] = std::uint8_t(endpoint.ip >> 24);
    out[13] = std::uint8_t(endpoint.ip >> 16);
    out[14] = std::uint8_t(endpoint.ip >> 8);
    out[15] = std::uint8_t(endpoint.ip);
    out[16] = std::uint8_t(endpoint.port >> 8);
    out[17] = std::uint8_t(endpoint.port);
}

// IPv4 only: the tunnel and the paths it takes are IPv4.
std::optional<Endpoint> getEndpoint(const std::uint8_t* in)
{
    static constexpr std::uint8_t mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
    if (std::memcmp(in, mapped, sizeof mapped) != 0)
        return std::nullopt;
    Endpoint endpoint;
    endpoint.ip   = std::uint32_t(in[12]) << 24 | std::uint32_t(in[13]) << 16 | std::uint32_t(in[14]) << 8 | in[15];
    endpoint.port = std::uint16_t(in[16] << 8 | in[17]);
    return endpoint;
}

std::uint32_t crc32(Bytes data)
{
    std::uint32_t crc = 0xffffffff;
    for (auto byte : data)
    {
        crc ^= byte;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320 & (0 - (crc & 1)));
    }
    return ~crc;
}

constexpr std::uint8_t cookie[4] = { 0x21, 0x12, 0xa4, 0x42 };

} // namespace

bool looksLikeDisco(Bytes packet)
{
    return packet.size() >= headerLength + tagLength && std::memcmp(packet.data(), magic.data(), magic.size()) == 0;
}

Key senderOf(Bytes packet)
{
    Key key;
    std::memcpy(key.data(), packet.data() + magic.size(), key.size());
    return key;
}

std::vector<std::uint8_t> seal(const KeyPair& own, const Key& peer, const Message& message, const Key& nodeKey)
{
    std::vector<std::uint8_t> plain{ std::uint8_t(message.type), 0 };
    plain.insert(plain.end(), message.tx.begin(), message.tx.end());
    switch (message.type)
    {
        case Type::ping:
            // With the node key, the peer can tell who pings before it has
            // our disco key from the server.
            plain.insert(plain.end(), nodeKey.begin(), nodeKey.end());
            break;
        case Type::pong:
            plain.resize(plain.size() + endpointLength);
            putEndpoint(plain.data() + plain.size() - endpointLength, message.source);
            break;
        case Type::callMeMaybe:
            plain.resize(2); // no transaction id
            for (const auto& endpoint : message.endpoints)
            {
                plain.resize(plain.size() + endpointLength);
                putEndpoint(plain.data() + plain.size() - endpointLength, endpoint);
            }
            break;
    }

    std::array<std::uint8_t, nonceLength> nonce;
    randomBytes(nonce);
    std::vector<std::uint8_t> packet(headerLength + tagLength + plain.size());
    std::memcpy(packet.data(), magic.data(), magic.size());
    std::memcpy(packet.data() + magic.size(), own.pub.data(), 32);
    std::memcpy(packet.data() + magic.size() + 32, nonce.data(), nonce.size());
    boxSeal(own.priv, peer, nonce, plain, packet.data() + headerLength);
    return packet;
}

std::optional<Message> open(const KeyPair& own, const Key& peer, Bytes packet)
{
    if (!looksLikeDisco(packet))
        return std::nullopt;
    std::array<std::uint8_t, nonceLength> nonce;
    std::memcpy(nonce.data(), packet.data() + magic.size() + 32, nonce.size());
    auto box = packet.subspan(headerLength);
    std::vector<std::uint8_t> plain(box.size() - tagLength);
    if (!boxOpen(own.priv, peer, nonce, box, plain.data()) || plain.size() < 2)
        return std::nullopt;

    Message message;
    Bytes body = Bytes(plain).subspan(2);
    switch (plain[0])
    {
        case std::uint8_t(Type::ping):
            if (body.size() < message.tx.size())
                return std::nullopt;
            message.type = Type::ping;
            std::memcpy(message.tx.data(), body.data(), message.tx.size());
            return message;
        case std::uint8_t(Type::pong):
        {
            if (body.size() < message.tx.size() + endpointLength)
                return std::nullopt;
            message.type = Type::pong;
            std::memcpy(message.tx.data(), body.data(), message.tx.size());
            if (auto source = getEndpoint(body.data() + message.tx.size()))
                message.source = *source;
            return message;
        }
        case std::uint8_t(Type::callMeMaybe):
            message.type = Type::callMeMaybe;
            if (plain[1] != 0 || body.size() % endpointLength != 0)
                return message;
            for (std::size_t at = 0; at < body.size(); at += endpointLength)
                if (auto endpoint = getEndpoint(body.data() + at))
                    message.endpoints.push_back(*endpoint);
            return message;
        default:
            return std::nullopt; // relay endpoints and newer: not used here
    }
}

// Tailscale's STUN servers only answer requests that carry this SOFTWARE
// attribute and a FINGERPRINT.
std::vector<std::uint8_t> stunRequest(const TxId& tx)
{
    constexpr std::string_view software = "tailnode";
    std::vector<std::uint8_t> request{ 0x00, 0x01, 0x00, std::uint8_t(4 + software.size() + 8) };
    request.insert(request.end(), std::begin(cookie), std::end(cookie));
    request.insert(request.end(), tx.begin(), tx.end());
    request.insert(request.end(), { 0x80, 0x22, 0x00, std::uint8_t(software.size()) });
    request.insert(request.end(), software.begin(), software.end());
    auto fingerprint = crc32(request) ^ 0x5354554e;
    request.insert(request.end(), { 0x80, 0x28, 0x00, 0x04, std::uint8_t(fingerprint >> 24),
                                      std::uint8_t(fingerprint >> 16), std::uint8_t(fingerprint >> 8),
                                      std::uint8_t(fingerprint) });
    return request;
}

bool looksLikeStun(Bytes packet)
{
    return packet.size() >= 20 && (packet[0] & 0xc0) == 0 && std::memcmp(packet.data() + 4, cookie, 4) == 0;
}

std::optional<Endpoint> stunResponse(Bytes packet, const TxId& tx)
{
    // A binding success response to our request.
    if (!looksLikeStun(packet) || packet[0] != 0x01 || packet[1] != 0x01
        || std::memcmp(packet.data() + 8, tx.data(), tx.size()) != 0)
        return std::nullopt;
    std::size_t length = std::size_t(packet[2]) << 8 | packet[3];
    if (20 + length > packet.size())
        return std::nullopt;
    std::optional<Endpoint> plain;
    for (std::size_t at = 20; at + 4 <= 20 + length;)
    {
        std::size_t type = std::size_t(packet[at]) << 8 | packet[at + 1];
        std::size_t size = std::size_t(packet[at + 2]) << 8 | packet[at + 3];
        const auto* value = packet.data() + at + 4;
        if (at + 4 + size > 20 + length)
            break;
        // (XOR-)MAPPED-ADDRESS, IPv4 family.
        if ((type == 0x0020 || type == 0x8020 || type == 0x0001) && size >= 8 && value[1] == 0x01)
        {
            Endpoint endpoint;
            endpoint.port = std::uint16_t(value[2] << 8 | value[3]);
            endpoint.ip   = std::uint32_t(value[4]) << 24 | std::uint32_t(value[5]) << 16 | std::uint32_t(value[6]) << 8 | value[7];
            if (type == 0x0001)
                plain = endpoint;
            else
            {
                endpoint.port ^= 0x2112;
                endpoint.ip ^= 0x2112a442;
                return endpoint;
            }
        }
        at += 4 + ((size + 3) & ~std::size_t(3));
    }
    return plain;
}

} // namespace chiharu::tailscale::disco
