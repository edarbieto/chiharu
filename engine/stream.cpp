// SPDX-License-Identifier: AGPL-3.0-only

#include "stream.hpp"

#include <cstdio>

namespace chiharu::detail
{

namespace
{

StreamEvent toEvent(const lc::play::Outcome& outcome)
{
    using Ending = lc::play::Outcome::Ending;
    if (outcome.was_left())
        return StreamEvent::left;
    if (auto& quit = outcome.quit(); quit && quit->reason() == lc::play::ConsoleQuit::Reason::console_in_use)
        return StreamEvent::console_in_use;
    switch (outcome.ending())
    {
        case Ending::finished:
        case Ending::left:
            return StreamEvent::finished;
        case Ending::console_quit:
            return outcome.quit() && outcome.quit()->is_error() ? StreamEvent::failed : StreamEvent::finished;
        default:
            return StreamEvent::failed;
    }
}

} // namespace

Stream::Stream(Engine::StreamListener listener, const Settings& settings, bool overInternet, bool throughTunnel)
    : listener(std::move(listener))
    , overInternet(overInternet)
    , throughTunnel(throughTunnel)
    , presenter(statistics, settings.frame_pacing)
    , decoder([this](std::uint16_t frame, int error) {
        std::shared_ptr<lc::play::Session> live;
        {
            std::scoped_lock lock(mutex);
            live = session;
        }
        if (!live)
            return;
        // A decoded picture counts as shown: it is drawn at the next
        // screen refresh at the latest.
        if (error)
            live->video_rejected(frame, error);
        else
            (void)live->video_presented();
    }, [this](AVFrame* frame) { presenter.push(frame); }, statistics)
    , input(
          [this](const lc::controllers::ControllerState& state) {
              std::shared_ptr<lc::play::Session> live;
              {
                  std::scoped_lock lock(mutex);
                  live = session;
              }
              // Refused until the stream plays; the state is resent on the
              // next change.
              if (live)
                  (void)live->controllers().send(lc::controllers::SeatNumber{}, state);
          },
          [this] { this->listener(StreamEvent::menu_requested); }, settings)
{
}

void Stream::end(bool rest)
{
    input.pause(true); // the controller is the UI's again from now
    // A start still running would attach a session after this; it goes
    // first.
    if (starter.joinable())
    {
        startStop->request_stop();
        starter.join();
    }
    std::shared_ptr<lc::play::Session> live;
    {
        std::scoped_lock lock(mutex);
        live.swap(session);
    }
    if (live)
    {
        live->leave(rest ? lc::play::Leave::rest_console : lc::play::Leave::disconnect);
        live->wait_until_ended();
    }
}

void Stream::attach(std::shared_ptr<lc::play::Session> started)
{
    std::scoped_lock lock(mutex);
    session = std::move(started);
}

void Stream::startLater(Start start)
{
    startStop.emplace();
    starter = std::jthread([this, start = std::move(start), stop = startStop->token()] {
        auto started = start(stop);
        if (started)
            attach(std::move(*started));
        else if (!stop.stop_requested())
            listener(refused(started.error()));
    });
}

StreamEvent Stream::refused(const lc::play::StartRefusal& refusal)
{
    using Kind = lc::play::StartRefusal::Kind;
    std::fprintf(stderr, "stream refused: kind %d\n", static_cast<int>(refusal.kind()));
    switch (refusal.kind())
    {
        case Kind::not_paired:
            return StreamEvent::not_paired;
        case Kind::console_unreachable:
            return StreamEvent::unreachable;
        case Kind::needs_psn_sign_in:
        case Kind::sign_in_expired:
            return StreamEvent::sign_in_needed;
        case Kind::remote_play_disabled:
            return StreamEvent::remote_play_disabled;
        default:
            return StreamEvent::failed;
    }
}

void Stream::on_stream_description(const lc::media::StreamDescription& description)
{
    audio.describe(description.audio);
    if (description.picture)
        statistics.picture(description.picture->width, description.picture->height, description.picture->max_fps,
            description.picture->codec == lc::media::VideoCodec::h265);
    if (description.picture)
        std::fprintf(stderr, "stream: %ux%u at %u fps, %u kbps, codec %d\n", description.picture->width,
            description.picture->height, description.picture->max_fps, description.picture->bitrate_kbps,
            static_cast<int>(description.picture->codec));
}

StreamStats Stream::stats()
{
    // Asked of the session only once a second, and outside the statistics'
    // lock, which the session's own thread also takes.
    Stats::Link figures;
    if (statistics.due())
    {
        std::shared_ptr<lc::play::Session> live;
        {
            std::scoped_lock lock(mutex);
            live = session;
        }
        if (live)
        {
            using us  = std::chrono::microseconds;
            auto link = live->statistics().link;
            if (link.round_trip.present)
            {
                figures.roundTrip = us(link.round_trip.smoothed_us);
                if (link.round_trip.recent_max_us)
                    figures.roundTripMax = us(link.round_trip.recent_max_us);
            }
            if (link.reception.present)
            {
                figures.jitter   = us(link.reception.jitter_us);
                figures.received = link.reception.received;
                figures.lost     = link.reception.lost;
            }
        }
    }
    auto stats          = statistics.read(figures);
    stats.over_internet  = overInternet;
    stats.through_tunnel = throughTunnel;
    return stats;
}

lc::media::VideoResult Stream::on_video(const lc::media::VideoUnit& unit)
{
    return { decoder.submit(unit), 0 };
}

void Stream::on_state(lc::play::SessionState state)
{
    if (state == lc::play::SessionState::playing)
    {
        reachedPlaying = true;
        listener(StreamEvent::playing);
    }
}

void Stream::on_connect_progress(const lc::play::ConnectProgress& progress)
{
    using Step = lc::play::ConnectStep;
    switch (progress.step)
    {
        case Step::waking_console:
            listener(StreamEvent::waking);
            break;
        case Step::reaching_console:
        case Step::opening_stream_route:
            listener(StreamEvent::reaching);
            break;
        case Step::requesting_session:
        case Step::opening_control:
        case Step::measuring_connection:
        case Step::starting_stream:
            listener(StreamEvent::starting);
            break;
        default:
            listener(StreamEvent::connecting);
    }
}

void Stream::on_ended(const lc::play::Outcome& outcome)
{
    auto event = toEvent(outcome);
    if (event == StreamEvent::failed)
        std::fprintf(stderr, "stream ended: ending %d, cause %d, trace '%s'\n", static_cast<int>(outcome.ending()),
            outcome.cause() ? static_cast<int>(*outcome.cause()) : -1, outcome.trace().c_str());
    listener(event);
}

} // namespace chiharu::detail
