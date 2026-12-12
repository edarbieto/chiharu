#include "crypto.hpp"

#include <mbedtls/base64.h>
#include <mbedtls/chachapoly.h>
#include <mbedtls/ecp.h>
#include <mbedtls/poly1305.h>

#include <cstring>
#include <vector>
#include <stdexcept>

#ifdef __SWITCH__
#include <switch.h>
#else
#include <sys/random.h>
#endif

namespace chiharu::tailscale {

void randomBytes(std::span<std::uint8_t> out)
{
#ifdef __SWITCH__
    randomGet(out.data(), out.size());
#else
    for (std::size_t done = 0; done < out.size();)
    {
        auto got = getrandom(out.data() + done, out.size() - done, 0);
        if (got > 0)
            done += static_cast<std::size_t>(got);
    }
#endif
}

namespace {

int mbedRandom(void*, unsigned char* out, std::size_t size)
{
    randomBytes({ out, size });
    return 0;
}

// mbedtls only multiplies by a clamped scalar; X25519 clamps anyway.
void clamp(Key& scalar)
{
    scalar[0] &= 248;
    scalar[31] &= 127;
    scalar[31] |= 64;
}

bool multiply(const Key& priv, const std::uint8_t* pointX, Key& out)
{
    Key scalar = priv;
    clamp(scalar);
    Key x;
    std::memcpy(x.data(), pointX, 32);
    x[31] &= 127;

    mbedtls_ecp_group group;
    mbedtls_ecp_point point, result;
    mbedtls_mpi d;
    mbedtls_ecp_group_init(&group);
    mbedtls_ecp_point_init(&point);
    mbedtls_ecp_point_init(&result);
    mbedtls_mpi_init(&d);
    bool ok = mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_CURVE25519) == 0
              && mbedtls_mpi_read_binary_le(&d, scalar.data(), scalar.size()) == 0
              && mbedtls_mpi_read_binary_le(&point.X, x.data(), x.size()) == 0
              && mbedtls_mpi_lset(&point.Z, 1) == 0
              && mbedtls_ecp_mul(&group, &result, &d, &point, mbedRandom, nullptr) == 0
              && mbedtls_mpi_write_binary_le(&result.X, out.data(), out.size()) == 0;
    mbedtls_mpi_free(&d);
    mbedtls_ecp_point_free(&result);
    mbedtls_ecp_point_free(&point);
    mbedtls_ecp_group_free(&group);
    return ok;
}

constexpr std::array<std::uint32_t, 8> blake2sIv = { 0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A, 0x510E527F,
    0x9B05688C, 0x1F83D9AB, 0x5BE0CD19 };

constexpr std::uint8_t sigma[10][16] = {
    { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 },
    { 14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3 },
    { 11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4 },
    { 7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8 },
    { 9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13 },
    { 2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9 },
    { 12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11 },
    { 13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10 },
    { 6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5 },
    { 10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0 },
};

constexpr std::uint32_t rotr(std::uint32_t value, int bits)
{
    return (value >> bits) | (value << (32 - bits));
}

std::uint32_t load32(const std::uint8_t* p)
{
    return std::uint32_t(p[0]) | std::uint32_t(p[1]) << 8 | std::uint32_t(p[2]) << 16 | std::uint32_t(p[3]) << 24;
}

void store32(std::uint8_t* p, std::uint32_t value)
{
    for (int i = 0; i < 4; ++i)
        p[i] = static_cast<std::uint8_t>(value >> (8 * i));
}

constexpr std::uint32_t rotl(std::uint32_t value, int bits)
{
    return (value << bits) | (value >> (32 - bits));
}

// The Salsa20 core over a 16-word state, 20 rounds. hsalsa keeps the
// words HSalsa20 outputs instead of adding the input back.
void salsaCore(std::uint32_t x[16], const std::uint32_t in[16], bool hsalsa)
{
    for (int i = 0; i < 16; ++i)
        x[i] = in[i];
    for (int round = 0; round < 20; round += 2)
    {
        auto quarter = [&](int a, int b, int c, int d) {
            x[b] ^= rotl(x[a] + x[d], 7);
            x[c] ^= rotl(x[b] + x[a], 9);
            x[d] ^= rotl(x[c] + x[b], 13);
            x[a] ^= rotl(x[d] + x[c], 18);
        };
        quarter(0, 4, 8, 12);
        quarter(5, 9, 13, 1);
        quarter(10, 14, 2, 6);
        quarter(15, 3, 7, 11);
        quarter(0, 1, 2, 3);
        quarter(5, 6, 7, 4);
        quarter(10, 11, 8, 9);
        quarter(15, 12, 13, 14);
    }
    if (!hsalsa)
        for (int i = 0; i < 16; ++i)
            x[i] += in[i];
}

void salsaInput(std::uint32_t in[16], const std::uint8_t key[32], const std::uint8_t sixteen[16])
{
    static constexpr std::uint8_t sigmaText[] = "expand 32-byte k";
    in[0]  = load32(sigmaText);
    in[5]  = load32(sigmaText + 4);
    in[10] = load32(sigmaText + 8);
    in[15] = load32(sigmaText + 12);
    for (int i = 0; i < 4; ++i)
    {
        in[1 + i]  = load32(key + i * 4);
        in[11 + i] = load32(key + 16 + i * 4);
        in[6 + i]  = load32(sixteen + i * 4);
    }
}

Key hsalsa20(const std::uint8_t key[32], const std::uint8_t input[16])
{
    std::uint32_t in[16], x[16];
    salsaInput(in, key, input);
    salsaCore(x, in, true);
    Key out;
    const int words[8] = { 0, 5, 10, 15, 6, 7, 8, 9 };
    for (int i = 0; i < 8; ++i)
        store32(&out[i * 4], x[words[i]]);
    return out;
}

// XSalsa20 key stream XORed into data, starting at block 0.
void xsalsa20(const Key& key, const std::array<std::uint8_t, 24>& nonce, std::uint8_t* data, std::size_t size)
{
    auto subkey = hsalsa20(key.data(), nonce.data());
    std::uint8_t counterBlock[16] = {};
    std::memcpy(counterBlock, nonce.data() + 16, 8);
    std::uint32_t in[16], x[16];
    std::uint8_t stream[64];
    for (std::uint64_t block = 0; size > 0; ++block)
    {
        for (int i = 0; i < 8; ++i)
            counterBlock[8 + i] = static_cast<std::uint8_t>(block >> (8 * i));
        salsaInput(in, subkey.data(), counterBlock);
        salsaCore(x, in, false);
        for (int i = 0; i < 16; ++i)
            store32(&stream[i * 4], x[i]);
        auto n = std::min<std::size_t>(size, 64);
        for (std::size_t i = 0; i < n; ++i)
            data[i] ^= stream[i];
        data += n;
        size -= n;
    }
}

Key boxKey(const Key& priv, const Key& peer)
{
    Key shared{};
    multiply(priv, peer.data(), shared);
    std::uint8_t zero[16] = {};
    return hsalsa20(shared.data(), zero);
}

} // namespace

KeyPair KeyPair::generate()
{
    Key priv;
    randomBytes(priv);
    return fromPrivate(priv);
}

KeyPair KeyPair::fromPrivate(const Key& priv)
{
    KeyPair pair;
    pair.priv = priv;
    clamp(pair.priv);
    std::uint8_t base[32] = { 9 };
    if (!multiply(pair.priv, base, pair.pub))
        throw std::runtime_error("x25519 base multiplication failed");
    return pair;
}

bool x25519(const Key& priv, const Key& pub, Key& shared)
{
    if (!multiply(priv, pub.data(), shared))
        return false;
    std::uint8_t any = 0;
    for (auto byte : shared)
        any |= byte;
    return any != 0;
}

Blake2s::Blake2s(std::size_t length, Bytes key)
    : outLen(length)
{
    h = blake2sIv;
    h[0] ^= 0x01010000 ^ static_cast<std::uint32_t>(key.size() << 8) ^ static_cast<std::uint32_t>(length);
    if (!key.empty())
    {
        std::memcpy(buffer.data(), key.data(), key.size());
        used = buffer.size();
    }
}

void Blake2s::compress(bool last)
{
    std::uint32_t m[16];
    for (int i = 0; i < 16; ++i)
        m[i] = load32(&buffer[i * 4]);
    std::uint32_t v[16];
    for (int i = 0; i < 8; ++i)
    {
        v[i]     = h[i];
        v[i + 8] = blake2sIv[i];
    }
    v[12] ^= static_cast<std::uint32_t>(counter);
    v[13] ^= static_cast<std::uint32_t>(counter >> 32);
    if (last)
        v[14] = ~v[14];
    auto g = [&](int a, int b, int c, int d, std::uint32_t x, std::uint32_t y) {
        v[a] = v[a] + v[b] + x;
        v[d] = rotr(v[d] ^ v[a], 16);
        v[c] = v[c] + v[d];
        v[b] = rotr(v[b] ^ v[c], 12);
        v[a] = v[a] + v[b] + y;
        v[d] = rotr(v[d] ^ v[a], 8);
        v[c] = v[c] + v[d];
        v[b] = rotr(v[b] ^ v[c], 7);
    };
    for (const auto& s : sigma)
    {
        g(0, 4, 8, 12, m[s[0]], m[s[1]]);
        g(1, 5, 9, 13, m[s[2]], m[s[3]]);
        g(2, 6, 10, 14, m[s[4]], m[s[5]]);
        g(3, 7, 11, 15, m[s[6]], m[s[7]]);
        g(0, 5, 10, 15, m[s[8]], m[s[9]]);
        g(1, 6, 11, 12, m[s[10]], m[s[11]]);
        g(2, 7, 8, 13, m[s[12]], m[s[13]]);
        g(3, 4, 9, 14, m[s[14]], m[s[15]]);
    }
    for (int i = 0; i < 8; ++i)
        h[i] ^= v[i] ^ v[i + 8];
}

Blake2s& Blake2s::update(Bytes data)
{
    for (auto byte : data)
    {
        // The last block is compressed in final(), flagged as last.
        if (used == buffer.size())
        {
            counter += buffer.size();
            compress(false);
            used = 0;
        }
        buffer[used++] = byte;
    }
    return *this;
}

Blake2s& Blake2s::update(std::string_view text)
{
    return update({ reinterpret_cast<const std::uint8_t*>(text.data()), text.size() });
}

void Blake2s::final(std::span<std::uint8_t> out)
{
    counter += used;
    std::memset(buffer.data() + used, 0, buffer.size() - used);
    compress(true);
    std::uint8_t full[32];
    for (int i = 0; i < 8; ++i)
        for (int j = 0; j < 4; ++j)
            full[i * 4 + j] = static_cast<std::uint8_t>(h[i] >> (8 * j));
    std::memcpy(out.data(), full, std::min(out.size(), outLen));
}

Key Blake2s::final256()
{
    Key out;
    final(out);
    return out;
}

Key hmacBlake2s(const Key& key, Bytes data)
{
    std::uint8_t pad[64];
    std::memset(pad, 0x36, sizeof pad);
    for (std::size_t i = 0; i < key.size(); ++i)
        pad[i] ^= key[i];
    auto inner = Blake2s().update(pad).update(data).final256();
    std::memset(pad, 0x5c, sizeof pad);
    for (std::size_t i = 0; i < key.size(); ++i)
        pad[i] ^= key[i];
    return Blake2s().update(pad).update(inner).final256();
}

void hkdf(const Key& chainingKey, Bytes input, Key& out1, Key* out2, Key* out3)
{
    auto prk         = hmacBlake2s(chainingKey, input);
    std::uint8_t one = 1;
    out1             = hmacBlake2s(prk, { &one, 1 });
    if (!out2)
        return;
    std::uint8_t next[33];
    std::memcpy(next, out1.data(), 32);
    next[32] = 2;
    *out2    = hmacBlake2s(prk, next);
    if (!out3)
        return;
    std::memcpy(next, out2->data(), 32);
    next[32] = 3;
    *out3    = hmacBlake2s(prk, next);
}

void seal(const Key& key, const std::array<std::uint8_t, 12>& nonce, Bytes plaintext, Bytes ad, std::uint8_t* out)
{
    mbedtls_chachapoly_context context;
    mbedtls_chachapoly_init(&context);
    mbedtls_chachapoly_setkey(&context, key.data());
    mbedtls_chachapoly_encrypt_and_tag(&context, plaintext.size(), nonce.data(), ad.data(), ad.size(),
        plaintext.data(), out, out + plaintext.size());
    mbedtls_chachapoly_free(&context);
}

bool open(const Key& key, const std::array<std::uint8_t, 12>& nonce, Bytes ciphertext, Bytes ad, std::uint8_t* out)
{
    if (ciphertext.size() < 16)
        return false;
    auto size = ciphertext.size() - 16;
    mbedtls_chachapoly_context context;
    mbedtls_chachapoly_init(&context);
    mbedtls_chachapoly_setkey(&context, key.data());
    int result = mbedtls_chachapoly_auth_decrypt(&context, size, nonce.data(), ad.data(), ad.size(),
        ciphertext.data() + size, ciphertext.data(), out);
    mbedtls_chachapoly_free(&context);
    return result == 0;
}

// secretbox: the first 32 bytes of the key stream are the Poly1305 key,
// the message is XORed with the stream after them.
void boxSeal(const Key& priv, const Key& peer, const std::array<std::uint8_t, 24>& nonce, Bytes message, std::uint8_t* out)
{
    std::vector<std::uint8_t> work(32);
    work.insert(work.end(), message.begin(), message.end());
    xsalsa20(boxKey(priv, peer), nonce, work.data(), work.size());
    mbedtls_poly1305_mac(work.data(), work.data() + 32, message.size(), out);
    std::copy(work.begin() + 32, work.end(), out + 16);
}

bool boxOpen(const Key& priv, const Key& peer, const std::array<std::uint8_t, 24>& nonce, Bytes box, std::uint8_t* out)
{
    if (box.size() < 16)
        return false;
    auto size = box.size() - 16;
    std::vector<std::uint8_t> work(32);
    work.insert(work.end(), box.begin() + 16, box.end());
    auto key = boxKey(priv, peer);
    // The Poly1305 key alone first: the tag covers the ciphertext.
    std::uint8_t polyKey[32] = {};
    xsalsa20(key, nonce, polyKey, 32);
    std::uint8_t tag[16];
    mbedtls_poly1305_mac(polyKey, box.data() + 16, size, tag);
    std::uint8_t diff = 0;
    for (int i = 0; i < 16; ++i)
        diff |= tag[i] ^ box[static_cast<std::size_t>(i)];
    if (diff != 0)
        return false;
    xsalsa20(key, nonce, work.data(), work.size());
    std::copy(work.begin() + 32, work.end(), out);
    return true;
}

std::string hex(Bytes data)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string text;
    text.reserve(data.size() * 2);
    for (auto byte : data)
    {
        text += digits[byte >> 4];
        text += digits[byte & 15];
    }
    return text;
}

bool fromHex(std::string_view text, std::span<std::uint8_t> out)
{
    if (text.size() != out.size() * 2)
        return false;
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < out.size(); ++i)
    {
        int high = nibble(text[i * 2]), low = nibble(text[i * 2 + 1]);
        if (high < 0 || low < 0)
            return false;
        out[i] = static_cast<std::uint8_t>(high << 4 | low);
    }
    return true;
}

std::string base64(Bytes data)
{
    std::string text((data.size() + 2) / 3 * 4 + 1, '\0');
    std::size_t written = 0;
    mbedtls_base64_encode(reinterpret_cast<unsigned char*>(text.data()), text.size(), &written, data.data(), data.size());
    text.resize(written);
    return text;
}

} // namespace chiharu::tailscale
