// SPDX-License-Identifier: AGPL-3.0-only

#include "video_decoder.hpp"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
}

#include <chrono>
#include <cstdio>
#include <cstring>

namespace chiharu::detail
{

namespace media = libchiaking::media;

namespace
{

using Clock = std::chrono::steady_clock;

AVPixelFormat pickNvtegra(AVCodecContext*, const AVPixelFormat* formats)
{
    for (auto* format = formats; *format != AV_PIX_FMT_NONE; ++format)
        if (*format == AV_PIX_FMT_NVTEGRA)
            return *format;
    std::fprintf(stderr, "video: the decoder offers no nvtegra output\n");
    return AV_PIX_FMT_NONE;
}

// The ffmpeg side, owned by the decoder thread alone.
class Codec
{
  public:
    ~Codec()
    {
        close();
    }

    bool open(bool hevc)
    {
        close();
        const AVCodec* codec = avcodec_find_decoder(hevc ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264);
        if (!codec)
            return false;
        context = avcodec_alloc_context3(codec);
        if (!context || av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_NVTEGRA, nullptr, nullptr, 0) < 0)
            return fail("no nvtegra device");

        context->hw_device_ctx = av_buffer_ref(device);
        context->get_format    = pickNvtegra;
        // Output each picture as soon as it is decoded: no reordering
        // delay (the stream has no B-frames) and no frame threads, each of
        // which would hold a frame back.
        context->flags |= AV_CODEC_FLAG_LOW_DELAY;
        context->thread_count = 1;
        // The presenter holds up to four pictures (two waiting with frame
        // pacing, two the GPU may still read); the decoder must not run out
        // meanwhile.
        context->extra_hw_frames = 4;
        if (avcodec_open2(context, codec, nullptr) < 0)
            return fail("cannot open the decoder");

        packet = av_packet_alloc();
        frame  = av_frame_alloc();
        return packet && frame;
    }

    bool isOpen() const
    {
        return context != nullptr;
    }

    // Returns 0 or an ffmpeg error. pictures counts the frames it yielded.
    template <class Picture>
    int decode(const std::byte* data, std::size_t size, std::int64_t pts, int& pictures, Picture& picture)
    {
        packet->data = reinterpret_cast<std::uint8_t*>(const_cast<std::byte*>(data));
        packet->size = static_cast<int>(size);
        packet->pts  = pts;
        int error    = avcodec_send_packet(context, packet);
        if (error < 0)
            return error;
        while ((error = avcodec_receive_frame(context, frame)) == 0)
        {
            ++pictures;
            picture(frame); // takes the reference
        }
        return error == AVERROR(EAGAIN) ? 0 : error;
    }

  private:
    AVCodecContext* context = nullptr;
    AVBufferRef* device     = nullptr;
    AVPacket* packet        = nullptr;
    AVFrame* frame          = nullptr;

    bool fail(const char* what)
    {
        std::fprintf(stderr, "video: %s\n", what);
        close();
        return false;
    }

    void close()
    {
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&context);
        av_buffer_unref(&device);
    }
};

} // namespace

VideoDecoder::VideoDecoder(Decoded decoded, Picture picture, Stats& stats)
    : decoded(std::move(decoded))
    , picture(std::move(picture))
    , stats(stats)
    , thread([this](std::stop_token stop) { run(stop); })
{
}

VideoDecoder::~VideoDecoder()
{
    thread.request_stop();
    thread.join();
}

media::VideoVerdict VideoDecoder::submit(const media::VideoUnit& unit)
{
    const auto& frame = unit.frame();
    auto padded       = frame.padded_bytes();
    auto header       = unit.profile_header();

    auto arrival = Clock::now();
    stats.received(frame.size());

    std::scoped_lock lock(mutex);
    // A header must never be lost: it is what later frames are decoded
    // with. Pictures are dropped when the decoder is behind.
    bool picture = !frame.profile_header();
    if (picture && header.empty() && queue.size() >= capacity)
    {
        stats.dropped();
        return media::VideoVerdict::dropped;
    }

    if (!header.empty())
    {
        std::vector<std::byte> bytes(header.size() + AV_INPUT_BUFFER_PADDING_SIZE);
        std::memcpy(bytes.data(), header.data(), header.size());
        queue.push_back({ std::move(bytes), header.size(), frame.frame_index(), false, unit.hevc(), true, arrival });
    }
    queue.push_back({ { padded.begin(), padded.end() }, frame.size(), frame.frame_index(), picture, unit.hevc(),
        false, arrival });
    ready.notify_one();
    return media::VideoVerdict::accepted;
}

void VideoDecoder::run(std::stop_token stop)
{
    Codec codec;
    bool hevc = false;

    while (true)
    {
        Packet packet;
        {
            std::unique_lock lock(mutex);
            if (!ready.wait(lock, stop, [this] { return !queue.empty(); }))
                return;
            packet = std::move(queue.front());
            queue.pop_front();
        }

        if (packet.reset || !codec.isOpen() || packet.hevc != hevc)
        {
            hevc = packet.hevc;
            if (!codec.open(hevc))
            {
                if (packet.picture)
                    decoded(packet.frame, AVERROR_DECODER_NOT_FOUND);
                continue;
            }
        }

        // The arrival time rides along as the picture's timestamp, for the
        // presenter to measure the whole way.
        auto start = Clock::now();
        int out    = 0;
        int error  = codec.decode(packet.bytes.data(), packet.size, packet.arrival.time_since_epoch().count(), out,
             picture);
        auto end   = Clock::now();
        for (int i = 0; i < out; ++i)
            stats.decoded(end - start, end - packet.arrival);
        if (packet.picture)
            decoded(packet.frame, error < 0 ? error : 0);
    }
}

} // namespace chiharu::detail
