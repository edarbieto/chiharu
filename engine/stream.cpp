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

Stream::Stream(Engine::StreamListener listener, const Settings& settings)
    : listener(std::move(listener))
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

void Stream::on_stream_description(const lc::media::StreamDescription& description)
{
    audio.describe(description.audio);
    if (description.picture)
        statistics.picture(description.picture->width, description.picture->height);
    if (description.picture)
        std::fprintf(stderr, "stream: %ux%u at %u fps, %u kbps, codec %d\n", description.picture->width,
            description.picture->height, description.picture->max_fps, description.picture->bitrate_kbps,
            static_cast<int>(description.picture->codec));
}

StreamStats Stream::stats()
{
    // Asked of the session only once a second, and outside the statistics'
    // lock, which the session's own thread also takes.
    std::optional<std::chrono::microseconds> roundTrip;
    if (statistics.due())
    {
        std::shared_ptr<lc::play::Session> live;
        {
            std::scoped_lock lock(mutex);
            live = session;
        }
        if (live)
            if (auto link = live->statistics().link; link.round_trip.present)
                roundTrip = std::chrono::microseconds(link.round_trip.smoothed_us);
    }
    return statistics.read(roundTrip);
}

lc::media::VideoResult Stream::on_video(const lc::media::VideoUnit& unit)
{
    return { decoder.submit(unit), 0 };
}

void Stream::on_state(lc::play::SessionState state)
{
    if (state == lc::play::SessionState::playing)
        listener(StreamEvent::playing);
}

void Stream::on_connect_progress(const lc::play::ConnectProgress& progress)
{
    listener(progress.step == lc::play::ConnectStep::waking_console ? StreamEvent::waking : StreamEvent::connecting);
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
