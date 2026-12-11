// SPDX-License-Identifier: AGPL-3.0-only

#include "audio.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace chiharu::detail
{

namespace
{

namespace media = libchiaking::media;

// Packets arrive in bursts over Wi-Fi. After running dry, playback waits for
// two packets (20 ms) so the next burst's gap doesn't starve it again; past
// five queued, new packets are dropped so the delay can't grow. Four
// dropped 10-24 packets every 5 s at 1080p (~11 Mbps) on a busy network.
constexpr int prefill   = 2;
constexpr int maxQueued = 5;
constexpr int voice     = 0;

// One stereo voice into one stereo mix. A voice takes one of num_voices
// per channel, so stereo needs two.
constexpr AudioRendererConfig rendererConfig = {
    .output_rate     = AudioRendererOutputRate_48kHz,
    .num_voices      = 2,
    .num_effects     = 0,
    .num_sinks       = 1,
    .num_mix_objs    = 1,
    .num_mix_buffers = 2,
};

bool inQueue(const AudioDriverWaveBuf& wave)
{
    return wave.state == AudioDriverWaveBufState_Waiting || wave.state == AudioDriverWaveBufState_Queued
        || wave.state == AudioDriverWaveBufState_Playing;
}

} // namespace

Audio::Audio()
{
    if (R_FAILED(audrenInitialize(&rendererConfig)))
    {
        std::fprintf(stderr, "audio: no audio renderer\n");
        return;
    }
    if (R_FAILED(audrvCreate(&driver, &rendererConfig, 2)))
    {
        std::fprintf(stderr, "audio: no audio driver\n");
        audrenExit();
        return;
    }

    pool = std::aligned_alloc(AUDREN_MEMPOOL_ALIGNMENT, poolSize);
    std::memset(pool, 0, poolSize);
    armDCacheFlush(pool, poolSize);
    audrvMemPoolAttach(&driver, audrvMemPoolAdd(&driver, pool, poolSize));

    constexpr u8 channels[] = { 0, 1 };
    audrvDeviceSinkAdd(&driver, AUDREN_DEFAULT_DEVICE_NAME, 2, channels);
    audrvUpdate(&driver);
    audrenStartAudioRenderer();
    ready = true;
}

Audio::~Audio()
{
    if (!ready)
        return;
    audrvVoiceStop(&driver, voice);
    audrvClose(&driver);
    audrenExit();
    std::free(pool);
}

media::AudioResult Audio::play(const media::AudioUnit& unit)
{
    // Party chat and the controller speaker aren't played: the Switch has
    // no use for the latter, the former would need a mixer.
    if (!ready || unit.voice || unit.controller_speaker)
        return {};
    report();

    // Packets mostly carry no format (0 channels): the one in force came
    // with the stream's description or a format notice.
    bool named = unit.format.channels != 0;
    if (unit.kind == media::AudioUnit::Kind::format || (named && (unit.format != format || unit.raw_pcm != rawPcm)))
    {
        if (!setFormat(unit.format, unit.raw_pcm))
            return { media::AudioVerdict::failed, 0 };
        if (unit.kind == media::AudioUnit::Kind::format)
            return {};
    }
    if (!decoder)
    {
        ++failed;
        return { media::AudioVerdict::failed, 0 };
    }

    auto pcm = decoder->decode(std::as_bytes(std::span(unit.bytes)));
    if (!pcm)
    {
        ++failed;
        return { media::AudioVerdict::failed, static_cast<int>(pcm.error()) };
    }
    queue(*pcm, decoder->output_channels());
    return {};
}

void Audio::describe(const media::AudioFormat& described)
{
    if (described.channels == 0)
        std::fprintf(stderr, "audio: the stream names no format yet\n");
    else if (ready && described != format)
        setFormat(described, false);
}

bool Audio::setFormat(const media::AudioFormat& newFormat, bool newRawPcm)
{
    format.reset();
    decoder.reset();
    auto created = media::AudioDecoder::create(newFormat, newRawPcm);
    if (!created)
    {
        std::fprintf(stderr, "audio: can't decode %u channels at %u Hz\n", newFormat.channels, newFormat.rate);
        return false;
    }
    decoder.emplace(std::move(*created));
    format = newFormat;
    rawPcm = newRawPcm;
    std::fprintf(stderr, "audio: %u channels at %u Hz, %u samples a packet\n", newFormat.channels, newFormat.rate,
        newFormat.frame_size);

    // Always fed stereo; the renderer resamples to 48 kHz if needed.
    audrvVoiceStop(&driver, voice);
    if (!audrvVoiceInit(&driver, voice, 2, PcmFormat_Int16, static_cast<int>(decoder->sample_rate())))
    {
        std::fprintf(stderr, "audio: no voice for %u Hz stereo\n", decoder->sample_rate());
        decoder.reset();
        format.reset();
        return false;
    }
    audrvVoiceSetDestinationMix(&driver, voice, AUDREN_FINAL_MIX_ID);
    audrvVoiceSetMixFactor(&driver, voice, 1.0f, 0, 0);
    audrvVoiceSetMixFactor(&driver, voice, 0.0f, 0, 1);
    audrvVoiceSetMixFactor(&driver, voice, 0.0f, 1, 0);
    audrvVoiceSetMixFactor(&driver, voice, 1.0f, 1, 1);
    audrvVoiceStart(&driver, voice);
    audrvVoiceSetPaused(&driver, voice, true);
    waiting = true;
    for (auto& wave : waves)
        wave.state = AudioDriverWaveBufState_Free;
    return true;
}

void Audio::queue(media::AudioDecoder::Pcm pcm, std::size_t channels)
{
    audrvUpdate(&driver); // learns which buffers have played

    int queued   = static_cast<int>(std::ranges::count_if(waves, inQueue));
    auto* target = std::ranges::find_if(waves, [](const auto& wave) { return !inQueue(wave); });
    if (queued == 0 && !waiting)
    {
        ++starved;
        waiting = true;
        audrvVoiceSetPaused(&driver, voice, true);
    }
    if (queued >= maxQueued || target == waves.end())
    {
        ++dropped;
        return;
    }

    // Stereo as is; mono doubled; more channels (asked for stereo, so
    // unexpected) keep front left and right.
    std::size_t frames = std::min(pcm.size() / channels, maxBytes / (2 * sizeof(std::int16_t)));
    auto* out          = static_cast<std::int16_t*>(pool) + (target - waves.begin()) * maxBytes / sizeof(std::int16_t);
    for (std::size_t i = 0; i < frames; ++i)
    {
        out[2 * i]     = pcm[i * channels];
        out[2 * i + 1] = pcm[i * channels + (channels > 1 ? 1 : 0)];
    }
    armDCacheFlush(out, frames * 2 * sizeof(std::int16_t));

    // The renderer wants the pool's base and sample offsets into it, not a
    // pointer to the buffer itself.
    auto first                  = static_cast<s32>((target - waves.begin()) * maxBytes / (2 * sizeof(std::int16_t)));
    *target                     = {};
    target->data_raw            = pool;
    target->size                = poolSize;
    target->start_sample_offset = first;
    target->end_sample_offset   = first + static_cast<s32>(frames);
    audrvVoiceAddWaveBuf(&driver, voice, &*target);
    ++played;

    if (waiting && queued + 1 >= prefill)
    {
        waiting = false;
        audrvVoiceSetPaused(&driver, voice, false);
    }
    audrvUpdate(&driver);
}

void Audio::report()
{
    auto now = std::chrono::steady_clock::now();
    if (now - reported < std::chrono::seconds(5))
        return;
    std::fprintf(stderr, "audio: %d packets, %d dropped, %d starved, %d errors\n", played, dropped, starved, failed);
    reported = now;
    played = dropped = starved = failed = 0;
}

} // namespace chiharu::detail
