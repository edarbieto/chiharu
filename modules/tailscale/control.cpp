#include "control.hpp"

#include <json-c/json.h>
#include <nghttp2/nghttp2.h>

#include <cstring>
#include <vector>

namespace chiharu::tailscale {

namespace {

constexpr std::string_view protocolName = "Noise_IK_25519_ChaChaPoly_BLAKE2s";
constexpr std::uint8_t msgInitiation    = 1;
constexpr std::uint8_t msgResponse      = 2;
constexpr std::uint8_t msgError         = 3;
constexpr std::uint8_t msgRecord        = 4;
// Records are at most 4096 bytes with their 3-byte header and 16-byte tag.
constexpr std::size_t maxPlaintext = 4096 - 3 - 16;
constexpr std::string_view earlyPayloadMagic = "\xff\xff\xffTS";

// Noise's symmetric state: the running hash h and chaining key ck.
struct Symmetric
{
    Key h{};
    Key ck{};

    Symmetric()
    {
        h  = Blake2s().update(protocolName).final256();
        ck = h;
    }
    void mixHash(Bytes data) { h = Blake2s().update(h).update(data).final256(); }
    bool mixDh(const Key& priv, const Key& pub, Key& cipherKey)
    {
        Key shared;
        if (!x25519(priv, pub, shared))
            return false;
        hkdf(ck, shared, ck, &cipherKey);
        return true;
    }
    // Handshake ciphers are single use: nonce zero, h as associated data.
    void encryptAndHash(const Key& key, Bytes plaintext, std::uint8_t* out)
    {
        seal(key, {}, plaintext, h, out);
        mixHash({ out, plaintext.size() + 16 });
    }
    bool decryptAndHash(const Key& key, Bytes ciphertext, std::uint8_t* out)
    {
        if (!open(key, {}, ciphertext, h, out))
            return false;
        mixHash(ciphertext);
        return true;
    }
};

// Control's record nonces count up big-endian in the last 8 bytes
// (WireGuard's count little-endian).
std::array<std::uint8_t, 12> recordNonce(std::uint64_t counter)
{
    std::array<std::uint8_t, 12> nonce{};
    for (int i = 0; i < 8; ++i)
        nonce[11 - i] = static_cast<std::uint8_t>(counter >> (8 * i));
    return nonce;
}

bool parseKey(std::string_view text, std::string_view prefix, Key& key)
{
    return text.starts_with(prefix) && fromHex(text.substr(prefix.size()), key);
}

} // namespace

struct ControlChannel::Session
{
    Link link;
    std::string host;
    Key txKey{}, rxKey{};
    std::uint64_t txNonce = 0, rxNonce = 0;
    std::vector<std::uint8_t> raw;         // received, not yet a whole record
    std::string plainHead;                 // first plaintext bytes, until the early payload is known
    std::size_t earlySkip     = 0;         // early payload bytes still to drop
    bool headChecked          = false;
    std::vector<std::uint8_t> out;         // HTTP/2 bytes to encrypt and send
    nghttp2_session* h2       = nullptr;
    bool failed               = false;

    // The request in flight.
    std::int32_t streamId = -1;
    int status            = 0;
    std::string body;
    const Chunk* onChunk  = nullptr;
    bool chunkDeclined    = false;
    bool closed           = false;
    std::string requestBody;
    std::size_t requestOffset = 0;

    ~Session()
    {
        if (h2)
            nghttp2_session_del(h2);
    }

    bool sendRecords()
    {
        std::size_t offset = 0;
        std::vector<std::uint8_t> record;
        while (offset < out.size())
        {
            auto size = std::min(maxPlaintext, out.size() - offset);
            record.resize(3 + size + 16);
            record[0] = msgRecord;
            record[1] = static_cast<std::uint8_t>((size + 16) >> 8);
            record[2] = static_cast<std::uint8_t>(size + 16);
            seal(txKey, recordNonce(txNonce++), { out.data() + offset, size }, {}, record.data() + 3);
            if (!link.sendAll(record))
                return false;
            offset += size;
        }
        out.clear();
        return true;
    }

    // Plaintext from the server. Right after the handshake it may open with
    // an "early payload" (magic, length, JSON) ahead of HTTP/2; we have no
    // use for it, but it has to come out before nghttp2 sees the bytes.
    bool deliver(const std::uint8_t* data, std::size_t size)
    {
        if (!headChecked)
        {
            plainHead.append(reinterpret_cast<const char*>(data), size);
            if (plainHead.size() < 9)
                return true;
            headChecked = true;
            std::string head = std::move(plainHead);
            if (std::string_view(head).starts_with(earlyPayloadMagic))
            {
                earlySkip = std::size_t(std::uint8_t(head[5])) << 24 | std::size_t(std::uint8_t(head[6])) << 16
                            | std::size_t(std::uint8_t(head[7])) << 8 | std::size_t(std::uint8_t(head[8]));
                head.erase(0, 9);
            }
            return deliver(reinterpret_cast<const std::uint8_t*>(head.data()), head.size());
        }
        if (earlySkip > 0)
        {
            auto skipped = std::min(earlySkip, size);
            earlySkip -= skipped;
            data += skipped;
            size -= skipped;
        }
        if (size == 0)
            return true;
        return nghttp2_session_mem_recv(h2, data, size) >= 0;
    }

    bool receiveRecords(int timeoutMs)
    {
        std::uint8_t buffer[16384];
        auto got = link.receive(buffer, timeoutMs);
        if (got < 0)
            return false;
        raw.insert(raw.end(), buffer, buffer + got);
        std::size_t offset = 0;
        std::vector<std::uint8_t> plain;
        while (raw.size() - offset >= 3)
        {
            std::size_t length = std::size_t(raw[offset + 1]) << 8 | raw[offset + 2];
            if (raw.size() - offset < 3 + length)
                break;
            if (raw[offset] != msgRecord || length < 16)
                return false;
            plain.resize(length - 16);
            if (!tailscale::open(rxKey, recordNonce(rxNonce++), { raw.data() + offset + 3, length }, {}, plain.data()))
                return false;
            if (!deliver(plain.data(), plain.size()))
                return false;
            offset += 3 + length;
        }
        raw.erase(raw.begin(), raw.begin() + static_cast<long>(offset));
        return true;
    }

    // Runs HTTP/2 until the request in flight is done.
    bool pump(std::stop_token stop, std::string& error)
    {
        while (!stop.stop_requested())
        {
            if (nghttp2_session_send(h2) != 0 || !sendRecords())
            {
                error = "sending to control failed";
                return false;
            }
            if (closed || chunkDeclined)
                return true;
            if (!nghttp2_session_want_read(h2) && !nghttp2_session_want_write(h2))
            {
                error = "control closed the connection";
                return false;
            }
            if (!receiveRecords(250))
            {
                error = "control connection lost";
                return false;
            }
        }
        error = "stopped";
        return false;
    }

    static ssize_t sendCallback(nghttp2_session*, const std::uint8_t* data, std::size_t size, int, void* user)
    {
        auto* self = static_cast<Session*>(user);
        self->out.insert(self->out.end(), data, data + size);
        return static_cast<ssize_t>(size);
    }

    static int headerCallback(nghttp2_session*, const nghttp2_frame* frame, const std::uint8_t* name,
        std::size_t nameLength, const std::uint8_t* value, std::size_t valueLength, std::uint8_t, void* user)
    {
        auto* self = static_cast<Session*>(user);
        if (frame->hd.stream_id == self->streamId && std::string_view(reinterpret_cast<const char*>(name), nameLength) == ":status")
            self->status = std::atoi(std::string(reinterpret_cast<const char*>(value), valueLength).c_str());
        return 0;
    }

    static int dataCallback(nghttp2_session*, std::uint8_t, std::int32_t streamId, const std::uint8_t* data,
        std::size_t size, void* user)
    {
        auto* self = static_cast<Session*>(user);
        if (streamId != self->streamId)
            return 0;
        std::string_view chunk(reinterpret_cast<const char*>(data), size);
        if (self->onChunk && self->status == 200)
        {
            if (!(*self->onChunk)(chunk))
                self->chunkDeclined = true;
        }
        else
            self->body.append(chunk);
        return 0;
    }

    static int closeCallback(nghttp2_session*, std::int32_t streamId, std::uint32_t, void* user)
    {
        auto* self = static_cast<Session*>(user);
        if (streamId == self->streamId)
            self->closed = true;
        return 0;
    }

    static ssize_t readBody(nghttp2_session*, std::int32_t, std::uint8_t* buffer, std::size_t length,
        std::uint32_t* flags, nghttp2_data_source*, void* user)
    {
        auto* self = static_cast<Session*>(user);
        auto size  = std::min(length, self->requestBody.size() - self->requestOffset);
        std::memcpy(buffer, self->requestBody.data() + self->requestOffset, size);
        self->requestOffset += size;
        if (self->requestOffset == self->requestBody.size())
            *flags |= NGHTTP2_DATA_FLAG_EOF;
        return static_cast<ssize_t>(size);
    }

    bool submit(const std::string& path, const std::string& json, const std::string& nodeKey, std::string& error)
    {
        streamId      = -1;
        status        = 0;
        body.clear();
        closed        = false;
        chunkDeclined = false;
        requestBody   = json;
        requestOffset = 0;
        auto header   = [](std::string_view name, std::string_view value) {
            return nghttp2_nv{ reinterpret_cast<std::uint8_t*>(const_cast<char*>(name.data())),
                reinterpret_cast<std::uint8_t*>(const_cast<char*>(value.data())), name.size(), value.size(),
                NGHTTP2_NV_FLAG_NONE };
        };
        std::vector<nghttp2_nv> headers = { header(":method", "POST"), header(":scheme", "https"),
            header(":authority", host), header(":path", path), header("content-type", "application/json") };
        if (!nodeKey.empty())
            headers.push_back(header("ts-lb", nodeKey));
        nghttp2_data_provider provider{};
        provider.read_callback = readBody;
        streamId = nghttp2_submit_request(h2, nullptr, headers.data(), headers.size(), &provider, this);
        if (streamId < 0)
        {
            error = nghttp2_strerror(streamId);
            return false;
        }
        return true;
    }
};

ControlChannel::ControlChannel() = default;
ControlChannel::~ControlChannel() = default;

bool ControlChannel::open(const std::string& host, const KeyPair& machine, std::string& error)
{
    close();

    // The server's Noise key.
    std::string keyJson;
    auto keyPath = "/key?v=" + std::to_string(capabilityVersion);
    if (!httpGet("https://" + host + keyPath, keyJson, error) && !httpGet("http://" + host + keyPath, keyJson, error))
    {
        error = "fetching the control key: " + error;
        return false;
    }
    Key controlKey{};
    {
        auto* root     = json_tokener_parse(keyJson.c_str());
        json_object* value = nullptr;
        bool ok = root && json_object_object_get_ex(root, "publicKey", &value)
                  && parseKey(json_object_get_string(value), "mkey:", controlKey);
        json_object_put(root);
        if (!ok)
        {
            error = "control key unreadable";
            return false;
        }
    }

    // Initiation: ephemeral key, encrypted machine key, empty payload.
    Symmetric s;
    auto prologue = "Tailscale Control Protocol v" + std::to_string(capabilityVersion);
    s.mixHash({ reinterpret_cast<const std::uint8_t*>(prologue.data()), prologue.size() });
    s.mixHash(controlKey);
    auto ephemeral = KeyPair::generate();
    std::array<std::uint8_t, 101> init{};
    init[0] = static_cast<std::uint8_t>(capabilityVersion >> 8);
    init[1] = static_cast<std::uint8_t>(capabilityVersion);
    init[2] = msgInitiation;
    init[3] = 0;
    init[4] = 96;
    std::memcpy(&init[5], ephemeral.pub.data(), 32);
    s.mixHash(ephemeral.pub);
    Key cipherKey;
    if (!s.mixDh(ephemeral.priv, controlKey, cipherKey))
    {
        error = "bad control key";
        return false;
    }
    s.encryptAndHash(cipherKey, machine.pub, &init[37]);
    s.mixDh(machine.priv, controlKey, cipherKey);
    s.encryptAndHash(cipherKey, {}, &init[85]);

    auto newSession  = std::make_unique<Session>();
    newSession->host = host;
    if (!newSession->link.open("http://" + host + ":80", error))
    {
        error = "connecting to control: " + error;
        return false;
    }
    std::string request = "POST /ts2021 HTTP/1.1\r\nHost: " + host
                          + "\r\nUpgrade: tailscale-control-protocol\r\nConnection: upgrade\r\nX-Tailscale-Handshake: "
                          + base64(init) + "\r\nContent-Length: 0\r\n\r\n";
    if (!newSession->link.sendAll(request))
    {
        error = "sending the upgrade failed";
        return false;
    }

    // The HTTP response, then the server's handshake message right after.
    std::string reply;
    std::uint8_t buffer[4096];
    std::size_t headerEnd = std::string::npos;
    for (int waited = 0; headerEnd == std::string::npos; waited += 250)
    {
        auto got = newSession->link.receive(buffer, 250);
        if (got < 0 || waited > 15000)
        {
            error = "no upgrade from control";
            return false;
        }
        reply.append(reinterpret_cast<char*>(buffer), static_cast<std::size_t>(got));
        headerEnd = reply.find("\r\n\r\n");
    }
    if (!reply.starts_with("HTTP/1.1 101"))
    {
        error = "control refused the upgrade: " + reply.substr(0, reply.find("\r\n"));
        return false;
    }
    std::vector<std::uint8_t> rest(reply.begin() + static_cast<long>(headerEnd) + 4, reply.end());
    for (int waited = 0; rest.size() < 51; waited += 250)
    {
        if (rest.size() >= 3 && rest[0] == msgError)
        {
            error = "control refused the handshake";
            return false;
        }
        auto got = newSession->link.receive(buffer, 250);
        if (got < 0 || waited > 15000)
        {
            error = "no handshake reply from control";
            return false;
        }
        rest.insert(rest.end(), buffer, buffer + got);
    }
    if (rest[0] != msgResponse || rest[1] != 0 || rest[2] != 48)
    {
        error = "unexpected handshake reply";
        return false;
    }
    Key controlEphemeral;
    std::memcpy(controlEphemeral.data(), &rest[3], 32);
    s.mixHash(controlEphemeral);
    Key unused;
    s.mixDh(ephemeral.priv, controlEphemeral, unused);
    if (!s.mixDh(machine.priv, controlEphemeral, cipherKey) || !s.decryptAndHash(cipherKey, { &rest[35], 16 }, nullptr))
    {
        error = "control handshake didn't verify";
        return false;
    }
    hkdf(s.ck, {}, newSession->txKey, &newSession->rxKey);
    newSession->raw.assign(rest.begin() + 51, rest.end());

    nghttp2_session_callbacks* callbacks = nullptr;
    nghttp2_session_callbacks_new(&callbacks);
    nghttp2_session_callbacks_set_send_callback(callbacks, Session::sendCallback);
    nghttp2_session_callbacks_set_on_header_callback(callbacks, Session::headerCallback);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks, Session::dataCallback);
    nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, Session::closeCallback);
    nghttp2_session_client_new(&newSession->h2, callbacks, newSession.get());
    nghttp2_session_callbacks_del(callbacks);
    nghttp2_settings_entry settings[] = { { NGHTTP2_SETTINGS_ENABLE_PUSH, 0 } };
    nghttp2_submit_settings(newSession->h2, NGHTTP2_FLAG_NONE, settings, 1);

    session = std::move(newSession);
    return true;
}

void ControlChannel::close()
{
    session.reset();
}

bool ControlChannel::post(const std::string& path, const std::string& json, const std::string& nodeKey,
    Response& response, std::stop_token stop, std::string& error)
{
    if (!session)
    {
        error = "not connected";
        return false;
    }
    session->onChunk = nullptr;
    if (!session->submit(path, json, nodeKey, error) || !session->pump(stop, error))
        return false;
    response.status = session->status;
    response.body   = std::move(session->body);
    return true;
}

bool ControlChannel::stream(const std::string& path, const std::string& json, const std::string& nodeKey,
    const Chunk& onChunk, std::stop_token stop, std::string& error)
{
    if (!session)
    {
        error = "not connected";
        return false;
    }
    session->onChunk = &onChunk;
    bool ok          = session->submit(path, json, nodeKey, error) && session->pump(stop, error);
    session->onChunk = nullptr;
    if (ok && session->status != 200)
    {
        error = "HTTP " + std::to_string(session->status) + ": " + session->body;
        return false;
    }
    return ok;
}

} // namespace chiharu::tailscale
