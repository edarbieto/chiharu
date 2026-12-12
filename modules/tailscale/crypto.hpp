#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

// The primitives Tailscale's protocols are made of: X25519, BLAKE2s (and
// the HMAC/HKDF built on it, as Noise uses them), ChaCha20-Poly1305 and
// NaCl's box. mbedtls provides X25519 and ChaCha20-Poly1305; BLAKE2s and
// XSalsa20 are small enough to have here.
namespace chiharu::tailscale {

using Bytes = std::span<const std::uint8_t>;
using Key   = std::array<std::uint8_t, 32>;

void randomBytes(std::span<std::uint8_t> out);

// X25519 key pair: a random private key and its public half.
struct KeyPair
{
    Key priv{};
    Key pub{};
    static KeyPair generate();
    static KeyPair fromPrivate(const Key& priv);
};

// False when the result is all zeros (a low-order point), which Noise
// requires refusing.
bool x25519(const Key& priv, const Key& pub, Key& shared);

class Blake2s
{
public:
    explicit Blake2s(std::size_t outLen = 32, Bytes key = {});
    Blake2s& update(Bytes data);
    Blake2s& update(std::string_view text);
    void final(std::span<std::uint8_t> out);
    Key final256();

private:
    void compress(bool last);

    std::array<std::uint32_t, 8> h{};
    std::array<std::uint8_t, 64> buffer{};
    std::size_t used = 0;
    std::uint64_t counter = 0;
    std::size_t outLen;
};

Key hmacBlake2s(const Key& key, Bytes data);

// Noise's HKDF over BLAKE2s: from a chaining key and input key material,
// two or three 32-byte outputs.
void hkdf(const Key& chainingKey, Bytes input, Key& out1, Key* out2 = nullptr, Key* out3 = nullptr);

// ChaCha20-Poly1305 with a 12-byte nonce. out holds plaintext + 16 bytes.
void seal(const Key& key, const std::array<std::uint8_t, 12>& nonce, Bytes plaintext, Bytes ad, std::uint8_t* out);
// out holds ciphertext - 16 bytes. False when the tag doesn't match.
bool open(const Key& key, const std::array<std::uint8_t, 12>& nonce, Bytes ciphertext, Bytes ad, std::uint8_t* out);

// NaCl's crypto_box (X25519, XSalsa20, Poly1305), as DERP and disco use
// it: out is 16-byte tag + ciphertext, as long as the message + 16.
void boxSeal(const Key& priv, const Key& peer, const std::array<std::uint8_t, 24>& nonce, Bytes message, std::uint8_t* out);
// out is as long as box - 16. False when the tag doesn't match.
bool boxOpen(const Key& priv, const Key& peer, const std::array<std::uint8_t, 24>& nonce, Bytes box, std::uint8_t* out);

std::string hex(Bytes data);
bool fromHex(std::string_view text, std::span<std::uint8_t> out);
std::string base64(Bytes data);

} // namespace chiharu::tailscale
