#include "netmap.hpp"

#include <json-c/json.h>

#include <algorithm>
#include <cstdio>
#include <charconv>
#include <memory>

namespace chiharu::tailscale {

namespace {

using Json = std::unique_ptr<json_object, decltype(&json_object_put)>;

json_object* field(json_object* object, const char* name)
{
    json_object* value = nullptr;
    return object && json_object_object_get_ex(object, name, &value) ? value : nullptr;
}

std::string_view text(json_object* value)
{
    return value && json_object_is_type(value, json_type_string) ? json_object_get_string(value) : "";
}

bool parseIp(std::string_view text, std::uint32_t& ip)
{
    ip = 0;
    for (int part = 0; part < 4; ++part)
    {
        unsigned value = 0;
        auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc() || value > 255)
            return false;
        ip = ip << 8 | value;
        text.remove_prefix(static_cast<std::size_t>(end - text.data()));
        if (part < 3)
        {
            if (text.empty() || text[0] != '.')
                return false;
            text.remove_prefix(1);
        }
    }
    return text.empty();
}

// IPv4 entries of a JSON array of prefixes; IPv6 ones are skipped (the
// tunnel carries IPv4 only).
std::vector<Route> routesOf(json_object* array)
{
    std::vector<Route> routes;
    if (!array || !json_object_is_type(array, json_type_array))
        return routes;
    for (std::size_t i = 0; i < json_object_array_length(array); ++i)
    {
        Route route;
        if (parseRoute(text(json_object_array_get_idx(array, i)), route))
            routes.push_back(route);
    }
    return routes;
}

std::vector<Endpoint> endpointsOf(json_object* array)
{
    std::vector<Endpoint> endpoints;
    if (!array || !json_object_is_type(array, json_type_array))
        return endpoints;
    for (std::size_t i = 0; i < json_object_array_length(array); ++i)
    {
        Endpoint endpoint;
        if (parseEndpoint(text(json_object_array_get_idx(array, i)), endpoint))
            endpoints.push_back(endpoint);
    }
    return endpoints;
}

void readKey(json_object* value, std::string_view prefix, Key& key)
{
    auto t = text(value);
    if (t.starts_with(prefix))
        fromHex(t.substr(prefix.size()), key);
}

// Older servers name the home relay as a fake address, "127.3.3.40:<region>".
int derpRegionOf(json_object* node)
{
    if (auto* home = field(node, "HomeDERP"))
        return json_object_get_int(home);
    auto legacy = text(field(node, "DERP"));
    if (auto colon = legacy.rfind(':'); colon != std::string_view::npos)
    {
        int region = 0;
        std::from_chars(legacy.data() + colon + 1, legacy.data() + legacy.size(), region);
        return region;
    }
    return 0;
}

Peer readPeer(json_object* node)
{
#ifdef CHIHARU_TAILSCALE_TRACE
    std::printf("tailscale: peer %s allowed %s primary %s\n", text(field(node, "Name")).data(),
        field(node, "AllowedIPs") ? json_object_to_json_string(field(node, "AllowedIPs")) : "-",
        field(node, "PrimaryRoutes") ? json_object_to_json_string(field(node, "PrimaryRoutes")) : "-");
#endif
    Peer peer;
    peer.id   = json_object_get_int64(field(node, "ID"));
    peer.name = text(field(node, "Name"));
    readKey(field(node, "Key"), "nodekey:", peer.key);
    readKey(field(node, "DiscoKey"), "discokey:", peer.disco);
    peer.addresses = routesOf(field(node, "Addresses"));
    // Left out means the same as its addresses.
    peer.allowed = field(node, "AllowedIPs") ? routesOf(field(node, "AllowedIPs")) : peer.addresses;
    peer.endpoints   = endpointsOf(field(node, "Endpoints"));
    peer.derp_region = derpRegionOf(node);
    return peer;
}

void readDerpMap(json_object* map, std::map<int, DerpRegion>& regions)
{
    auto* list = field(map, "Regions");
    if (!list || !json_object_is_type(list, json_type_object))
        return;
    regions.clear();
    json_object_object_foreach(list, key, value)
    {
        (void)key;
        if (!value)
            continue; // a null region removes it
        DerpRegion region;
        region.id   = json_object_get_int(field(value, "RegionID"));
        region.code = text(field(value, "RegionCode"));
        auto* nodes = field(value, "Nodes");
        for (std::size_t i = 0; nodes && i < json_object_array_length(nodes); ++i)
        {
            auto* item = json_object_array_get_idx(nodes, i);
            DerpNode node;
            node.host = text(field(item, "HostName"));
            node.ipv4 = text(field(item, "IPv4"));
            if (auto* port = field(item, "DERPPort"); port && json_object_get_int(port) > 0)
                node.port = json_object_get_int(port);
            if (auto* port = field(item, "STUNPort"); port && json_object_get_int(port) != 0)
                node.stun_port = json_object_get_int(port);
            node.stun_only = json_object_get_boolean(field(item, "STUNOnly"));
            region.nodes.push_back(std::move(node));
        }
        regions[region.id] = std::move(region);
    }
}

} // namespace

bool Route::contains(std::uint32_t ip) const
{
    auto mask = bits == 0 ? 0u : ~0u << (32 - bits);
    return (ip & mask) == (address & mask);
}

std::string Route::text() const
{
    return ipText(address) + "/" + std::to_string(bits);
}

std::string ipText(std::uint32_t ip)
{
    return std::to_string(ip >> 24) + "." + std::to_string(ip >> 16 & 255) + "." + std::to_string(ip >> 8 & 255) + "."
           + std::to_string(ip & 255);
}

bool parseRoute(std::string_view text, Route& route)
{
    auto slash = text.find('/');
    if (slash == std::string_view::npos || !parseIp(text.substr(0, slash), route.address))
        return false;
    auto bits         = text.substr(slash + 1);
    auto [end, error] = std::from_chars(bits.data(), bits.data() + bits.size(), route.bits);
    return error == std::errc() && end == bits.data() + bits.size() && route.bits >= 0 && route.bits <= 32;
}

bool parseEndpoint(std::string_view text, Endpoint& endpoint)
{
    auto colon = text.rfind(':');
    if (colon == std::string_view::npos || !parseIp(text.substr(0, colon), endpoint.ip))
        return false;
    auto port         = text.substr(colon + 1);
    auto [end, error] = std::from_chars(port.data(), port.data() + port.size(), endpoint.port);
    return error == std::errc() && end == port.data() + port.size();
}

bool NetMap::apply(std::string_view jsonText)
{
    Json root(json_tokener_parse(std::string(jsonText).c_str()), json_object_put);
    if (!root)
        return false;
    auto* json = root.get();

    if (auto* node = field(json, "Node"))
        self_addresses = routesOf(field(node, "Addresses"));
    if (auto* map = field(json, "DERPMap"))
        readDerpMap(map, derp);
    if (auto* profiles = field(json, "UserProfiles"); profiles && json_object_array_length(profiles) > 0 && login.empty())
        login = text(field(json_object_array_get_idx(profiles, 0), "LoginName"));

    if (auto* list = field(json, "Peers"))
    {
        peers.clear();
        for (std::size_t i = 0; i < json_object_array_length(list); ++i)
        {
            auto peer      = readPeer(json_object_array_get_idx(list, i));
            peers[peer.id] = std::move(peer);
        }
    }
    if (auto* list = field(json, "PeersChanged"))
        for (std::size_t i = 0; i < json_object_array_length(list); ++i)
        {
            auto peer      = readPeer(json_object_array_get_idx(list, i));
            peers[peer.id] = std::move(peer);
        }
    if (auto* list = field(json, "PeersRemoved"))
        for (std::size_t i = 0; i < json_object_array_length(list); ++i)
            peers.erase(json_object_get_int64(json_object_array_get_idx(list, i)));
    if (auto* list = field(json, "PeersChangedPatch"))
        for (std::size_t i = 0; i < json_object_array_length(list); ++i)
        {
            auto* patch = json_object_array_get_idx(list, i);
            auto found  = peers.find(json_object_get_int64(field(patch, "NodeID")));
            if (found == peers.end())
                continue;
            auto& peer = found->second;
            if (auto* region = field(patch, "DERPRegion"))
                peer.derp_region = json_object_get_int(region);
            if (auto* endpoints = field(patch, "Endpoints"))
                peer.endpoints = endpointsOf(endpoints);
            readKey(field(patch, "Key"), "nodekey:", peer.key);
            readKey(field(patch, "DiscoKey"), "discokey:", peer.disco);
        }
    return true;
}

std::vector<Route> NetMap::routes() const
{
    std::vector<Route> routes;
    // A subnet router's routes may be single hosts (/32), like its own
    // address: only that and an exit node's 0/0 are left out.
    for (const auto& [id, peer] : peers)
        for (const auto& route : peer.allowed)
            if (route.bits > 0
                && std::ranges::none_of(peer.addresses, [&](const Route& own) {
                       return own.address == route.address && own.bits == route.bits;
                   }))
                routes.push_back(route);
    return routes;
}

const Peer* NetMap::peerFor(std::uint32_t ip) const
{
    const Peer* best = nullptr;
    int bestBits     = -1;
    for (const auto& [id, peer] : peers)
        for (const auto& route : peer.allowed)
            if (route.bits > bestBits && route.bits > 0 && route.contains(ip))
            {
                best     = &peer;
                bestBits = route.bits;
            }
    return best;
}

} // namespace chiharu::tailscale
