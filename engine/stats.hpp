// SPDX-License-Identifier: AGPL-3.0-only
//
// Where a stream's frames spend their time on this side. Each frame is
// stamped when it arrives; the decoder and presenter add what they saw,
// from their own threads, and the totals fold into one StreamStats a
// second, read by the UI and logged every few seconds.

#pragma once

#include "engine.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <optional>

namespace chiharu::detail
{

class Stats
{
  public:
    using Clock = std::chrono::steady_clock;

    // A video frame arrived from the console.
    void received(std::size_t bytes)
    {
        std::scoped_lock lock(mutex);
        bytesIn += bytes;
    }

    // A frame was lost on this side: no room to decode it, or decoded
    // and replaced by a newer one before it was drawn.
    void dropped()
    {
        std::scoped_lock lock(mutex);
        ++drops;
    }

    // Measured from arrival: the decoder's queue adds next to nothing, and
    // counting it shows what decoding really costs.
    void decoded(Clock::duration sinceArrival)
    {
        std::scoped_lock lock(mutex);
        ++decodedFrames;
        arrivalToDecoded += sinceArrival;
    }

    // Drawn: queued in the UI's frame, which reaches the screen at its
    // next refresh.
    void shown(Clock::duration sinceDecoded, Clock::duration sinceArrival)
    {
        std::scoped_lock lock(mutex);
        lastShown = Clock::now();
        ++shownFrames;
        decodedToShown += sinceDecoded;
        arrivalToShown += sinceArrival;
    }

    // The UI drew a frame, new picture or not.
    void uiFrame()
    {
        std::scoped_lock lock(mutex);
        auto now = Clock::now();
        if (lastUiFrame != Clock::time_point{})
            worstUiGap = std::max(worstUiGap, now - lastUiFrame);
        lastUiFrame = now;
        ++uiFrames;
    }

    void picture(std::uint32_t width, std::uint32_t height, std::uint32_t fps, bool hevc)
    {
        std::scoped_lock lock(mutex);
        latest.width  = width;
        latest.height = height;
        latest.fps    = fps;
        latest.hevc   = hevc;
    }

    // What the session measures of the network. The packet counts are
    // totals since the start.
    struct Link
    {
        std::optional<std::chrono::microseconds> roundTrip, roundTripMax, jitter;
        std::optional<std::uint64_t> received, lost;
    };

    // Whether read() will fold a new second: the caller can skip asking the
    // session for its figures otherwise.
    bool due()
    {
        std::scoped_lock lock(mutex);
        return Clock::now() - since >= std::chrono::seconds(1);
    }

    // The last full second; folds a new one when it is due, with the
    // session's figures, if it has any.
    StreamStats read(const Link& link)
    {
        std::scoped_lock lock(mutex);
        auto now = Clock::now();
        // Live: a stall shows at once, whatever the folded second says.
        // Under a quarter second is an ordinary gap between frames.
        auto stall = lastShown == Clock::time_point{} ? Clock::duration{} : now - lastShown;
        latest.stalled_ms
            = stall < std::chrono::milliseconds(250) ? 0 : std::chrono::duration<float, std::milli>(stall).count();
        if (now - since < std::chrono::seconds(1))
            return latest;

        auto seconds = std::chrono::duration<float>(now - since).count();
        auto ms      = [](Clock::duration total, int count) {
            return count ? std::chrono::duration<float, std::milli>(total).count() / count : 0.0f;
        };
        latest.fps_decoded        = decodedFrames / seconds;
        latest.fps_shown          = shownFrames / seconds;
        latest.fps_ui             = uiFrames / seconds;
        latest.ui_worst_ms        = std::chrono::duration<float, std::milli>(worstUiGap).count();
        latest.mbps               = bytesIn * 8 / seconds / 1e6f;
        latest.decode_ms          = ms(arrivalToDecoded, decodedFrames);
        latest.decoded_shown_ms   = ms(decodedToShown, shownFrames);
        latest.arrival_shown_ms   = ms(arrivalToShown, shownFrames);
        latest.dropped            = drops;

        auto toMs = [](std::optional<std::chrono::microseconds> time) -> std::optional<float> {
            if (!time)
                return std::nullopt;
            return time->count() / 1000.0f;
        };
        latest.round_trip_ms     = toMs(link.roundTrip);
        latest.round_trip_max_ms = toMs(link.roundTripMax);
        latest.jitter_ms         = toMs(link.jitter);
        latest.loss_percent.reset();
        if (link.received && link.lost)
        {
            // Over the second, from the totals.
            auto received = *link.received - std::min(*link.received, packetsReceived);
            auto lost     = *link.lost - std::min(*link.lost, packetsLost);
            if (packetsReceived || packetsLost)
                latest.loss_percent = received + lost ? 100.0f * lost / (received + lost) : 0.0f;
            packetsReceived = *link.received;
            packetsLost     = *link.lost;
        }

        if (++folds % 5 == 0)
            std::fprintf(stderr,
                "stats: %ux%u, %.1f/%.1f fps, ui %.1f fps (worst %.1f ms), %.1f Mbps, decode %.2f ms, "
                "decoded>shown %.2f ms, arrival>shown %.2f ms, %u dropped, rtt %.1f ms (max %.1f), jitter %.1f ms, "
                "loss %.1f %%, stalled %.0f ms\n",
                latest.width, latest.height, latest.fps_decoded, latest.fps_shown, latest.fps_ui, latest.ui_worst_ms,
                latest.mbps, latest.decode_ms, latest.decoded_shown_ms, latest.arrival_shown_ms, latest.dropped,
                latest.round_trip_ms.value_or(-1), latest.round_trip_max_ms.value_or(-1), latest.jitter_ms.value_or(-1),
                latest.loss_percent.value_or(-1), latest.stalled_ms);

        since         = now;
        bytesIn       = 0;
        drops         = 0;
        decodedFrames = shownFrames = uiFrames = 0;
        worstUiGap                       = {};
        arrivalToDecoded = decodedToShown = arrivalToShown = {};
        return latest;
    }

  private:
    std::mutex mutex;
    Clock::time_point since = Clock::now();
    StreamStats latest;
    int folds = 0;
    std::uint64_t bytesIn = 0;
    std::uint32_t drops   = 0;
    int decodedFrames = 0, shownFrames = 0, uiFrames = 0;
    Clock::time_point lastUiFrame;
    Clock::duration worstUiGap{};
    Clock::duration arrivalToDecoded{}, decodedToShown{}, arrivalToShown{};
    Clock::time_point lastShown;
    std::uint64_t packetsReceived = 0, packetsLost = 0; // the session's totals at the last fold
};

} // namespace chiharu::detail
