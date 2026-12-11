// SPDX-License-Identifier: AGPL-3.0-only
//
// Decodes the stream's audio and plays it through the Switch's audio
// renderer, keeping as little queued as playback without gaps allows.

#pragma once

#include <libchiaking/chiaki_ng.hpp>

#include <switch.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>

namespace chiharu::detail
{

class Audio
{
  public:
    // Without the audio renderer the stream goes on silent.
    Audio();
    ~Audio();

    Audio(const Audio&)            = delete;
    Audio& operator=(const Audio&) = delete;

    // Called on the session's thread; never blocks. Opus is cheap enough
    // (well under a millisecond a packet) to decode right here, which
    // spares a hand-off to another thread.
    libchiaking::media::AudioResult play(const libchiaking::media::AudioUnit& unit);

    // The format of the packets to come, from the stream's description.
    void describe(const libchiaking::media::AudioFormat& format);

  private:
    // Packets are 10 ms on PlayStation consoles; this is ample.
    static constexpr int buffers         = 8;
    static constexpr std::size_t maxBytes = libchiaking::media::AudioDecoder::max_frame_size * 2 * sizeof(std::int16_t);
    static constexpr std::size_t poolSize = (buffers * maxBytes + 0xfff) & ~std::size_t{ 0xfff };

    bool setFormat(const libchiaking::media::AudioFormat& format, bool rawPcm);
    void queue(libchiaking::media::AudioDecoder::Pcm pcm, std::size_t channels);
    void report();

    bool ready = false;
    AudioDriver driver{};
    void* pool = nullptr;
    std::array<AudioDriverWaveBuf, buffers> waves{};
    std::optional<libchiaking::media::AudioDecoder> decoder;
    std::optional<libchiaking::media::AudioFormat> format;
    bool rawPcm = false;
    bool waiting = true; // starved: hold playback until the queue refills

    // For the log every few seconds.
    std::chrono::steady_clock::time_point reported = std::chrono::steady_clock::now();
    int played = 0, dropped = 0, starved = 0, failed = 0;
};

} // namespace chiharu::detail
