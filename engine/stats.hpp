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

    void decoded(Clock::duration decoding, Clock::duration sinceArrival)
    {
        std::scoped_lock lock(mutex);
        ++decodedFrames;
        decodeTime += decoding;
        arrivalToDecoded += sinceArrival;
    }

    // Drawn: queued in the UI's frame, which reaches the screen at its
    // next refresh.
    void shown(Clock::duration sinceDecoded, Clock::duration sinceArrival)
    {
        std::scoped_lock lock(mutex);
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

    void picture(std::uint32_t width, std::uint32_t height)
    {
        std::scoped_lock lock(mutex);
        latest.width  = width;
        latest.height = height;
    }

    // Whether read() will fold a new second: the caller can skip asking the
    // session for its round trip otherwise.
    bool due()
    {
        std::scoped_lock lock(mutex);
        return Clock::now() - since >= std::chrono::seconds(1);
    }

    // The last full second; folds a new one when it is due. roundTrip comes
    // from the session, if measured.
    StreamStats read(std::optional<std::chrono::microseconds> roundTrip)
    {
        std::scoped_lock lock(mutex);
        auto now = Clock::now();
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
        latest.decode_ms          = ms(decodeTime, decodedFrames);
        latest.arrival_decoded_ms = ms(arrivalToDecoded, decodedFrames);
        latest.decoded_shown_ms   = ms(decodedToShown, shownFrames);
        latest.arrival_shown_ms   = ms(arrivalToShown, shownFrames);
        latest.dropped            = drops;
        if (roundTrip)
            latest.round_trip_ms = roundTrip->count() / 1000.0f;

        if (++folds % 5 == 0)
            std::fprintf(stderr,
                "stats: %ux%u, %.1f/%.1f fps, ui %.1f fps (worst %.1f ms), %.1f Mbps, decode %.2f ms, arrival>decoded %.2f ms, "
                "decoded>shown %.2f ms, arrival>shown %.2f ms, %u dropped, rtt %.1f ms\n",
                latest.width, latest.height, latest.fps_decoded, latest.fps_shown, latest.fps_ui, latest.ui_worst_ms,
                latest.mbps, latest.decode_ms,
                latest.arrival_decoded_ms, latest.decoded_shown_ms, latest.arrival_shown_ms, latest.dropped,
                latest.round_trip_ms);

        since         = now;
        bytesIn       = 0;
        drops         = 0;
        decodedFrames = shownFrames = uiFrames = 0;
        worstUiGap                       = {};
        decodeTime = arrivalToDecoded = decodedToShown = arrivalToShown = {};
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
    Clock::duration decodeTime{}, arrivalToDecoded{}, decodedToShown{}, arrivalToShown{};
};

} // namespace chiharu::detail
