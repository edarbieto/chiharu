#pragma once

#include <tunnel.hpp>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// Chiharu's Tailscale node: it joins the user's tailnet as a device of its
// own and learns the routes other devices offer (a subnet router's home
// network, say). The public face of the module.
namespace chiharu::tailscale {

// What identifies this device to the tailnet; kept by the caller (on the
// SD card) between runs. Empty keys mean a device not signed in yet.
struct Identity
{
    std::array<std::uint8_t, 32> machine{};
    std::array<std::uint8_t, 32> node{};
    bool empty() const;
};

// An IPv4 prefix, such as 192.168.1.0/24.
struct Route
{
    std::uint32_t address = 0; // host order
    int bits              = 0;
    bool contains(std::uint32_t ip) const;
    std::string text() const;
};

enum class State
{
    off,
    connecting,
    needs_login, // auth_url is where to approve this device
    connected,
    failed,      // error says why; it retries on its own
};

struct Status
{
    State state = State::off;
    std::string auth_url;
    std::string error;
    std::string address; // this device's tailnet address, once connected
    std::vector<Route> routes; // networks other devices route for us
    int peers = 0;
};

struct Options
{
    std::string control_host = "controlplane.tailscale.com";
    std::string hostname     = "chiharu";
    Identity identity;
    // Called on the client's thread.
    std::function<void(const Identity&)> save_identity;
    std::function<void(const Status&)> status_changed;
};

std::string hexKey(const std::array<std::uint8_t, 32>& key);
bool keyFromHex(const std::string& text, std::array<std::uint8_t, 32>& key);

// The tunnel carries packets to the routes peers offer, once connected.
class Client : public modules::Tunnel
{
public:
    explicit Client(Options options);
    ~Client() override; // stops

    // Removes this device from the tailnet and forgets its identity.
    void logout();

    void setReceiver(Receiver receiver) override;
    bool send(std::span<const std::uint8_t> packet) override;
    std::uint32_t address() const override;
    std::vector<modules::TunnelRoute> routes() const override;
    int mtu() const override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace chiharu::tailscale
