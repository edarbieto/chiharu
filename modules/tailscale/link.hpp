#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

// A byte stream to a server, plain TCP (http://host:port) or TLS
// (https://host:port), opened by curl: it brings name resolution and the
// system's TLS and certificate store. Tailscale's protocols then run over
// it by hand (an HTTP upgrade, then their own framing).
namespace chiharu::tailscale {

class Link
{
public:
    Link() = default;
    ~Link();
    Link(const Link&)            = delete;
    Link& operator=(const Link&) = delete;

    bool open(const std::string& url, std::string& error);
    void close();
    bool isOpen() const { return curl != nullptr; }

    bool sendAll(std::span<const std::uint8_t> data);
    bool sendAll(const std::string& text);
    // Up to buffer.size() bytes: > 0 read, 0 nothing within the timeout,
    // < 0 closed or failed.
    long receive(std::span<std::uint8_t> buffer, int timeoutMs);
    // Without waiting: > 0 read, 0 nothing yet, < 0 closed or failed.
    long receiveNow(std::span<std::uint8_t> buffer);
    // For waiting on several links at once (poll()).
    int descriptor() const { return socket; }

private:
    bool wait(bool forWriting, int timeoutMs);

    void* curl = nullptr;
    int socket = -1;
};

// A plain GET, for the few requests made before the Noise channel exists.
bool httpGet(const std::string& url, std::string& body, std::string& error);

} // namespace chiharu::tailscale
