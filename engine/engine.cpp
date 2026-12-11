// SPDX-License-Identifier: AGPL-3.0-only

#include "engine.hpp"
#include "stores.hpp"
#include "stream.hpp"

#include <libchiaking/chiaki_ng.hpp>
#include <libchiaking/platform/crypto/libnx/provider.hpp>
#include <libchiaking/platform/curl/services.hpp>
#include <libchiaking/platform/runtime/random_provider.hpp>

#include <switch.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <thread>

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
        .id       = console.hardware_id().text(),
        .name     = console.name(),
        .host     = address ? address->text() : std::string{},
        .presence = toPresence(console.presence()),
        .paired   = console.is_paired(),
    };
}

class Watcher final : public lc::consoles::NetworkWatcher
{
  public:
    explicit Watcher(Engine::NetworkListener& listener)
        : listener(listener)
    {
    }

    void on_view(const lc::consoles::NetworkView& view) override
    {
        NetworkState state{ {}, view.network_available, false };
        for (const auto& console : view.nearby)
            state.consoles.push_back(toInfo(*console));
        listener(state);
    }

  private:
    Engine::NetworkListener& listener;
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
lc::play::PictureRequest picture(const Settings& settings)
{
    // As chiaki-ng suggests for each resolution.
    auto bitrate = settings.bitrate_kbps;
    if (bitrate == 0)
        bitrate = settings.height <= 360 ? 2000 : settings.height <= 540 ? 6000 : settings.height <= 720 ? 10000 : 15000;
    auto codec = settings.hevc ? lc::media::VideoCodec::h265 : lc::media::VideoCodec::h264;
    return lc::play::PictureRequest::create(settings.height, settings.fps, bitrate, codec)
        .value_or(lc::play::PictureRequest{});
}

} // namespace

// The core opens the system's random service (csrng) around every fill
// and closes it after. A homebrew app runs inside its loader's process, so
// a session left open when the app quits mid-fill outlives it; enough of
// those and csrng refuses everyone (0x615, out of sessions), which shows
// up as streams failing at "ctrl_startup" with nothing sent. Held open for
// the engine's life, the core's opens and closes only count references.
class RandomService
{
  public:
    RandomService()
    {
        Result result = csrngInitialize();
        held          = R_SUCCEEDED(result);
        if (!held)
            std::fprintf(stderr, "engine: csrng unavailable (%#x): streams will fail; restart hbmenu\n", result);
    }

    ~RandomService()
    {
        if (held)
            csrngExit();
    }

    RandomService(const RandomService&)            = delete;
    RandomService& operator=(const RandomService&) = delete;

  private:
    bool held;
};

struct Engine::Impl
{
    // Declaration order is construction order: the crypto provider borrows
    // random, and the core borrows the services and stores.
    RandomService randomService; // first in, last out
    lc::platform::SystemSecureRandom random;
    lc::platform::CurlPlatformServices services;
    detail::SavedConsoles consoleStore{ services.storage() };
    detail::SavedUsers userStore{ services.storage() };
    detail::MemoryDatacenterStore datacenterStore;
    std::optional<lc::ChiakiNg> core;

    std::optional<lc::platform::StopSource> searchStop;
    std::jthread searchThread;
    std::optional<lc::platform::StopSource> taskStop;
    std::jthread taskThread;
    std::unique_ptr<detail::Stream> stream;
    Settings settings;

    explicit Impl(const std::string& data_dir)
        : services(data_dir, "chiharu", "engine",
              std::make_unique<lc::platform::libnx::LibnxCryptoProvider>(random))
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
    stopStream();
    impl->stopTask();
    stopSearch();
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
    impl->settings = detail::readSettings(impl->services.storage()).value_or(Settings{});
    return std::unique_ptr<Engine>(new Engine(std::move(impl)));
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

void Engine::startSearch(NetworkListener listener)
{
    if (impl->searchThread.joinable())
        return;

    impl->searchStop.emplace();
    impl->searchThread = std::jthread([this, token = impl->searchStop->token(), listener = std::move(listener)]() mutable {
        Watcher watcher(listener);
        auto result = impl->core->consoles().find_on_my_network({}, watcher, token);
        if (!result)
            listener(NetworkState{ {}, false, true });
    });
}

void Engine::stopSearch()
{
    if (!impl->searchThread.joinable())
        return;
    impl->searchStop->request_stop();
    impl->searchThread.join();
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

    auto user    = impl->user();
    auto id      = lc::consoles::HardwareId::parse(console_id);
    auto console = id ? impl->core->consoles().find(*id) : nullptr;
    if (!user || !console)
    {
        listener(StreamEvent::not_paired);
        return;
    }

    // Stereo sound: what the Switch puts out, so nothing needs mixing down.
    lc::play::Preferences preferences;
    preferences.picture = picture(impl->settings);
    preferences.sound   = *lc::play::SoundRequest::create(lc::play::SoundRequest::stereo);
    auto stream         = std::make_unique<detail::Stream>(listener, impl->settings);
    auto started = impl->core->play().start_on_console(user, console, preferences, *stream, *stream);
    if (!started)
    {
        using Kind = lc::play::StartRefusal::Kind;
        auto kind  = started.error().kind();
        std::fprintf(stderr, "stream refused: kind %d\n", static_cast<int>(kind));
        listener(kind == Kind::not_paired ? StreamEvent::not_paired
                 : kind == Kind::console_unreachable ? StreamEvent::unreachable
                                                     : StreamEvent::failed);
        return;
    }
    stream->attach(std::move(*started));
    impl->stream = std::move(stream);
}

void Engine::stopStream(bool rest)
{
    if (impl->stream)
        impl->stream->end(rest);
    impl->stream.reset();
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

} // namespace chiharu
