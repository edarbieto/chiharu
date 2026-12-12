// SPDX-License-Identifier: AGPL-3.0-only

#include "engine.hpp"
#include "platform.hpp"
#include "stores.hpp"
#include "stream.hpp"

#ifdef CHIHARU_TAILSCALE
#include <tailscale.hpp>
#endif

#include <libchiaking/chiaki_ng.hpp>
#include <libchiaking/platform/crypto/libnx/provider.hpp>
#include <libchiaking/platform/runtime/random_provider.hpp>

#include <curl/curl.h>
#include <switch.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <mutex>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <thread>
#include <utility>

namespace chiharu
{

namespace lc = libchiaking;

namespace
{

Presence toPresence(lc::consoles::Presence presence)
{
    switch (presence)
    {
        case lc::consoles::Presence::ready:
            return Presence::ready;
        case lc::consoles::Presence::rest_mode:
            return Presence::standby;
        case lc::consoles::Presence::not_nearby:
            return Presence::not_nearby;
        case lc::consoles::Presence::unknown:
            break;
    }
    return Presence::unknown;
}

ConsoleInfo toInfo(const lc::consoles::Console& console)
{
    auto address = console.last_address();
    return ConsoleInfo{
        .id         = console.hardware_id().text(),
        .name       = console.name(),
        .host       = address ? address->text() : std::string{},
        .generation = console.generation() == lc::consoles::Generation::ps5 ? Generation::ps5 : Generation::ps4,
        .presence   = toPresence(console.presence()),
        .paired     = console.is_paired(),
        .added_by_hand = false,
        .ping_ms       = std::nullopt,
    };
}

// The network round trip to a console: the time its network stack takes
// to answer a TCP connection to its Remote Play port, open (SYN-ACK) or,
// in rest mode, closed (reset). Nothing is sent over the connection. A
// search reply is no measure: the console's search service takes 100-200
// ms to answer one, where a stream measures 2 ms on the same network.
// Through the core's network, so a console reached through a tunnel is
// timed the same way.
std::optional<float> roundTrip(lc::platform::NetworkProvider& network, const std::string& host, Generation generation)
{
    namespace lcp = lc::platform;
    using namespace std::chrono_literals;
    auto address = lcp::parse_ip_address(host);
    if (!address)
        return std::nullopt;
    auto socket = network.sockets().create_tcp_socket(*address);
    auto poller = network.pollers().create_poller();
    if (!socket || !poller)
        return std::nullopt;

    auto start    = std::chrono::steady_clock::now();
    auto answered = [&](lcp::NetError error) { return error == lcp::NetError::connection_refused; };
    auto elapsed  = [&] { return std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count(); };
    auto sent     = (*socket)->connect({ *address, std::uint16_t(generation == Generation::ps5 ? 9295 : 997) });
    if (sent)
        return elapsed();
    if (answered(sent.error()))
        return elapsed();
    if (sent.error() != lcp::NetError::would_block)
        return std::nullopt;
    lcp::StopSource never;
    lcp::PollRequest request{ socket->get(), 0, lcp::PollEvent::writable };
    auto ready = (*poller)->wait(std::span(&request, 1), 1s, never.token());
    if (!ready || ready->ready.empty())
        return std::nullopt;
    // Accepted or refused, the console answered; anything else
    // (unreachable, timed out) is no answer.
    auto done = (*socket)->complete_connect();
    if (done || answered(done.error()))
        return elapsed();
    return std::nullopt;
}

// The search's view and the round trips measured meanwhile, merged into
// one NetworkState for the shell. The search and the pings run on threads
// of their own; both publish through here.
class NetworkReport final : public lc::consoles::NetworkWatcher
{
  public:
    NetworkReport(lc::consoles::KnownConsoles& known, std::vector<std::string> addresses,
        Engine::NetworkListener listener)
        : known(known)
        , addresses(std::move(addresses))
        , listener(std::move(listener))
    {
    }

    // The saved consoles, before the search has seen anything.
    void start()
    {
        std::scoped_lock lock(mutex);
        publish();
    }

    void on_view(const lc::consoles::NetworkView& view) override
    {
        std::scoped_lock lock(mutex);
        nearby    = view.nearby;
        available = view.network_available;
        seen      = true;
        publish();
    }

    void failed()
    {
        std::scoped_lock lock(mutex);
        listener(NetworkState{ {}, {}, false, true });
    }

    std::vector<std::shared_ptr<lc::consoles::Console>> nearbyNow()
    {
        std::scoped_lock lock(mutex);
        return nearby;
    }

    // Long enough that the consoles at home have answered: from now on,
    // a paired console that hasn't is away.
    void settled()
    {
        std::scoped_lock lock(mutex);
        awayKnown = true;
        if (seen)
            publish();
    }

    void pinged(const std::string& id, std::optional<float> ms)
    {
        std::scoped_lock lock(mutex);
        if (ms)
            pings[id] = *ms;
        else
            pings.erase(id);
        if (seen)
            publish();
    }

  private:
    void publish()
    {
        NetworkState state{ {}, {}, available, false };
        if (!seen) // no view yet: only the saved consoles are known
            state.network_available = true;
        auto handAdded = [&](const std::string& host) { return std::ranges::contains(addresses, host); };
        auto shown     = [&](const std::string& id) {
            return std::ranges::any_of(state.consoles, [&](const auto& c) { return c.id == id; });
        };
        for (const auto& console : nearby)
        {
            auto info          = toInfo(*console);
            info.added_by_hand = handAdded(info.host);
            if (auto ping = pings.find(info.id); ping != pings.end())
                info.ping_ms = ping->second;
            state.consoles.push_back(std::move(info));
        }
        // Paired consoles that don't answer here can still be played
        // through PSN. Until the ones at home have had time to answer,
        // they are listed as not heard from yet.
        for (const auto& console : known.everything())
            if (console->is_paired() && !shown(console->hardware_id().text()))
            {
                auto info          = toInfo(*console);
                info.presence      = awayKnown ? Presence::not_nearby : Presence::unknown;
                info.added_by_hand = handAdded(info.host);
                state.consoles.push_back(std::move(info));
            }
        for (const auto& address : addresses)
            if (std::ranges::none_of(state.consoles, [&](const auto& c) { return c.host == address && c.presence != Presence::not_nearby; }))
                state.silent_addresses.push_back(address);
        listener(state);
    }

    lc::consoles::KnownConsoles& known;
    const std::vector<std::string> addresses;
    Engine::NetworkListener listener;
    std::mutex mutex; // also keeps the listener's calls apart
    std::vector<std::shared_ptr<lc::consoles::Console>> nearby;
    std::map<std::string, float> pings;
    bool available = false;
    bool seen      = false; // a view has come
    bool awayKnown = false;
};

// PSN wants a UUID (version 4) per authorisation request.
std::string correlationId(lc::platform::SecureRandomProvider& random)
{
    std::array<std::byte, 16> bytes{};
    if (!random.fill_bytes(bytes))
        return {}; // the core refuses an empty id with invalid_request
    bytes[6] = (bytes[6] & std::byte{ 0x0f }) | std::byte{ 0x40 };
    bytes[8] = (bytes[8] & std::byte{ 0x3f }) | std::byte{ 0x80 };

    static constexpr char digits[] = "0123456789abcdef";
    std::string text;
    for (std::size_t i = 0; i < bytes.size(); ++i)
    {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            text += '-';
        text += digits[std::to_integer<unsigned>(bytes[i]) >> 4];
        text += digits[std::to_integer<unsigned>(bytes[i]) & 0xf];
    }
    return text;
}

SignInError toSignInError(const lc::users::SignInError& error)
{
    using Kind = lc::users::SignInErrorKind;
    // stderr reaches nxlink in debug builds; step and cause are fixed
    // strings, never secrets.
    std::fprintf(stderr, "sign-in failed: kind %d, http %u, step '%.*s', cause '%.*s'\n",
        static_cast<int>(error.kind()), static_cast<unsigned>(error.http_status()),
        static_cast<int>(error.step().size()), error.step().data(),
        static_cast<int>(error.cause().size()), error.cause().data());
    switch (error.kind())
    {
        case Kind::cancelled:
            return SignInError::cancelled;
        case Kind::declined:
            return SignInError::declined;
        case Kind::expired:
            return SignInError::expired;
        case Kind::transport:
        case Kind::unavailable:
        case Kind::rate_limited:
            return SignInError::network;
        default:
            return SignInError::failed;
    }
}

PairError toPairError(const lc::consoles::PairingFailure& failure)
{
    using Reason = lc::consoles::PairingFailure::Reason;
    std::fprintf(stderr, "pairing failed: reason %d, http %u, ps reason %u\n", static_cast<int>(failure.reason),
        static_cast<unsigned>(failure.http_status.value_or(0)), static_cast<unsigned>(failure.ps_reason.value_or(0)));
    switch (failure.reason)
    {
        case Reason::refused:
            return PairError::refused;
        case Reason::unreachable:
        case Reason::address_not_for_generation:
            return PairError::unreachable;
        case Reason::timed_out:
            return PairError::timed_out;
        case Reason::cancelled:
            return PairError::cancelled;
        case Reason::not_saved:
            return PairError::not_saved;
        default:
            return PairError::failed;
    }
}

// Settings that don't make a valid request (a hand-edited file, say) fall
// back to the core's default: 720p, 60 fps, 10 Mbps, H.264.
lc::play::PictureRequest picture(const Settings& settings, bool away)
{
    auto height  = away ? settings.away_height : settings.height;
    auto bitrate = away ? settings.away_bitrate_kbps : settings.bitrate_kbps;
    // As chiaki-ng suggests for each resolution.
    if (bitrate == 0)
        bitrate = height <= 360 ? 2000 : height <= 540 ? 6000 : height <= 720 ? 10000 : 15000;
    auto codec = settings.hevc ? lc::media::VideoCodec::h265 : lc::media::VideoCodec::h264;
    return lc::play::PictureRequest::create(height, settings.fps, bitrate, codec).value_or(lc::play::PictureRequest{});
}

} // namespace

// curl's TLS backend for libnx opens the csrng and ssl services in
// curl_global_init, which the core runs once, and closes them only in
// curl_global_cleanup, which nothing ran. A homebrew app runs inside its
// loader's process, so every run left a csrng session behind until csrng
// refused everyone (0x615): streams then failed at "ctrl_startup" with
// nothing sent. Cleaned up last, once the core is gone; a no-op if curl
// was never set up.
class CurlCleanup
{
  public:
    CurlCleanup() = default;

    ~CurlCleanup()
    {
        curl_global_cleanup();
    }

    CurlCleanup(const CurlCleanup&)            = delete;
    CurlCleanup& operator=(const CurlCleanup&) = delete;
};

struct Engine::Impl
{
    // Declaration order is construction order: the crypto provider borrows
    // random, and the core borrows the services and stores.
    CurlCleanup curlCleanup; // first in, last out
    lc::platform::SystemSecureRandom random;
    detail::Platform services;
    detail::SavedConsoles consoleStore{ services.storage() };
    detail::SavedUsers userStore{ services.storage() };
    detail::MemoryDatacenterStore datacenterStore;
    std::optional<lc::ChiakiNg> core;

    // The search service: its own thread starts and stops the search, so
    // no caller waits for the search's threads to finish.
    std::mutex serviceMutex;
    std::condition_variable_any serviceWake;
    bool restartWanted = false; // guarded by serviceMutex
    bool deliverWanted = false; // guarded by serviceMutex
    std::jthread searchService;

    std::mutex listenerMutex; // also keeps the listener's calls apart
    Engine::NetworkListener listener;
    std::optional<NetworkState> lastState; // guarded by listenerMutex

    mutable std::mutex reportMutex;
    std::shared_ptr<NetworkReport> report; // guarded by reportMutex; the current search's
    std::optional<lc::platform::StopSource> searchStop;
    std::jthread searchThread;
    std::jthread pingThread;
    mutable std::mutex addressMutex;
    std::vector<std::string> addresses; // guarded by addressMutex
    std::optional<lc::platform::StopSource> taskStop;
    std::jthread taskThread;
    std::unique_ptr<detail::Stream> stream;
    std::atomic<bool> streaming = false; // read by the ping thread
    // A stream left while still connecting, ending on a thread of its own:
    // an internet start can take a while to give up, and the UI mustn't
    // wait. Destroyed on the engine's caller's thread once ended, as its
    // video presenter shares the renderer's queue.
    std::unique_ptr<detail::Stream> ending;
    std::jthread endingThread;
    std::atomic<bool> ended = false;

#ifdef CHIHARU_TAILSCALE
    // Last in the struct, so it stops before curl is cleaned up.
    std::mutex tailscaleMutex;
    TailscaleStatus tailscaleStatus;         // guarded by tailscaleMutex
    Engine::TailscaleListener tailscaleListener; // guarded by tailscaleMutex
    std::unique_ptr<tailscale::Client> tailscale;
    std::jthread tailscaleLeaving; // signing out talks to the server; the UI doesn't wait

    void tailscaleChanged(const tailscale::Status& status)
    {
        TailscaleStatus copy;
        copy.state     = static_cast<TailscaleStatus::State>(status.state);
        copy.login_url = status.auth_url;
        copy.error     = status.error;
        copy.address   = status.address;
        std::string routes;
        for (const auto& route : status.routes)
        {
            copy.routes.push_back(route.text());
            routes += " " + route.text();
        }
        std::printf("tailscale: state %d %s peers %d routes%s %s\n", static_cast<int>(status.state),
            status.address.c_str(), status.peers, routes.c_str(), status.error.c_str());
        std::scoped_lock lock(tailscaleMutex);
        tailscaleStatus = copy;
        if (tailscaleListener)
            tailscaleListener(copy);
    }

    void stopTailscale()
    {
        services.network().attach(nullptr);
        tailscaleLeaving = {};
        tailscale.reset();
    }

    void startTailscale(const tailscale::Identity& identity)
    {
        tailscaleLeaving = {};
        tailscale::Options options;
        options.identity      = identity;
        options.save_identity = [this](const tailscale::Identity& saved) {
            detail::TailscaleKeys keys;
            if (!saved.empty())
                keys = { tailscale::hexKey(saved.machine), tailscale::hexKey(saved.node) };
            if (!detail::writeTailscale(services.storage(), keys))
                std::printf("tailscale: keys not saved\n");
        };
        options.status_changed = [this](const tailscale::Status& status) { tailscaleChanged(status); };
        tailscale = std::make_unique<tailscale::Client>(std::move(options));
        services.network().attach(tailscale.get());
    }


#endif

    // False while the last stream is still ending.
    bool collectEnded(bool wait)
    {
        if (!endingThread.joinable())
            return true;
        if (!wait && !ended)
            return false;
        endingThread.join();
        ending.reset();
        return true;
    }
    Settings settings;

    explicit Impl(const std::string& data_dir)
        : services(data_dir, std::make_unique<lc::platform::libnx::LibnxCryptoProvider>(random))
    {
    }

    // The account Chiharu plays as: the first one signed in to PSN.
    std::shared_ptr<lc::users::PsUser> user()
    {
        for (auto& user : core->users().everyone())
            if (user->has_psn_account())
                return user;
        return nullptr;
    }

    template <class Work>
    void runTask(Work work)
    {
        stopTask();
        taskStop.emplace();
        taskThread = std::jthread([token = taskStop->token(), work = std::move(work)]() mutable { work(token); });
    }

    void stopTask()
    {
        if (!taskThread.joinable())
            return;
        taskStop->request_stop();
        taskThread.join();
    }
};

Engine::Engine(std::unique_ptr<Impl> impl)
    : impl(std::move(impl))
{
}

Engine::~Engine()
{
#ifdef CHIHARU_TUNNEL
    impl->services.network().onRoutesChanged({});
#endif
#ifdef CHIHARU_TAILSCALE
    impl->stopTailscale();
#endif
    stopStream();
    impl->collectEnded(true);
    impl->stopTask();
    impl->searchService = {}; // stops the search
}

std::expected<std::unique_ptr<Engine>, Engine::OpenError> Engine::open(const std::string& data_dir)
{
    std::error_code error;
    std::filesystem::create_directories(data_dir, error);
    if (error)
        return std::unexpected(OpenError::storage);

    auto impl   = std::make_unique<Impl>(data_dir);
    auto opened = lc::ChiakiNg::open(impl->services.factory(),
        lc::ChiakiNg::Stores{
            .credentials = impl->userStore,
            .consoles    = impl->consoleStore,
            .datacenters = impl->datacenterStore,
            .devices     = nullptr,
            .records     = impl->services.storage(),
        });
    if (!opened)
        return std::unexpected(opened.error() == lc::ChiakiNg::Missing::crypto ? OpenError::no_crypto
                                                                               : OpenError::no_http);
    impl->core.emplace(std::move(*opened));

    // Nothing is sent to PSN here: saved tokens are renewed when used.
    if (!impl->core->users().welcome_back() || !impl->core->consoles().remember_saved())
        return std::unexpected(OpenError::storage);
    // Unreadable settings aren't worth refusing to start over: defaults.
    impl->settings  = detail::readSettings(impl->services.storage()).value_or(Settings{});
    impl->addresses = detail::readAddresses(impl->services.storage()).value_or(std::vector<std::string>{});
    auto engine = std::unique_ptr<Engine>(new Engine(std::move(impl)));
    engine->impl->searchService = std::jthread([raw = engine.get()](std::stop_token stop) { raw->serveSearch(stop); });
#ifdef CHIHARU_TUNNEL
    // Consoles routed through the tunnel one by one are searched for by
    // address, as if added by hand.
    engine->impl->services.network().onRoutesChanged([raw = engine.get()] { raw->restartSearch(); });
#endif
#ifdef CHIHARU_TAILSCALE
    // Signed in before: back on the tailnet without asking.
    if (auto keys = detail::readTailscale(engine->impl->services.storage()); keys && !keys->node.empty())
    {
        tailscale::Identity identity;
        if (tailscale::keyFromHex(keys->machine, identity.machine) && tailscale::keyFromHex(keys->node, identity.node))
            engine->impl->startTailscale(identity);
    }
#endif
    return engine;
}

Settings Engine::settings() const
{
    return impl->settings;
}

bool Engine::saveSettings(const Settings& settings)
{
    impl->settings = settings;
    return detail::writeSettings(impl->services.storage(), settings);
}

void Engine::watchNetwork(NetworkListener listener)
{
    {
        std::scoped_lock lock(impl->listenerMutex);
        impl->listener = std::move(listener);
        if (!impl->listener)
            return;
    }
    std::scoped_lock lock(impl->serviceMutex);
    impl->deliverWanted = true;
    impl->serviceWake.notify_all();
}

void Engine::refreshSearch()
{
    restartSearch();
}

void Engine::restartSearch()
{
    std::scoped_lock lock(impl->serviceMutex);
    impl->restartWanted = true;
    impl->serviceWake.notify_all();
}

void Engine::serveSearch(std::stop_token stop)
{
    startSearch();
    for (;;)
    {
        bool restart = false, deliver = false;
        {
            std::unique_lock lock(impl->serviceMutex);
            impl->serviceWake.wait(lock, stop, [&] { return impl->restartWanted || impl->deliverWanted; });
            if (stop.stop_requested())
                break;
            restart = std::exchange(impl->restartWanted, false);
            deliver = std::exchange(impl->deliverWanted, false);
        }
        if (restart)
        {
            stopSearch();
            startSearch();
        }
        // A new listener gets what is known now (a restart has just told
        // it the saved consoles anyway).
        else if (deliver)
        {
            std::scoped_lock lock(impl->listenerMutex);
            if (impl->listener && impl->lastState)
                impl->listener(*impl->lastState);
        }
    }
    stopSearch();
}

void Engine::startSearch()
{
    auto addresses = this->addresses();
    std::vector<std::string> cidrs;
    for (const auto& address : addresses)
        cidrs.push_back(address + "/32");
#ifdef CHIHARU_TUNNEL
    for (const auto& route : impl->services.network().routes())
        if (route.bits == 32)
            cidrs.push_back(lc::platform::to_string(lc::platform::IpAddress::from_ipv4_number(route.address)) + "/32");
#endif
    // Saved addresses were checked when added; a bad file only loses them.
    auto ranges = lc::consoles::SearchRanges::parse(cidrs, true).value_or(lc::consoles::SearchRanges{});

    auto report = std::make_shared<NetworkReport>(impl->core->consoles(), std::move(addresses),
        [impl = impl.get()](const NetworkState& state) {
            std::scoped_lock lock(impl->listenerMutex);
            impl->lastState = state;
            if (impl->listener)
                impl->listener(state);
        });
    {
        std::scoped_lock lock(impl->reportMutex);
        impl->report = report;
    }
    report->start();
    impl->searchStop.emplace();
    impl->searchThread = std::jthread([this, report, ranges = std::move(ranges), token = impl->searchStop->token()] {
        if (!impl->core->consoles().find_on_my_network(ranges, *report, token))
            report->failed();
    });

    // Each console nearby is timed every few seconds. Not while streaming:
    // nothing extra on the network then.
    impl->pingThread = std::jthread([this, report, token = impl->searchStop->token()] {
        using namespace std::chrono_literals;
        constexpr auto interval = 5s;
        constexpr auto step     = 100ms;
        auto pause              = 2s; // the consoles at home answer meanwhile
        bool settled            = false;
        while (!token.stop_requested())
        {
            for (auto waited = 0ms; waited < pause && !token.stop_requested(); waited += step)
                std::this_thread::sleep_for(step);
            pause = interval;
            if (!std::exchange(settled, true))
                report->settled();
            if (impl->streaming)
                continue;
            for (const auto& console : report->nearbyNow())
            {
                if (token.stop_requested() || impl->streaming)
                    break;
                auto info = toInfo(*console);
                if (!info.host.empty())
                    report->pinged(info.id, roundTrip(impl->services.network(), info.host, info.generation));
            }
        }
    });
}

void Engine::stopSearch()
{
    if (!impl->searchThread.joinable())
        return;
    impl->searchStop->request_stop();
    impl->searchThread.join();
    impl->pingThread.join();
}

std::vector<std::string> Engine::addresses() const
{
    std::scoped_lock lock(impl->addressMutex);
    return impl->addresses;
}

std::expected<void, AddressError> Engine::addAddress(const std::string& address)
{
    // A /32 the core accepts is an ordinary IPv4 unicast address; the
    // text it gives back is the address in its plain form.
    auto subnet = lc::consoles::Subnet::parse(address + "/32");
    if (!subnet)
        return std::unexpected(AddressError::invalid);
    auto plain = lc::platform::to_string(subnet->network());
    {
        std::scoped_lock lock(impl->addressMutex);
        if (std::ranges::contains(impl->addresses, plain))
            return {};
        if (impl->addresses.size() >= lc::consoles::SearchRanges::subnet_limit)
            return std::unexpected(AddressError::too_many);
        impl->addresses.push_back(plain);
        if (!detail::writeAddresses(impl->services.storage(), impl->addresses))
        {
            impl->addresses.pop_back();
            return std::unexpected(AddressError::not_saved);
        }
    }
    restartSearch();
    return {};
}

bool Engine::removeAddress(const std::string& address)
{
    {
        std::scoped_lock lock(impl->addressMutex);
        auto before = impl->addresses;
        std::erase(impl->addresses, address);
        if (!detail::writeAddresses(impl->services.storage(), impl->addresses))
        {
            impl->addresses = std::move(before);
            return false;
        }
    }
    restartSearch();
    return true;
}


std::optional<std::string> Engine::account() const
{
    auto user = impl->user();
    if (!user)
        return std::nullopt;
    return user->online_id();
}

void Engine::signOut()
{
    if (auto user = impl->user())
        (void)impl->core->sign_out(user->account_id());
}

void Engine::startSignIn(SignInProgress progress, SignInDone done)
{
    impl->runTask([this, progress = std::move(progress), done = std::move(done)](const lc::platform::StopToken& stop) {
        auto device = lc::users::DeviceId::generate(impl->random);
        if (!device)
        {
            done(std::unexpected(SignInError::failed));
            return;
        }

        auto observer = [&progress](const lc::users::QrSignInState& state) {
            switch (state.step())
            {
                case lc::users::QrSignInStep::preparing:
                    progress({ SignInStep::preparing, {}, {} });
                    break;
                case lc::users::QrSignInStep::awaiting_approval:
                    progress({ SignInStep::awaiting_approval, std::string{ state.approval_url() },
                        std::string{ state.user_code() } });
                    break;
                case lc::users::QrSignInStep::signing_in:
                    progress({ SignInStep::signing_in, {}, {} });
                    break;
                case lc::users::QrSignInStep::signed_in:
                case lc::users::QrSignInStep::failed:
                    break; // reported through done
            }
        };

        auto user = impl->core->users().sign_in_with_qr(*device, correlationId(impl->random), stop, observer,
            lc::users::QrSignInOptions{}.device_name("Chiharu"));
        if (!user)
            done(std::unexpected(toSignInError(user.error())));
        else
            done((*user)->online_id());
    });
}

void Engine::startPairing(const std::string& console_id, const std::string& pin, PairDone done)
{
    impl->runTask([this, console_id, pin, done = std::move(done)](const lc::platform::StopToken& stop) {
        auto parsed = lc::consoles::PairingPin::parse(pin);
        if (!parsed)
        {
            done(std::unexpected(PairError::bad_pin));
            return;
        }
        auto user = impl->user();
        if (!user)
        {
            done(std::unexpected(PairError::not_signed_in));
            return;
        }
        auto id      = lc::consoles::HardwareId::parse(console_id);
        auto console = id ? impl->core->consoles().find(*id) : nullptr;
        if (!console)
        {
            done(std::unexpected(PairError::unknown_console));
            return;
        }

        auto paired = impl->core->consoles().pair_at_home(*user, *console, std::move(*parsed), stop);
        if (!paired)
            done(std::unexpected(toPairError(paired.error())));
        else
            done(toInfo(**paired));
    });
}

void Engine::cancelTask()
{
    impl->stopTask();
}

void Engine::startStream(const std::string& console_id, StreamListener listener)
{
    stopStream();
    if (!impl->collectEnded(false))
    {
        listener(StreamEvent::busy);
        return;
    }

    auto user    = impl->user();
    auto id      = lc::consoles::HardwareId::parse(console_id);
    auto console = id ? impl->core->consoles().find(*id) : nullptr;
    if (!user || !console)
    {
        listener(StreamEvent::not_paired);
        return;
    }
    // The same rule the list shows (overInternet): paired, and not among
    // the consoles answering here.
    bool nearby = false;
    std::shared_ptr<NetworkReport> report;
    {
        std::scoped_lock lock(impl->reportMutex);
        report = impl->report;
    }
    if (report)
        for (const auto& found : report->nearbyNow())
            nearby = nearby || found == console;

    // Nearby through the tunnel is still away from home: the console's
    // upload and the network in between are the same as through PSN.
    bool tunnel = false;
#ifdef CHIHARU_TUNNEL
    if (nearby)
        if (auto address = lc::platform::parse_ip_address(toInfo(*console).host))
            tunnel = impl->services.network().carries(*address);
#endif

    // Stereo sound: what the Switch puts out, so nothing needs mixing down.
    lc::play::Preferences preferences;
    preferences.picture = picture(impl->settings, !nearby || tunnel);
    preferences.sound   = *lc::play::SoundRequest::create(lc::play::SoundRequest::stereo);
    auto stream         = std::make_unique<detail::Stream>(listener, impl->settings, !nearby, tunnel);
    if (nearby)
    {
        auto started = impl->core->play().start_on_console(user, console, preferences, *stream, *stream);
        if (!started)
        {
            listener(detail::Stream::refused(started.error()));
            return;
        }
        stream->attach(std::move(*started));
    }
    else
    {
        // Looking the console up on PSN takes a while: not on the caller's
        // thread.
        stream->startLater([this, user, console, preferences, &sink = *stream](const lc::platform::StopToken& stop) {
            return impl->core->play().start_over_internet(user, console, preferences, sink, sink, stop);
        });
    }
    impl->stream    = std::move(stream);
    impl->streaming = true;
}

void Engine::stopStream(bool rest)
{
    impl->streaming = false;
    if (!impl->stream)
        return;
    // A stream that played ends quickly: here, as always. One still
    // connecting may not.
    if (impl->stream->played())
    {
        impl->stream->end(rest);
        impl->stream.reset();
        return;
    }
    impl->collectEnded(true); // an earlier one, rarely still ending
    impl->ending = std::move(impl->stream);
    impl->ended  = false;
    impl->endingThread = std::jthread([this, rest] {
        impl->ending->end(rest);
        impl->ended = true;
    });
}

void Engine::pressPs(bool held)
{
    // A held PS needs about a second on a PS5 before it counts as held.
    using namespace std::chrono_literals;
    if (impl->stream)
        impl->stream->pressPs(held ? 1200ms : 100ms);
}

std::chrono::steady_clock::time_point Engine::lastTouch() const
{
    return impl->stream ? impl->stream->lastTouch() : std::chrono::steady_clock::time_point{};
}

std::optional<StreamStats> Engine::streamStats()
{
    if (!impl->stream)
        return std::nullopt;
    return impl->stream->stats();
}

void Engine::pauseInput(bool paused)
{
    if (impl->stream)
        impl->stream->pauseInput(paused);
}

bool Engine::drawVideo(const VideoTarget& target)
{
    return impl->stream && impl->stream->drawVideo(target);
}

bool Engine::hasTailscale()
{
#ifdef CHIHARU_TAILSCALE
    return true;
#else
    return false;
#endif
}

void Engine::watchTailscale(TailscaleListener listener)
{
#ifdef CHIHARU_TAILSCALE
    std::scoped_lock lock(impl->tailscaleMutex);
    impl->tailscaleListener = std::move(listener);
    if (impl->tailscaleListener)
        impl->tailscaleListener(impl->tailscaleStatus);
#else
    if (listener)
        listener(TailscaleStatus{});
#endif
}

void Engine::tailscaleSignIn()
{
#ifdef CHIHARU_TAILSCALE
    if (impl->tailscale)
        return;
    // (A sign-out still talking to the server would forget the new keys
    // after they are saved: startTailscale waits for it.)
    impl->startTailscale({});
#endif
}

void Engine::tailscaleSignOut()
{
#ifdef CHIHARU_TAILSCALE
    if (!impl->tailscale)
        return;
    impl->services.network().attach(nullptr);
    impl->tailscaleLeaving = std::jthread([client = std::move(impl->tailscale)] { client->logout(); });
    impl->tailscaleChanged({});
#endif
}

} // namespace chiharu
