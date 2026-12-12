#pragma once

#include "crypto.hpp"
#include "link.hpp"

#include <functional>
#include <memory>
#include <stop_token>
#include <string>

// The channel to Tailscale's coordination server ("ts2021"): an HTTP
// upgrade on port 80, a Noise IK handshake with the server's key, then
// HTTP/2 inside the encrypted records. Port 80 is enough: Noise encrypts
// and authenticates, and TLS on top would be a second layer of the same.
namespace chiharu::tailscale {

// Capability version declared to the server; it decides the shape of what
// the server sends. 115: peers carry HomeDERP and AllowedIPs may be left
// out; below 120, which brings peer relay messages we don't handle.
constexpr int capabilityVersion = 115;

class ControlChannel
{
public:
    struct Response
    {
        int status = 0;
        std::string body;
    };
    // Body bytes of a streamed response as they arrive. False ends it.
    using Chunk = std::function<bool(std::string_view)>;

    ControlChannel();
    ~ControlChannel();

    bool open(const std::string& host, const KeyPair& machine, std::string& error);
    void close();

    // One request at a time, on the calling thread. nodeKey (nodekey:...)
    // routes it at the server's load balancer; empty leaves it out.
    bool post(const std::string& path, const std::string& json, const std::string& nodeKey, Response& response,
        std::stop_token stop, std::string& error);
    // A long-lived request: chunks reach onChunk until it returns false,
    // stop is requested or the connection ends.
    bool stream(const std::string& path, const std::string& json, const std::string& nodeKey, const Chunk& onChunk,
        std::stop_token stop, std::string& error);

private:
    struct Session;
    std::unique_ptr<Session> session;
};

} // namespace chiharu::tailscale
