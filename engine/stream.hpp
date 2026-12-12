// SPDX-License-Identifier: AGPL-3.0-only
//
// One play session: receives its media and events. It must outlive the
// session, so the session is ended and released before this is destroyed.

#pragma once

#include "audio.hpp"
#include "engine.hpp"
#include "input.hpp"
#include "stats.hpp"
#include "video_decoder.hpp"
#include "video_presenter.hpp"

#include <libchiaking/chiaki_ng.hpp>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

namespace chiharu::detail
{

namespace lc = libchiaking;

class Stream final : public lc::media::MediaSink, public lc::play::SessionEvents
{
  public:
    Stream(Engine::StreamListener listener, const Settings& settings, bool overInternet, bool throughTunnel);

    ~Stream() override
    {
        end(false);
    }

    // Ends the session, if not ended yet, and waits for it.
    void end(bool rest);

    void pauseInput(bool paused)
    {
        input.pause(paused);
    }

    void pressPs(std::chrono::milliseconds hold)
    {
        input.pressPs(hold);
    }

    StreamStats stats();

    std::chrono::steady_clock::time_point lastTouch() const
    {
        return input.lastTouch();
    }

    void attach(std::shared_ptr<lc::play::Session> session);

    // Whether the stream got as far as playing.
    bool played() const
    {
        return reachedPlaying;
    }

    using Started = lc::Expected<std::shared_ptr<lc::play::Session>, lc::play::StartRefusal>;
    using Start   = std::function<Started(const lc::platform::StopToken&)>;
    // Runs a start that may block (an internet one looks the console up on
    // PSN first) on a thread of its own, and attaches what it starts.
    // end() cancels it.
    void startLater(Start start);

    // The event a refused start ends with.
    static StreamEvent refused(const lc::play::StartRefusal& refusal);

    bool drawVideo(const VideoTarget& target)
    {
        return presenter.draw(target);
    }

    void on_stream_description(const lc::media::StreamDescription& description) override;
    lc::media::VideoResult on_video(const lc::media::VideoUnit& unit) override;
    void on_video_gap() override {}
    lc::media::AudioResult on_audio(const lc::media::AudioUnit& unit) override
    {
        return audio.play(unit);
    }
    void on_feedback(const lc::controllers::ControllerFeedback& feedback) override
    {
        input.feedback(feedback);
    }
    std::string_view decoder_name() const override
    {
        return "nvtegra";
    }

    void on_state(lc::play::SessionState state) override;
    void on_ended(const lc::play::Outcome& outcome) override;
    void on_connect_progress(const lc::play::ConnectProgress& progress) override;

  private:
    Engine::StreamListener listener;
    const bool overInternet;
    const bool throughTunnel;
    std::mutex mutex;
    std::shared_ptr<lc::play::Session> session; // set right after start; guarded by mutex
    std::atomic<bool> reachedPlaying = false;
    Stats statistics; // fed by the presenter and decoder: outlives both
    VideoPresenter presenter; // outlives the decoder, which feeds it
    VideoDecoder decoder;
    Audio audio;
    Input input;
    std::optional<lc::platform::StopSource> startStop;
    std::jthread starter; // last: joined first, by end()
};

} // namespace chiharu::detail
