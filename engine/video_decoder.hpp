// SPDX-License-Identifier: AGPL-3.0-only
//
// Hardware video decode (ffmpeg with the nvtegra hwaccel) on its own thread.
// The session hands frames over without waiting: a short queue sits in
// between, and a frame that finds it full is dropped, so the console sends
// a keyframe instead of the stream falling behind.

#pragma once

#include "stats.hpp"

#include <libchiaking/chiaki_ng.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

struct AVFrame;

namespace chiharu::detail
{

class VideoDecoder
{
  public:
    // Told on the decoder thread how each picture frame went: error is 0
    // when it decoded, an ffmpeg error code otherwise.
    using Decoded = std::function<void(std::uint16_t frame, int error)>;

    // Given each decoded picture on the decoder thread, to take over.
    using Picture = std::function<void(AVFrame*)>;

    VideoDecoder(Decoded decoded, Picture picture, Stats& stats);
    ~VideoDecoder();

    VideoDecoder(const VideoDecoder&)            = delete;
    VideoDecoder& operator=(const VideoDecoder&) = delete;

    // Never blocks: called on the session's thread for every frame.
    libchiaking::media::VideoVerdict submit(const libchiaking::media::VideoUnit& unit);

  private:
    struct Packet
    {
        std::vector<std::byte> bytes; // followed by ffmpeg's zeroed padding
        std::size_t size;
        std::uint16_t frame;
        bool picture; // false for codec headers, which yield no picture
        bool hevc;
        bool reset; // a new profile: reopen the decoder first
        std::chrono::steady_clock::time_point arrival;
    };

    // Two frames in flight cover the decoder's own pipelining; more would
    // only add latency.
    static constexpr std::size_t capacity = 2;

    void run(std::stop_token stop);

    Decoded decoded;
    Picture picture;
    Stats& stats;
    std::mutex mutex;
    std::condition_variable_any ready;
    std::deque<Packet> queue;
    std::jthread thread;
};

} // namespace chiharu::detail
