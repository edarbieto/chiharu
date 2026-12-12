// SPDX-License-Identifier: AGPL-3.0-only

#include "tunnel_network.hpp"

#include <lwip/init.h>
#include <lwip/ip4.h>
#include <lwip/netif.h>
#include <lwip/pbuf.h>
#include <lwip/tcp.h>
#include <lwip/timeouts.h>
#include <lwip/udp.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <utility>
#include <deque>
#include <mutex>
#include <random>
#include <thread>

namespace lc = libchiaking;

extern "C" u32_t sys_now(void)
{
    using namespace std::chrono;
    return static_cast<u32_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

extern "C" unsigned int chiharu_lwip_random(void)
{
    static std::mt19937 generator{ std::random_device{}() };
    return generator();
}

namespace chiharu::detail
{

namespace
{

using lcp::NetError;
using lcp::PollEvent;

// lwIP keeps global state and is driven from several threads: every call
// into it, and the tunnel sockets' state its callbacks touch, is under
// this lock.
std::mutex stackMutex;

ip_addr_t toLwip(const lcp::IpAddress& address)
{
    ip_addr_t out;
    ip_addr_set_ip4_u32_val(out, lwip_htonl(address.ipv4_number()));
    return out;
}

lcp::IpAddress fromLwip(const ip_addr_t* address)
{
    return lcp::IpAddress::from_ipv4_number(lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(address))));
}

NetError fromLwipError(err_t error)
{
    switch (error)
    {
        case ERR_MEM:
        case ERR_BUF:
            return NetError::no_buffers;
        case ERR_RTE:
            return NetError::host_unreachable;
        case ERR_TIMEOUT:
            return NetError::timed_out;
        case ERR_RST:
            return NetError::connection_reset;
        case ERR_ABRT:
            return NetError::connection_aborted;
        case ERR_CLSD:
            return NetError::closed;
        case ERR_CONN:
            return NetError::not_connected;
        case ERR_USE:
            return NetError::address_in_use;
        case ERR_VAL:
        case ERR_ARG:
            return NetError::invalid_argument;
        default:
            return NetError::system_failure;
    }
}

class RoutedPoller;

// What tunnel sockets share: the pollers waiting on them, woken when
// something arrives. Under stackMutex.
class RoutedBase
{
  public:
    virtual ~RoutedBase() = default;

    // Splits a poll request into what the system poller waits on and what
    // the tunnel side reports itself.
    virtual void split(const lcp::PollRequest& request, std::vector<lcp::PollRequest>& system, bool& tunnel) const = 0;
    // Under stackMutex.
    virtual PollEvent tunnelReady(PollEvent interest) const = 0;

    std::vector<RoutedPoller*> waiters;
    void notify();
};

} // namespace

struct TunnelNetwork::Impl
{
    TunnelNetwork& owner;
    lcp::DefaultSocketProvider systemSockets;
    lcp::DefaultPollerProvider systemPollers;
    lcp::DefaultDnsProvider dnsProvider;
    lcp::DefaultInterfacesProvider interfacesProvider;
    lcp::NetworkCapabilities caps;

    struct Sockets final : lcp::SocketProvider
    {
        Impl& impl;
        explicit Sockets(Impl& impl)
            : impl(impl)
        {
        }
        auto create_udp_socket(const lcp::IpAddress& family) -> lc::Expected<std::unique_ptr<lcp::UdpSocket>, NetError> override;
        auto create_tcp_socket(const lcp::IpAddress& family) -> lc::Expected<std::unique_ptr<lcp::TcpSocket>, NetError> override;
        auto create_tcp_listener(const lcp::IpAddress& family)
            -> lc::Expected<std::unique_ptr<lcp::TcpListener>, NetError> override;
    } sockets{ *this };

    struct Pollers final : lcp::PollerProvider
    {
        Impl& impl;
        explicit Pollers(Impl& impl)
            : impl(impl)
        {
        }
        auto create_poller() -> lc::Expected<std::unique_ptr<lcp::Poller>, NetError> override;
    } pollers{ *this };

    // Under stackMutex.
    netif link{};
    modules::Tunnel* tunnel = nullptr;
    std::uint32_t address   = 0;

    // Read on every send: a lock of its own, not the stack's.
    mutable std::mutex routeMutex;
    std::vector<modules::TunnelRoute> routes;
    std::vector<modules::TunnelRoute> local; // the networks this Switch is on

    // Held while it runs, so clearing it waits for a call under way.
    std::mutex callbackMutex;
    std::function<void()> routesChanged;

    std::jthread timers;

    Impl(TunnelNetwork& owner, lcp::ThreadingProvider& threading, const lcp::ClockProvider& clock)
        : owner(owner)
        , systemSockets(owner)
        , systemPollers(owner, clock)
        , dnsProvider(threading, clock)
        , caps(lcp::DefaultNetworkProvider(threading, clock).capabilities())
    {
        std::scoped_lock lock(stackMutex);
        lwip_init();
        ip4_addr_t zero{};
        netif_add(&link, &zero, &zero, &zero, this, initLink, ip4_input);
        netif_set_default(&link);
        netif_set_up(&link);
        netif_set_link_up(&link);
    }

    ~Impl()
    {
        timers = {};
        std::scoped_lock lock(stackMutex);
        tunnel = nullptr;
        netif_remove(&link);
    }

    static err_t initLink(netif* link)
    {
        link->name[0] = 't';
        link->name[1] = 'n';
        link->mtu     = 1280;
        link->output  = output;
        return ERR_OK;
    }

    // Out of lwIP, into the tunnel; under stackMutex.
    static err_t output(netif* link, pbuf* packet, const ip4_addr_t*)
    {
        auto* self = static_cast<Impl*>(link->state);
        if (!self->tunnel)
            return ERR_RTE;
        std::vector<std::uint8_t> bytes(packet->tot_len);
        pbuf_copy_partial(packet, bytes.data(), packet->tot_len, 0);
        return self->tunnel->send(bytes) ? ERR_OK : ERR_RTE;
    }

    // Out of the tunnel, into lwIP; on the tunnel's thread.
    void input(std::span<const std::uint8_t> packet)
    {
        std::scoped_lock lock(stackMutex);
        auto* buffer = pbuf_alloc(PBUF_RAW, static_cast<u16_t>(packet.size()), PBUF_RAM);
        if (!buffer)
            return;
        pbuf_take(buffer, packet.data(), static_cast<u16_t>(packet.size()));
        if (link.input(buffer, &link) != ERR_OK)
            pbuf_free(buffer);
    }

    bool viaTunnel(const lcp::IpAddress& destination) const
    {
        if (!destination.is_ipv4())
            return false;
        auto ip = destination.ipv4_number();
        std::scoped_lock lock(routeMutex);
        // At home the console is reached directly, whatever the tunnel offers.
        bool tunnel = std::ranges::none_of(local, [ip](const auto& net) { return net.contains(ip); })
                      && std::ranges::any_of(routes, [ip](const auto& route) { return route.contains(ip); });
#ifdef DEBUG
        // Logged when a destination's way changes.
        auto key = (static_cast<std::uint64_t>(ip) << 1) | tunnel;
        if (std::ranges::find(traced, key ^ 1) != traced.end() || std::ranges::find(traced, key) == traced.end())
        {
            std::erase(traced, key ^ 1);
            traced.push_back(key);
            std::printf("tunnel: %s through the %s (%zu routes, %zu local networks)\n",
                lcp::to_string(destination).c_str(), tunnel ? "tunnel" : "system", routes.size(), local.size());
        }
#endif
        return tunnel;
    }
#ifdef DEBUG
    mutable std::vector<std::uint64_t> traced; // destination << 1 | through the tunnel
#endif

    void refreshLocal()
    {
        std::vector<modules::TunnelRoute> nets;
#ifdef DEBUG
        if (std::getenv("CHIHARU_FORCE_TUNNEL"))
        {
            static bool said = false;
            if (!std::exchange(said, true))
                std::printf("tunnel: forced, even for the local network\n");
            std::scoped_lock lock(routeMutex);
            local.clear();
            return;
        }
#endif
        if (auto listed = interfacesProvider.enumerate())
            for (const auto& entry : *listed)
                if (entry.address.is_ipv4() && !entry.loopback && entry.ipv4_prefix_length)
                    nets.push_back({ entry.address.ipv4_number(), *entry.ipv4_prefix_length });
        std::scoped_lock lock(routeMutex);
        local = std::move(nets);
    }

    // lwIP's timers, and the tunnel's address and routes as they change.
    void run(std::stop_token stop)
    {
        auto lastRefresh = std::chrono::steady_clock::time_point{};
        while (!stop.stop_requested())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
            auto now = std::chrono::steady_clock::now();
            if (now - lastRefresh >= std::chrono::seconds(2))
            {
                lastRefresh = now;
                refreshLocal();
                std::vector<modules::TunnelRoute> current;
                std::uint32_t self = 0;
                {
                    std::scoped_lock lock(stackMutex);
                    if (tunnel)
                    {
                        self    = tunnel->address();
                        current = self ? tunnel->routes() : std::vector<modules::TunnelRoute>{};
                    }
                    if (self != address)
                    {
                        address = self;
                        ip4_addr_t ip;
                        ip4_addr_set_u32(&ip, lwip_htonl(self));
                        netif_set_ipaddr(&link, &ip);
                    }
                }
                bool changed = false;
                {
                    std::scoped_lock lock(routeMutex);
                    changed = !std::ranges::equal(routes, current, [](const auto& a, const auto& b) {
                        return a.address == b.address && a.bits == b.bits;
                    });
                    routes = std::move(current);
                }
                std::scoped_lock lock(callbackMutex);
                if (changed && routesChanged)
                    routesChanged();
            }
            std::scoped_lock lock(stackMutex);
            sys_check_timeouts();
        }
    }
};

namespace
{

using Impl = TunnelNetwork::Impl;

class RoutedPoller final : public lcp::Poller
{
  public:
    RoutedPoller(Impl& impl, std::unique_ptr<lcp::Poller> system)
        : impl(impl)
        , system(std::move(system))
    {
    }

    const lcp::NetworkProvider& owner() const noexcept override { return impl.owner; }

    auto wake() -> lc::Expected<void, NetError> override { return system->wake(); }

    auto wait(std::span<const lcp::PollRequest> requests, std::chrono::nanoseconds timeout,
        const lcp::StopToken& stop) -> lc::Expected<lcp::PollWaitResult, NetError> override
    {
        std::vector<lcp::PollRequest> systemSide;
        systemSide.reserve(requests.size());
        std::vector<std::pair<const RoutedBase*, lcp::PollRequest>> tunnelSide;
        for (const auto& request : requests)
        {
            auto* routed = dynamic_cast<const RoutedBase*>(request.pollable);
            if (!routed)
            {
                systemSide.push_back(request);
                continue;
            }
            bool tunnel = false;
            routed->split(request, systemSide, tunnel);
            if (tunnel)
                tunnelSide.emplace_back(routed, request);
        }
        // Nothing in the tunnel: the system poller alone, as without one.
        if (tunnelSide.empty())
            return system->wait(systemSide, timeout, stop);

        std::vector<lcp::PollReadiness> ready;
        auto collect = [&] {
            ready.clear();
            for (const auto& [routed, request] : tunnelSide)
                if (auto events = routed->tunnelReady(request.interest); events != PollEvent::none)
                    ready.push_back({ request.tag, events });
        };
        {
            std::scoped_lock lock(stackMutex);
            for (const auto& [routed, request] : tunnelSide)
                const_cast<RoutedBase*>(routed)->waiters.push_back(this);
            collect();
        }
        auto result = system->wait(systemSide, ready.empty() ? timeout : std::chrono::nanoseconds(0), stop);
        {
            std::scoped_lock lock(stackMutex);
            for (const auto& [routed, request] : tunnelSide)
                std::erase(const_cast<RoutedBase*>(routed)->waiters, this);
            collect();
        }
        if (!result)
            return result;
        for (const auto& extra : ready)
        {
            auto found = std::ranges::find_if(result->ready, [&](const auto& r) { return r.tag == extra.tag; });
            if (found == result->ready.end())
                result->ready.push_back(extra);
            else
                found->ready = found->ready | extra.ready;
        }
        return result;
    }

  private:
    Impl& impl;
    std::unique_ptr<lcp::Poller> system;
};

void RoutedBase::notify()
{
    for (auto* poller : waiters)
        (void)poller->wake();
}

class RoutedUdp final : public lcp::UdpSocket, public RoutedBase
{
  public:
    RoutedUdp(Impl& impl, std::unique_ptr<lcp::UdpSocket> system)
        : impl(impl)
        , system(std::move(system))
    {
    }

    ~RoutedUdp() override
    {
        std::scoped_lock lock(stackMutex);
        drop();
    }

    const lcp::NetworkProvider& owner() const noexcept override { return impl.owner; }

    void split(const lcp::PollRequest& request, std::vector<lcp::PollRequest>& systemSide, bool& tunnel) const override
    {
        systemSide.push_back({ system.get(), request.tag, request.interest });
        tunnel = pcb != nullptr;
    }

    PollEvent tunnelReady(PollEvent interest) const override
    {
        auto ready = PollEvent::none;
        if ((interest & PollEvent::readable) != PollEvent::none && !queue.empty())
            ready = ready | PollEvent::readable;
        return ready;
    }

    auto bind(const lcp::SocketEndpoint& endpoint) -> lc::Expected<void, NetError> override
    {
        return system->bind(endpoint);
    }

    auto send_to(std::span<const std::byte> datagram, const lcp::SocketEndpoint& destination)
        -> lc::Expected<std::size_t, NetError> override
    {
        if (impl.viaTunnel(destination.address))
            return sendTunnel(datagram, destination);
        return system->send_to(datagram, destination);
    }

    auto receive_from(std::span<std::byte> buffer) -> lc::Expected<lcp::UdpReceiveResult, NetError> override
    {
        {
            std::scoped_lock lock(stackMutex);
            if (!queue.empty())
            {
                auto& datagram = queue.front();
                auto size      = std::min(buffer.size(), datagram.bytes.size());
                std::memcpy(buffer.data(), datagram.bytes.data(), size);
                lcp::UdpReceiveResult result;
                result.size   = size;
                result.source = datagram.source;
                queue.pop_front();
                return result;
            }
        }
        return system->receive_from(buffer);
    }

    auto connect(const lcp::SocketEndpoint& endpoint) -> lc::Expected<void, NetError> override
    {
        if (impl.viaTunnel(endpoint.address))
        {
            connectedTunnel = endpoint;
            std::scoped_lock lock(stackMutex);
            return ensurePcb() ? lc::Expected<void, NetError>{} : lc::Expected<void, NetError>{ lc::unexpected(NetError::no_buffers) };
        }
        return system->connect(endpoint);
    }

    auto send(std::span<const std::byte> datagram) -> lc::Expected<std::size_t, NetError> override
    {
        if (connectedTunnel)
            return sendTunnel(datagram, *connectedTunnel);
        return system->send(datagram);
    }

    auto set_boolean_option(lcp::SocketOption option, bool enabled) -> lc::Expected<void, NetError> override
    {
        return system->set_boolean_option(option, enabled);
    }
    auto set_shared_port_binding(bool enabled) -> lc::Expected<void, NetError> override
    {
        return system->set_shared_port_binding(enabled);
    }
    auto set_receive_buffer_size(std::size_t bytes) -> lc::Expected<void, NetError> override
    {
        return system->set_receive_buffer_size(bytes);
    }
    auto receive_buffer_size() -> lc::Expected<std::size_t, NetError> override { return system->receive_buffer_size(); }
    auto set_ipv4_ttl(std::uint8_t ttl) -> lc::Expected<void, NetError> override { return system->set_ipv4_ttl(ttl); }
    auto receive_traffic_class(bool enabled) -> lc::Expected<void, NetError> override
    {
        return system->receive_traffic_class(enabled);
    }
    auto local_endpoint() -> lc::Expected<lcp::SocketEndpoint, NetError> override { return system->local_endpoint(); }

    auto close() -> lc::Expected<void, NetError> override
    {
        {
            std::scoped_lock lock(stackMutex);
            drop();
        }
        return system->close();
    }

  private:
    struct Datagram
    {
        std::vector<std::uint8_t> bytes;
        lcp::SocketEndpoint source;
    };
    // A stalled reader can't take all memory.
    static constexpr std::size_t maxQueued = 512;

    Impl& impl;
    std::unique_ptr<lcp::UdpSocket> system;
    udp_pcb* pcb = nullptr; // under stackMutex
    std::deque<Datagram> queue;
    std::optional<lcp::SocketEndpoint> connectedTunnel;

    bool ensurePcb()
    {
        if (pcb)
            return true;
        pcb = udp_new();
        if (!pcb)
            return false;
        udp_bind(pcb, IP4_ADDR_ANY, 0);
        udp_recv(pcb, received, this);
        return true;
    }

    void drop()
    {
        if (!pcb)
            return;
        udp_recv(pcb, nullptr, nullptr);
        udp_remove(pcb);
        pcb = nullptr;
    }

    static void received(void* arg, udp_pcb*, pbuf* packet, const ip_addr_t* from, u16_t port)
    {
        auto* self = static_cast<RoutedUdp*>(arg);
        if (self->queue.size() < maxQueued)
        {
            Datagram datagram;
            datagram.bytes.resize(packet->tot_len);
            pbuf_copy_partial(packet, datagram.bytes.data(), packet->tot_len, 0);
            datagram.source = { fromLwip(from), port };
            self->queue.push_back(std::move(datagram));
            self->notify();
        }
        pbuf_free(packet);
    }

    auto sendTunnel(std::span<const std::byte> datagram, const lcp::SocketEndpoint& destination)
        -> lc::Expected<std::size_t, NetError>
    {
        if (datagram.size() > 0xffff - 28)
            return lc::unexpected(NetError::message_too_large);
        std::scoped_lock lock(stackMutex);
        if (!ensurePcb())
            return lc::unexpected(NetError::no_buffers);
        auto* buffer = pbuf_alloc(PBUF_TRANSPORT, static_cast<u16_t>(datagram.size()), PBUF_RAM);
        if (!buffer)
            return lc::unexpected(NetError::no_buffers);
        pbuf_take(buffer, datagram.data(), static_cast<u16_t>(datagram.size()));
        auto address = toLwip(destination.address);
        auto error   = udp_sendto(pcb, buffer, &address, destination.port);
        pbuf_free(buffer);
        if (error != ERR_OK)
            return lc::unexpected(fromLwipError(error));
        return datagram.size();
    }
};

class RoutedTcp final : public lcp::TcpSocket, public RoutedBase
{
  public:
    RoutedTcp(Impl& impl, std::unique_ptr<lcp::TcpSocket> system)
        : impl(impl)
        , system(std::move(system))
    {
    }

    ~RoutedTcp() override
    {
        std::scoped_lock lock(stackMutex);
        drop();
    }

    const lcp::NetworkProvider& owner() const noexcept override { return impl.owner; }

    void split(const lcp::PollRequest& request, std::vector<lcp::PollRequest>& systemSide, bool& tunnel) const override
    {
        tunnel = viaTunnel;
        if (!viaTunnel)
            systemSide.push_back({ system.get(), request.tag, request.interest });
    }

    PollEvent tunnelReady(PollEvent interest) const override
    {
        auto ready = PollEvent::none;
        bool over  = state == State::failed;
        if ((interest & PollEvent::readable) != PollEvent::none && (!received.empty() || peerClosed || over))
            ready = ready | PollEvent::readable;
        if ((interest & PollEvent::writable) != PollEvent::none
            && (over || (state == State::connected && pcb && tcp_sndbuf(pcb) > 0)))
            ready = ready | PollEvent::writable;
        return ready;
    }

    auto bind(const lcp::SocketEndpoint& endpoint) -> lc::Expected<void, NetError> override
    {
        return system->bind(endpoint);
    }

    auto connect(const lcp::SocketEndpoint& endpoint) -> lc::Expected<void, NetError> override
    {
        if (!impl.viaTunnel(endpoint.address))
            return system->connect(endpoint);
        std::scoped_lock lock(stackMutex);
        if (viaTunnel)
            return lc::unexpected(state == State::connected ? NetError::already_connected : NetError::would_block);
        viaTunnel = true;
        pcb       = tcp_new();
        if (!pcb)
            return lc::unexpected(NetError::resource_exhausted);
        tcp_arg(pcb, this);
        tcp_err(pcb, failed);
        tcp_recv(pcb, arrived);
        tcp_sent(pcb, sent);
        // Remote Play's control messages are small and want out at once.
        tcp_nagle_disable(pcb);
        peer       = endpoint;
        auto addr  = toLwip(endpoint.address);
        auto error = tcp_connect(pcb, &addr, endpoint.port, connected);
        if (error != ERR_OK)
        {
            drop();
            state   = State::failed;
            failure = fromLwipError(error);
            return lc::unexpected(failure);
        }
        state = State::connecting;
        return lc::unexpected(NetError::would_block);
    }

    auto complete_connect() -> lc::Expected<void, NetError> override
    {
        if (!viaTunnel)
            return system->complete_connect();
        std::scoped_lock lock(stackMutex);
        if (state == State::connected)
            return {};
        if (state == State::failed)
            return lc::unexpected(failure);
        return lc::unexpected(NetError::would_block);
    }

    auto send(std::span<const std::byte> data) -> lc::Expected<std::size_t, NetError> override
    {
        if (!viaTunnel)
            return system->send(data);
        std::scoped_lock lock(stackMutex);
        if (state == State::failed)
            return lc::unexpected(NetError::closed);
        if (state != State::connected || !pcb)
            return lc::unexpected(NetError::not_connected);
        auto size = std::min<std::size_t>(data.size(), tcp_sndbuf(pcb));
        if (size == 0)
            return lc::unexpected(NetError::would_block);
        auto error = tcp_write(pcb, data.data(), static_cast<u16_t>(std::min<std::size_t>(size, 0xffff)), TCP_WRITE_FLAG_COPY);
        if (error == ERR_MEM)
            return lc::unexpected(NetError::would_block);
        if (error != ERR_OK)
            return lc::unexpected(fromLwipError(error));
        tcp_output(pcb);
        return std::min<std::size_t>(size, 0xffff);
    }

    auto receive(std::span<std::byte> buffer) -> lc::Expected<std::size_t, NetError> override
    {
        if (!viaTunnel)
            return system->receive(buffer);
        std::scoped_lock lock(stackMutex);
        if (!received.empty())
        {
            auto size = std::min(buffer.size(), received.size());
            std::memcpy(buffer.data(), received.data(), size);
            received.erase(received.begin(), received.begin() + static_cast<long>(size));
            if (pcb)
                tcp_recved(pcb, static_cast<u16_t>(size));
            return size;
        }
        if (peerClosed || state == State::failed)
            return lc::unexpected(NetError::closed);
        return lc::unexpected(NetError::would_block);
    }

    auto local_endpoint() -> lc::Expected<lcp::SocketEndpoint, NetError> override
    {
        if (!viaTunnel)
            return system->local_endpoint();
        std::scoped_lock lock(stackMutex);
        if (!pcb)
            return lc::unexpected(NetError::not_connected);
        return lcp::SocketEndpoint{ lcp::IpAddress::from_ipv4_number(impl.address), pcb->local_port };
    }

    auto peer_endpoint() -> lc::Expected<lcp::SocketEndpoint, NetError> override
    {
        if (!viaTunnel)
            return system->peer_endpoint();
        return peer;
    }

    auto close() -> lc::Expected<void, NetError> override
    {
        {
            std::scoped_lock lock(stackMutex);
            drop();
        }
        return system->close();
    }

  private:
    enum class State
    {
        idle,
        connecting,
        connected,
        failed,
    };

    Impl& impl;
    std::unique_ptr<lcp::TcpSocket> system;
    // Under stackMutex.
    bool viaTunnel = false;
    tcp_pcb* pcb   = nullptr;
    State state    = State::idle;
    NetError failure = NetError::closed;
    std::vector<std::uint8_t> received;
    bool peerClosed = false;
    lcp::SocketEndpoint peer;

    void drop()
    {
        if (!pcb)
            return;
        tcp_arg(pcb, nullptr);
        tcp_err(pcb, nullptr);
        tcp_recv(pcb, nullptr);
        tcp_sent(pcb, nullptr);
        if (tcp_close(pcb) != ERR_OK)
            tcp_abort(pcb);
        pcb = nullptr;
    }

    static err_t connected(void* arg, tcp_pcb*, err_t)
    {
        auto* self  = static_cast<RoutedTcp*>(arg);
        self->state = State::connected;
        self->notify();
        return ERR_OK;
    }

    // lwIP has freed the pcb by now.
    static void failed(void* arg, err_t error)
    {
        auto* self = static_cast<RoutedTcp*>(arg);
        if (!self)
            return;
        self->pcb     = nullptr;
        self->failure = self->state == State::connecting && error == ERR_RST ? NetError::connection_refused
                                                                              : fromLwipError(error);
        self->state = State::failed;
        self->notify();
    }

    static err_t arrived(void* arg, tcp_pcb*, pbuf* data, err_t)
    {
        auto* self = static_cast<RoutedTcp*>(arg);
        if (!data)
            self->peerClosed = true;
        else
        {
            auto size = self->received.size();
            self->received.resize(size + data->tot_len);
            pbuf_copy_partial(data, self->received.data() + size, data->tot_len, 0);
            pbuf_free(data);
        }
        self->notify();
        return ERR_OK;
    }

    static err_t sent(void* arg, tcp_pcb*, u16_t)
    {
        static_cast<RoutedTcp*>(arg)->notify();
        return ERR_OK;
    }
};

// Listening stays on the system's network: nothing listens in the tunnel.
class RoutedListener final : public lcp::TcpListener, public RoutedBase
{
  public:
    RoutedListener(Impl& impl, std::unique_ptr<lcp::TcpListener> system)
        : impl(impl)
        , system(std::move(system))
    {
    }

    const lcp::NetworkProvider& owner() const noexcept override { return impl.owner; }

    void split(const lcp::PollRequest& request, std::vector<lcp::PollRequest>& systemSide, bool& tunnel) const override
    {
        systemSide.push_back({ system.get(), request.tag, request.interest });
        tunnel = false;
    }
    PollEvent tunnelReady(PollEvent) const override { return PollEvent::none; }

    auto bind(const lcp::SocketEndpoint& endpoint) -> lc::Expected<void, NetError> override
    {
        return system->bind(endpoint);
    }
    auto listen(int backlog) -> lc::Expected<void, NetError> override { return system->listen(backlog); }
    auto accept() -> lc::Expected<std::unique_ptr<lcp::TcpSocket>, NetError> override
    {
        auto accepted = system->accept();
        if (!accepted)
            return lc::unexpected(accepted.error());
        return std::unique_ptr<lcp::TcpSocket>(std::make_unique<RoutedTcp>(impl, std::move(*accepted)));
    }
    auto local_endpoint() -> lc::Expected<lcp::SocketEndpoint, NetError> override { return system->local_endpoint(); }
    auto close() -> lc::Expected<void, NetError> override { return system->close(); }

  private:
    Impl& impl;
    std::unique_ptr<lcp::TcpListener> system;
};

} // namespace

auto TunnelNetwork::Impl::Sockets::create_udp_socket(const lcp::IpAddress& family)
    -> lc::Expected<std::unique_ptr<lcp::UdpSocket>, NetError>
{
    auto system = impl.systemSockets.create_udp_socket(family);
    if (!system)
        return lc::unexpected(system.error());
    return std::unique_ptr<lcp::UdpSocket>(std::make_unique<RoutedUdp>(impl, std::move(*system)));
}

auto TunnelNetwork::Impl::Sockets::create_tcp_socket(const lcp::IpAddress& family)
    -> lc::Expected<std::unique_ptr<lcp::TcpSocket>, NetError>
{
    auto system = impl.systemSockets.create_tcp_socket(family);
    if (!system)
        return lc::unexpected(system.error());
    return std::unique_ptr<lcp::TcpSocket>(std::make_unique<RoutedTcp>(impl, std::move(*system)));
}

auto TunnelNetwork::Impl::Sockets::create_tcp_listener(const lcp::IpAddress& family)
    -> lc::Expected<std::unique_ptr<lcp::TcpListener>, NetError>
{
    auto system = impl.systemSockets.create_tcp_listener(family);
    if (!system)
        return lc::unexpected(system.error());
    return std::unique_ptr<lcp::TcpListener>(std::make_unique<RoutedListener>(impl, std::move(*system)));
}

auto TunnelNetwork::Impl::Pollers::create_poller() -> lc::Expected<std::unique_ptr<lcp::Poller>, NetError>
{
    auto system = impl.systemPollers.create_poller();
    if (!system)
        return lc::unexpected(system.error());
    return std::unique_ptr<lcp::Poller>(std::make_unique<RoutedPoller>(impl, std::move(*system)));
}

TunnelNetwork::TunnelNetwork(lcp::ThreadingProvider& threading, const lcp::ClockProvider& clock)
    : impl(std::make_unique<Impl>(*this, threading, clock))
{
    impl->timers = std::jthread([impl = impl.get()](std::stop_token stop) { impl->run(stop); });
}

TunnelNetwork::~TunnelNetwork() = default;

void TunnelNetwork::attach(modules::Tunnel* tunnel)
{
    if (tunnel)
        tunnel->setReceiver([impl = impl.get()](std::span<const std::uint8_t> packet) { impl->input(packet); });
    std::scoped_lock lock(stackMutex);
    if (impl->tunnel && impl->tunnel != tunnel)
        impl->tunnel->setReceiver({});
    impl->tunnel = tunnel;
}

std::vector<modules::TunnelRoute> TunnelNetwork::routes() const
{
    std::scoped_lock lock(impl->routeMutex);
    return impl->routes;
}

void TunnelNetwork::onRoutesChanged(std::function<void()> callback)
{
    std::scoped_lock lock(impl->callbackMutex);
    impl->routesChanged = std::move(callback);
}

bool TunnelNetwork::carries(const lcp::IpAddress& destination) const
{
    return impl->viaTunnel(destination);
}

lcp::SocketProvider& TunnelNetwork::sockets() noexcept
{
    return impl->sockets;
}

lcp::PollerProvider& TunnelNetwork::pollers() noexcept
{
    return impl->pollers;
}

lcp::DnsProvider& TunnelNetwork::dns() noexcept
{
    return impl->dnsProvider;
}

lcp::InterfacesProvider& TunnelNetwork::interfaces() noexcept
{
    return impl->interfacesProvider;
}

lcp::NetworkCapabilities TunnelNetwork::capabilities() const noexcept
{
    return impl->caps;
}

} // namespace chiharu::detail
