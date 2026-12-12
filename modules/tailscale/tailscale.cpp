#include "tailscale.hpp"

#include "control.hpp"
#include "dataplane.hpp"
#include "netmap.hpp"

#include <json-c/json.h>

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <optional>
#include <utility>
#include <thread>

namespace chiharu::tailscale {

namespace {

std::string nodeKeyText(const KeyPair& node)
{
    return "nodekey:" + hex(node.pub);
}

// homeRegion: the relay peers reach us at, 0 when not known yet.
std::string hostinfo(const std::string& hostname, int homeRegion = 0)
{
    auto* info = json_object_new_object();
    if (homeRegion != 0)
    {
        auto* netinfo = json_object_new_object();
        json_object_object_add(netinfo, "PreferredDERP", json_object_new_int(homeRegion));
        json_object_object_add(info, "NetInfo", netinfo);
    }
    json_object_object_add(info, "Hostname", json_object_new_string(hostname.c_str()));
    // The admin console knows no Switch; "other" keeps it from guessing.
    json_object_object_add(info, "OS", json_object_new_string("other"));
    json_object_object_add(info, "OSVersion", json_object_new_string("Nintendo Switch"));
    json_object_object_add(info, "IPNVersion", json_object_new_string("chiharu"));
    std::string text = json_object_to_json_string_ext(info, JSON_C_TO_STRING_PLAIN);
    json_object_put(info);
    return text;
}

// Interruptible sleep: false when stop was requested.
bool pause(std::stop_token stop, std::chrono::seconds time)
{
    std::mutex mutex;
    std::condition_variable_any wake;
    std::unique_lock lock(mutex);
    return !wake.wait_for(lock, stop, time, [] { return false; });
}

} // namespace

std::string hexKey(const std::array<std::uint8_t, 32>& key)
{
    return hex(key);
}

bool keyFromHex(const std::string& text, std::array<std::uint8_t, 32>& key)
{
    return fromHex(text, key);
}

bool Identity::empty() const
{
    return std::all_of(node.begin(), node.end(), [](auto b) { return b == 0; });
}

struct Client::Impl
{
    Options options;
    KeyPair machine;
    KeyPair node;
    KeyPair disco = KeyPair::generate(); // per run, as Tailscale's own clients do
    Status status;
    NetMap netmap;
    std::unique_ptr<DataPlane> dataPlane; // once the node key is known
    std::mutex announceMutex;
    std::optional<std::pair<int, std::vector<Endpoint>>> announced; // not yet sent
    bool announcing = false;
    std::jthread homeUpdate; // tells the server our relay and endpoints
    std::jthread thread;

    void report()
    {
        if (options.status_changed)
            options.status_changed(status);
    }

    void setState(State state, std::string error = {})
    {
        status.state = state;
        status.error = std::move(error);
        if (state != State::needs_login)
            status.auth_url.clear();
        report();
    }

    void ensureIdentity()
    {
        if (!options.identity.empty())
        {
            machine = KeyPair::fromPrivate(options.identity.machine);
            node    = KeyPair::fromPrivate(options.identity.node);
            return;
        }
        machine = KeyPair::generate();
        node    = KeyPair::generate();
        options.identity.machine = machine.priv;
        options.identity.node    = node.priv;
        if (options.save_identity)
            options.save_identity(options.identity);
    }

    std::string registerRequest(const std::string& followup, bool logout)
    {
        auto* request = json_object_new_object();
        json_object_object_add(request, "Version", json_object_new_int(capabilityVersion));
        json_object_object_add(request, "NodeKey", json_object_new_string(nodeKeyText(node).c_str()));
        json_object_object_add(request, "Hostinfo", json_tokener_parse(hostinfo(options.hostname).c_str()));
        if (!followup.empty())
            json_object_object_add(request, "Followup", json_object_new_string(followup.c_str()));
        if (logout)
            json_object_object_add(request, "Expiry", json_object_new_string("1970-01-01T00:02:03Z"));
        std::string text = json_object_to_json_string_ext(request, JSON_C_TO_STRING_PLAIN);
        json_object_put(request);
        return text;
    }

    // Registers the node key; when the device isn't approved yet, shows
    // where to approve it and waits (the server holds the follow-up
    // request until then).
    bool signIn(ControlChannel& channel, std::stop_token stop, std::string& error)
    {
        std::string followup;
        for (;;)
        {
            ControlChannel::Response response;
            if (!channel.post("/machine/register", registerRequest(followup, false), nodeKeyText(node), response, stop, error))
                return false;
            // The approval page answers a follow-up it no longer knows
            // (approved meanwhile, or expired) with 410: start over.
            if (response.status == 410 && !followup.empty())
            {
                followup.clear();
                continue;
            }
            if (response.status != 200)
            {
                error = "register: HTTP " + std::to_string(response.status) + " " + response.body;
                return false;
            }
            auto* root = json_tokener_parse(response.body.c_str());
            json_object* value = nullptr;
            std::string authUrl, serverError;
            bool authorized = false, expired = false;
            if (json_object_object_get_ex(root, "AuthURL", &value))
                authUrl = json_object_get_string(value);
            if (json_object_object_get_ex(root, "Error", &value))
                serverError = json_object_get_string(value);
            if (json_object_object_get_ex(root, "MachineAuthorized", &value))
                authorized = json_object_get_boolean(value);
            if (json_object_object_get_ex(root, "NodeKeyExpired", &value))
                expired = json_object_get_boolean(value);
            json_object_put(root);

            if (!serverError.empty())
            {
                error = serverError;
                return false;
            }
            if (expired)
            {
                // A fresh node key, approved again by the user.
                node                  = KeyPair::generate();
                options.identity.node = node.priv;
                dataPlane->setNode(node);
                if (options.save_identity)
                    options.save_identity(options.identity);
                followup.clear();
                continue;
            }
            if (authorized && authUrl.empty())
                return true;
            if (!authUrl.empty())
            {
                status.auth_url = authUrl;
                setState(State::needs_login);
                followup = authUrl;
                continue;
            }
            error = "not authorized";
            return false;
        }
    }

    std::string mapRequest()
    {
        auto* request = json_object_new_object();
        json_object_object_add(request, "Version", json_object_new_int(capabilityVersion));
        json_object_object_add(request, "NodeKey", json_object_new_string(nodeKeyText(node).c_str()));
        json_object_object_add(request, "DiscoKey", json_object_new_string(("discokey:" + hex(disco.pub)).c_str()));
        json_object_object_add(request, "Stream", json_object_new_boolean(true));
        json_object_object_add(request, "KeepAlive", json_object_new_boolean(true));
        json_object_object_add(request, "Hostinfo", json_tokener_parse(hostinfo(options.hostname).c_str()));
        std::string text = json_object_to_json_string_ext(request, JSON_C_TO_STRING_PLAIN);
        json_object_put(request);
        return text;
    }

    // A streamed map request no longer carries Hostinfo or endpoint changes
    // (capability 68): they go in a short request of their own. They come
    // in bursts (relay, then the local address, then what STUN saw): one
    // request at a time, each with the newest state, none cut short.
    void announce(int region, const std::vector<Endpoint>& endpoints)
    {
        std::scoped_lock lock(announceMutex);
        announced = { region, endpoints };
        if (announcing)
            return;
        announcing = true;
        homeUpdate = std::jthread([this](std::stop_token stop) {
            for (;;)
            {
                std::pair<int, std::vector<Endpoint>> state;
                {
                    std::scoped_lock lock(announceMutex);
                    if (!announced || stop.stop_requested())
                    {
                        announcing = false;
                        return;
                    }
                    state = std::move(*announced);
                    announced.reset();
                }
                const auto& [region, endpoints] = state;
                auto* request = json_object_new_object();
                json_object_object_add(request, "Version", json_object_new_int(capabilityVersion));
                json_object_object_add(request, "NodeKey", json_object_new_string(nodeKeyText(node).c_str()));
                json_object_object_add(request, "DiscoKey", json_object_new_string(("discokey:" + hex(disco.pub)).c_str()));
                json_object_object_add(request, "OmitPeers", json_object_new_boolean(true));
                json_object_object_add(request, "Stream", json_object_new_boolean(false));
                json_object_object_add(request, "Hostinfo", json_tokener_parse(hostinfo(options.hostname, region).c_str()));
                if (!endpoints.empty())
                {
                    // EndpointTypes are only hints for the server: left out.
                    auto* list = json_object_new_array();
                    for (const auto& endpoint : endpoints)
                    {
                        auto text = ipText(endpoint.ip) + ":" + std::to_string(endpoint.port);
                        json_object_array_add(list, json_object_new_string(text.c_str()));
                    }
                    json_object_object_add(request, "Endpoints", list);
                }
                std::string body = json_object_to_json_string_ext(request, JSON_C_TO_STRING_PLAIN);
                json_object_put(request);
                ControlChannel channel;
                ControlChannel::Response response;
                std::string error;
                if (!channel.open(options.control_host, machine, error)
                    || !channel.post("/machine/map", body, nodeKeyText(node), response, stop, error))
                    std::printf("tailscale: announcing the relay and endpoints: %s\n", error.c_str());
            }
        });
    }

    void publishNetMap()
    {
        dataPlane->update(netmap);
        status.address.clear();
        for (const auto& address : netmap.self_addresses)
            if (address.bits == 32)
                status.address = ipText(address.address);
        status.routes = netmap.routes();
        status.peers  = static_cast<int>(netmap.peers.size());
        setState(State::connected);
    }

    // Map responses come as a stream of messages, each a 4-byte
    // little-endian length and that much JSON.
    bool followMap(ControlChannel& channel, std::stop_token stop, std::string& error)
    {
        std::string pending;
        auto onChunk = [&](std::string_view chunk) {
            pending.append(chunk);
            while (pending.size() >= 4)
            {
                std::size_t length = std::size_t(std::uint8_t(pending[0])) | std::size_t(std::uint8_t(pending[1])) << 8
                                     | std::size_t(std::uint8_t(pending[2])) << 16
                                     | std::size_t(std::uint8_t(pending[3])) << 24;
                if (pending.size() < 4 + length)
                    break;
                std::string_view message(pending.data() + 4, length);
                if (message != R"({"KeepAlive":true})")
                {
                    if (!netmap.apply(message))
                        std::printf("tailscale: unreadable map response\n");
                    publishNetMap();
                }
                pending.erase(0, 4 + length);
            }
            return true;
        };
        return channel.stream("/machine/map", mapRequest(), nodeKeyText(node), onChunk, stop, error);
    }

    void run(std::stop_token stop)
    {
        auto backoff = std::chrono::seconds(2);
        while (!stop.stop_requested())
        {
            setState(State::connecting);
            ControlChannel channel;
            std::string error;
            if (channel.open(options.control_host, machine, error) && signIn(channel, stop, error))
            {
                backoff = std::chrono::seconds(2);
                followMap(channel, stop, error);
            }
            if (stop.stop_requested())
                break;
            std::printf("tailscale: %s\n", error.c_str());
            setState(State::failed, error);
            if (!pause(stop, backoff))
                break;
            backoff = std::min(backoff * 2, std::chrono::seconds(60));
        }
        setState(State::off);
    }
};

Client::Client(Options options)
    : impl(std::make_unique<Impl>())
{
    impl->options = std::move(options);
    impl->ensureIdentity();
    impl->dataPlane = std::make_unique<DataPlane>(impl->node, impl->disco,
        [impl = impl.get()](int region, const std::vector<Endpoint>& endpoints) { impl->announce(region, endpoints); });
    impl->thread  = std::jthread([impl = impl.get()](std::stop_token stop) { impl->run(stop); });
}

Client::~Client()
{
    // In this order: the map stream feeds the data plane, which announces.
    impl->thread = {};
    impl->dataPlane.reset();
    impl->homeUpdate = {};
}

void Client::logout()
{
    impl->thread = {}; // stop and join
    if (impl->options.identity.empty())
        return;
    // Expiring the node key removes the device from the tailnet.
    ControlChannel channel;
    std::string error;
    std::stop_source stop;
    ControlChannel::Response response;
    if (!channel.open(impl->options.control_host, impl->machine, error)
        || !channel.post("/machine/register", impl->registerRequest({}, true), nodeKeyText(impl->node), response,
            stop.get_token(), error))
        std::printf("tailscale: logout: %s\n", error.c_str());
    impl->options.identity = {};
    if (impl->options.save_identity)
        impl->options.save_identity(impl->options.identity);
}

void Client::setReceiver(Receiver receiver)
{
    impl->dataPlane->setReceiver(std::move(receiver));
}

bool Client::send(std::span<const std::uint8_t> packet)
{
    return impl->dataPlane->send(packet);
}

std::uint32_t Client::address() const
{
    return impl->dataPlane->address();
}

std::vector<modules::TunnelRoute> Client::routes() const
{
    std::vector<modules::TunnelRoute> out;
    for (const auto& route : impl->dataPlane->routes())
        out.push_back({ route.address, route.bits });
    return out;
}

// Tailscale's own: what every peer's interface takes.
int Client::mtu() const
{
    return 1280;
}

} // namespace chiharu::tailscale
