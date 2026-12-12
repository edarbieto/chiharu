#include "wireguard.hpp"

#include <cstring>
#include <ctime>

namespace chiharu::tailscale {

namespace {

constexpr std::string_view construction = "Noise_IKpsk2_25519_ChaChaPoly_BLAKE2s";
constexpr std::string_view identifier   = "WireGuard v1 zx2c4 Jason@zx2c4.com";

constexpr std::uint8_t typeInitiation = 1;
constexpr std::uint8_t typeResponse   = 2;
constexpr std::uint8_t typeTransport  = 4;
constexpr std::size_t initiationSize  = 148;
constexpr std::size_t responseSize    = 92;
constexpr std::size_t transportHeader = 16;

// The protocol's timers (whitepaper, section 6).
constexpr auto rekeyAfter     = std::chrono::seconds(120);
constexpr auto rejectAfter    = std::chrono::seconds(180);
constexpr auto rekeyTimeout   = std::chrono::seconds(5);
constexpr auto keepaliveAfter = std::chrono::seconds(10);

Key hash(Bytes a, Bytes b = {})
{
    return Blake2s().update(a).update(b).final256();
}

Key hashText(std::string_view a, Bytes b = {})
{
    return Blake2s().update(a).update(b).final256();
}

std::uint32_t read32(const std::uint8_t* p)
{
    return std::uint32_t(p[0]) | std::uint32_t(p[1]) << 8 | std::uint32_t(p[2]) << 16 | std::uint32_t(p[3]) << 24;
}

void write32(std::uint8_t* p, std::uint32_t value)
{
    for (int i = 0; i < 4; ++i)
        p[i] = static_cast<std::uint8_t>(value >> (8 * i));
}

std::array<std::uint8_t, 12> counterNonce(std::uint64_t counter)
{
    std::array<std::uint8_t, 12> nonce{};
    for (int i = 0; i < 8; ++i)
        nonce[4 + i] = static_cast<std::uint8_t>(counter >> (8 * i));
    return nonce;
}

// TAI64N: big-endian seconds since 1970 + 2^62, then nanoseconds. The
// peer refuses an initiation no newer than the last one it took.
std::array<std::uint8_t, 12> timestamp()
{
    timespec now{};
    clock_gettime(CLOCK_REALTIME, &now);
    std::uint64_t seconds = 0x400000000000000aull + static_cast<std::uint64_t>(now.tv_sec);
    auto nanos            = static_cast<std::uint32_t>(now.tv_nsec);
    std::array<std::uint8_t, 12> out{};
    for (int i = 0; i < 8; ++i)
        out[i] = static_cast<std::uint8_t>(seconds >> (56 - 8 * i));
    for (int i = 0; i < 4; ++i)
        out[8 + i] = static_cast<std::uint8_t>(nanos >> (24 - 8 * i));
    return out;
}

std::uint32_t randomIndex()
{
    std::uint32_t index = 0;
    randomBytes({ reinterpret_cast<std::uint8_t*>(&index), sizeof index });
    return index;
}

void mixDh(Key& ck, const Key& priv, const Key& pub, Key* cipherKey, bool& ok)
{
    Key shared;
    ok = ok && x25519(priv, pub, shared);
    if (cipherKey)
        hkdf(ck, shared, ck, cipherKey);
    else
        hkdf(ck, shared, ck);
}

} // namespace

bool WireGuard::Keys::accept(std::uint64_t counter)
{
    if (!anyReceived || counter > highest)
    {
        auto shift = anyReceived ? counter - highest : 0;
        seen       = shift >= seen.size() ? std::bitset<2048>() : seen << shift;
        seen.set(0);
        highest     = counter;
        anyReceived = true;
        return true;
    }
    auto back = highest - counter;
    if (back >= seen.size() || seen.test(back))
        return false;
    seen.set(back);
    return true;
}

WireGuard::WireGuard(const KeyPair& localKeys, const Key& remoteKey)
    : local(localKeys)
    , remote(remoteKey)
{
    Key shared;
    x25519(local.priv, remote, shared);
    precomputedStatic = shared;
    mac1Key           = hashText("mac1----", remote);
    ownMac1Key        = hashText("mac1----", local.pub);
}

std::optional<std::uint32_t> WireGuard::receiverIndex(Bytes message)
{
    if (message.size() >= transportHeader && message[0] == typeTransport)
        return read32(&message[4]);
    if (message.size() == responseSize && message[0] == typeResponse)
        return read32(&message[8]);
    return std::nullopt;
}

void WireGuard::addMacs(std::vector<std::uint8_t>& message) const
{
    // mac1 over everything before it; mac2 stays zero (no cookie).
    auto macAt = message.size() - 32;
    Blake2s(16, mac1Key).update({ message.data(), macAt }).final({ message.data() + macAt, 16 });
}

std::vector<std::uint8_t> WireGuard::handshake(Clock::time_point now)
{
    if (pending && now - pending->sent < rekeyTimeout)
        return {};
    if (current && now - current->created < rekeyAfter)
        return {};

    Pending next;
    next.index     = randomIndex();
    next.ephemeral = KeyPair::generate();
    next.sent      = now;
    next.ck        = hashText(construction);
    next.h         = hash(hash(next.ck, { reinterpret_cast<const std::uint8_t*>(identifier.data()), identifier.size() }), remote);

    std::vector<std::uint8_t> message(initiationSize, 0);
    message[0] = typeInitiation;
    write32(&message[4], next.index);
    std::memcpy(&message[8], next.ephemeral.pub.data(), 32);
    hkdf(next.ck, next.ephemeral.pub, next.ck);
    next.h = hash(next.h, next.ephemeral.pub);

    bool ok = true;
    Key key;
    mixDh(next.ck, next.ephemeral.priv, remote, &key, ok);
    seal(key, {}, local.pub, next.h, &message[40]);
    next.h = hash(next.h, { &message[40], 48 });

    hkdf(next.ck, precomputedStatic, next.ck, &key);
    auto stamp = timestamp();
    seal(key, {}, stamp, next.h, &message[88]);
    next.h = hash(next.h, { &message[88], 28 });
    if (!ok)
        return {};

    addMacs(message);
    pending  = next;
    lastSent = now;
    return message;
}

bool WireGuard::consumeResponse(Bytes message, Incoming& incoming)
{
    if (!pending || read32(&message[8]) != pending->index)
        return false;
    Pending state = *pending;
    Key theirEphemeral;
    std::memcpy(theirEphemeral.data(), &message[12], 32);
    hkdf(state.ck, theirEphemeral, state.ck);
    state.h = hash(state.h, theirEphemeral);
    bool ok = true;
    mixDh(state.ck, state.ephemeral.priv, theirEphemeral, nullptr, ok);
    mixDh(state.ck, local.priv, theirEphemeral, nullptr, ok);
    // psk2 with the all-zero preshared key Tailscale uses.
    Key psk{}, tau, key;
    hkdf(state.ck, psk, state.ck, &tau, &key);
    state.h = hash(state.h, tau);
    if (!ok || !open(key, {}, { &message[44], 16 }, state.h, nullptr))
        return false;

    Keys keys;
    hkdf(state.ck, {}, keys.send, &keys.receive);
    keys.localIndex  = state.index;
    keys.remoteIndex = read32(&message[4]);
    keys.created     = Clock::now();
    keys.initiator   = true;
    previous         = std::move(current);
    current          = keys;
    pending.reset();
    incoming.established = true;
    return true;
}

bool WireGuard::consumeInitiation(Bytes message, Incoming& incoming)
{
    Key ck = hashText(construction);
    Key h  = hash(hash(ck, { reinterpret_cast<const std::uint8_t*>(identifier.data()), identifier.size() }), local.pub);
    Key theirEphemeral;
    std::memcpy(theirEphemeral.data(), &message[8], 32);
    hkdf(ck, theirEphemeral, ck);
    h = hash(h, theirEphemeral);
    bool ok = true;
    Key key;
    mixDh(ck, local.priv, theirEphemeral, &key, ok);
    Key theirStatic;
    if (!ok || !open(key, {}, { &message[40], 48 }, h, theirStatic.data()) || theirStatic != remote)
        return false;
    h = hash(h, { &message[40], 48 });
    hkdf(ck, precomputedStatic, ck, &key);
    std::array<std::uint8_t, 12> stamp;
    if (!open(key, {}, { &message[88], 28 }, h, stamp.data()))
        return false;
    // Replayed or old initiations are dropped.
    if (std::memcmp(stamp.data(), lastTimestamp.data(), stamp.size()) <= 0)
        return false;
    lastTimestamp = stamp;
    h             = hash(h, { &message[88], 28 });

    auto ephemeral = KeyPair::generate();
    std::vector<std::uint8_t> reply(responseSize, 0);
    reply[0]   = typeResponse;
    auto index = randomIndex();
    write32(&reply[4], index);
    write32(&reply[8], read32(&message[4]));
    std::memcpy(&reply[12], ephemeral.pub.data(), 32);
    hkdf(ck, ephemeral.pub, ck);
    h = hash(h, ephemeral.pub);
    mixDh(ck, ephemeral.priv, theirEphemeral, nullptr, ok);
    mixDh(ck, ephemeral.priv, remote, nullptr, ok);
    Key psk{}, tau;
    hkdf(ck, psk, ck, &tau, &key);
    h = hash(h, tau);
    seal(key, {}, {}, h, &reply[44]);
    if (!ok)
        return false;
    addMacs(reply);

    Keys keys;
    hkdf(ck, {}, keys.receive, &keys.send);
    keys.localIndex  = index;
    keys.remoteIndex = read32(&message[4]);
    keys.created     = Clock::now();
    keys.initiator   = false;
    // Usable for sending only once the peer has used it (whitepaper 6.1);
    // kept as previous until then, current stays as it was.
    previous       = keys;
    incoming.reply = std::move(reply);
    lastSent       = Clock::now();
    return true;
}

bool WireGuard::decrypt(Keys& keys, Bytes message, Incoming& incoming)
{
    std::uint64_t counter = 0;
    for (int i = 0; i < 8; ++i)
        counter |= std::uint64_t(message[8 + i]) << (8 * i);
    std::vector<std::uint8_t> plain(message.size() - transportHeader - 16);
    if (!open(keys.receive, counterNonce(counter), message.subspan(transportHeader), {}, plain.data()))
        return false;
    if (!keys.accept(counter))
        return false;
    lastReceived = Clock::now();
    // Padding: the IP header says how long the packet really is.
    if (plain.size() >= 4 && (plain[0] >> 4) == 4)
    {
        std::size_t total = std::size_t(plain[2]) << 8 | plain[3];
        if (total <= plain.size())
            plain.resize(total);
    }
    incoming.packet = std::move(plain);
    return true;
}

bool WireGuard::receive(Bytes message, Incoming& incoming)
{
    if (message.empty())
        return false;
    auto now = Clock::now();
    switch (message[0])
    {
        case typeInitiation:
        {
            if (message.size() != initiationSize)
                return false;
            std::uint8_t mac[16];
            Blake2s(16, ownMac1Key).update({ message.data(), initiationSize - 32 }).final(mac);
            return std::memcmp(mac, &message[initiationSize - 32], 16) == 0 && consumeInitiation(message, incoming);
        }
        case typeResponse:
            return message.size() == responseSize && consumeResponse(message, incoming);
        case typeTransport:
        {
            if (message.size() < transportHeader + 16)
                return false;
            auto index = read32(&message[4]);
            if (current && current->localIndex == index && now - current->created < rejectAfter)
                return decrypt(*current, message, incoming);
            if (previous && previous->localIndex == index && now - previous->created < rejectAfter)
            {
                if (!decrypt(*previous, message, incoming))
                    return false;
                // The first message on a session we answered confirms it.
                if (!previous->initiator && (!current || current->created < previous->created))
                {
                    std::swap(current, previous);
                    incoming.established = true;
                }
                return true;
            }
            return false;
        }
        default:
            return false;
    }
}

bool WireGuard::encrypt(Bytes packet, std::vector<std::uint8_t>& out)
{
    auto now = Clock::now();
    if (!current || now - current->created >= rejectAfter)
        return false;
    auto padded = (packet.size() + 15) / 16 * 16;
    out.assign(transportHeader + padded + 16, 0);
    out[0] = typeTransport;
    write32(&out[4], current->remoteIndex);
    auto counter = current->sendCounter++;
    for (int i = 0; i < 8; ++i)
        out[8 + i] = static_cast<std::uint8_t>(counter >> (8 * i));
    std::vector<std::uint8_t> plain(padded, 0);
    std::memcpy(plain.data(), packet.data(), packet.size());
    seal(current->send, counterNonce(counter), plain, {}, &out[transportHeader]);
    lastSent = now;
    return true;
}

std::vector<std::uint8_t> WireGuard::keepalive(Clock::time_point now)
{
    std::vector<std::uint8_t> out;
    if (current && lastReceived > lastSent && now - lastSent >= keepaliveAfter)
        encrypt({}, out);
    return out;
}

bool WireGuard::hasSession(Clock::time_point now) const
{
    return current && now - current->created < rejectAfter;
}

} // namespace chiharu::tailscale
