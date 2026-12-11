// SPDX-License-Identifier: AGPL-3.0-only

#include "video_presenter.hpp"

extern "C"
{
#include <libavutil/frame.h>
#include <libavutil/hwcontext_nvtegra.h>
}

#include <cstdio>
#include <cstring>
#include <memory>

namespace chiharu::detail
{

namespace
{

constexpr std::uint32_t commandHalf = 0x4000;

constexpr std::uint32_t alignUp(std::uint32_t value, std::uint32_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

struct DkshHeader
{
    std::uint32_t magic;
    std::uint32_t header_size;
    std::uint32_t control_size;
    std::uint32_t code_size;
    std::uint32_t programs_offset;
    std::uint32_t program_count;
};

// A .dksh file holds the shader's control section followed by its code.
// Each shader's code goes at its own aligned offset in one code block.
bool loadShaders(DkDevice device, dk::UniqueMemBlock& code, dk::Shader& vertex, dk::Shader& fragment)
{
    struct Loaded
    {
        std::vector<char> file;
        DkshHeader header;
    };
    Loaded loaded[2];
    const char* paths[2] = { "romfs:/shaders/video_vsh.dksh", "romfs:/shaders/video_fsh.dksh" };

    std::uint32_t total = 0;
    for (int i = 0; i < 2; ++i)
    {
        std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(paths[i], "rb"), &std::fclose);
        if (!file)
            return false;
        std::fseek(file.get(), 0, SEEK_END);
        loaded[i].file.resize(static_cast<std::size_t>(std::ftell(file.get())));
        std::rewind(file.get());
        if (std::fread(loaded[i].file.data(), 1, loaded[i].file.size(), file.get()) != loaded[i].file.size()
            || loaded[i].file.size() < sizeof(DkshHeader))
            return false;
        std::memcpy(&loaded[i].header, loaded[i].file.data(), sizeof(DkshHeader));
        total = alignUp(total, DK_SHADER_CODE_ALIGNMENT) + loaded[i].header.code_size;
    }

    code = dk::MemBlockMaker{ device, alignUp(total + DK_SHADER_CODE_UNUSABLE_SIZE, DK_MEMBLOCK_ALIGNMENT) }
               .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code)
               .create();

    std::uint32_t offset = 0;
    dk::Shader* shaders[2] = { &vertex, &fragment };
    for (int i = 0; i < 2; ++i)
    {
        offset            = alignUp(offset, DK_SHADER_CODE_ALIGNMENT);
        const auto& entry = loaded[i];
        if (entry.file.size() < entry.header.control_size + entry.header.code_size)
            return false;
        std::memcpy(static_cast<char*>(code.getCpuAddr()) + offset, entry.file.data() + entry.header.control_size,
            entry.header.code_size);
        dk::ShaderMaker{ code, offset }.setControl(entry.file.data()).setProgramId(0).initialize(*shaders[i]);
        offset += entry.header.code_size;
    }
    return true;
}

} // namespace

VideoPresenter::~VideoPresenter()
{
    if (queue)
        dkQueueWaitIdle(queue);
    dropSurfaces();
    av_frame_free(&shown[0]);
    av_frame_free(&shown[1]);
    for (auto& waiting : pending)
        av_frame_free(&waiting.frame);
}

void VideoPresenter::push(AVFrame* frame)
{
    AVFrame* next = av_frame_alloc();
    if (!next)
    {
        av_frame_unref(frame);
        return;
    }
    av_frame_move_ref(next, frame);

    // Without pacing one picture waits, and a newer one replaces it. With
    // pacing two may wait, shown one per screen refresh.
    std::scoped_lock lock(mutex);
    if (pending.size() >= (pacing ? 2u : 1u))
    {
        stats.dropped(); // never drawn
        av_frame_free(&pending.front().frame);
        pending.pop_front();
    }
    pending.push_back({ next, Stats::Clock::now() });
}

bool VideoPresenter::setUp(const VideoTarget& target)
{
    if (!loadShaders(target.device, code, vertex, fragment))
    {
        std::fprintf(stderr, "video: cannot load the shaders\n");
        return false;
    }
    commandMemory = dk::MemBlockMaker{ target.device, commandHalf * 2 }
                        .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached)
                        .create();
    commands = dk::CmdBufMaker{ target.device }.create();
    device   = target.device;
    queue    = target.queue;
    return true;
}

void VideoPresenter::dropSurfaces()
{
    surfaces.clear();
    av_buffer_unref(&surfacePool);
}

VideoPresenter::Surface* VideoPresenter::surfaceFor(const AVFrame* frame)
{
    auto* map = av_nvtegra_frame_get_fbuf_map(frame);
    for (auto& surface : surfaces)
        if (surface.map == map)
            return &surface;

    auto* base = static_cast<std::uint8_t*>(av_nvtegra_map_get_addr(map));
    Surface surface{ map, {}, {}, {} };
    surface.memory = dk::MemBlockMaker{ device, alignUp(av_nvtegra_map_get_size(map), DK_MEMBLOCK_ALIGNMENT) }
                         .setFlags(DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image)
                         .setStorage(base)
                         .create();

    // Planes are laid out as the decoder wrote them. Block linear surfaces
    // always use blocks two GOBs (16 rows) high, the macroblock height,
    // for both planes; deko3d would pick taller ones for a 720p image.
    auto plane = [&](dk::Image& image, DkImageFormat format, int index, int width, int height) {
        dk::ImageLayout layout;
        auto maker = dk::ImageLayoutMaker{ device }
                         .setType(DkImageType_2D)
                         .setFormat(format)
                         .setDimensions(static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height));
        if (map->is_linear)
            maker.setFlags(DkImageFlags_PitchLinear).setPitchStride(static_cast<std::uint32_t>(frame->linesize[index]));
        else
            maker.setFlags(DkImageFlags_CustomTileSize).setTileSize(DkTileSize_TwoGobs);
        maker.initialize(layout);
        image.initialize(layout, surface.memory, static_cast<std::uint32_t>(frame->data[index] - base));
    };
    plane(surface.luma, DkImageFormat_R8_Unorm, 0, frame->width, frame->height);
    plane(surface.chroma, DkImageFormat_RG8_Unorm, 1, frame->width / 2, frame->height / 2);

    surfaces.push_back(std::move(surface));
    return &surfaces.back();
}

bool VideoPresenter::draw(const VideoTarget& target)
{
    if (!device && !setUp(target))
        return false;
    stats.uiFrame();

    {
        std::scoped_lock lock(mutex);
        // Pacing must not settle one frame behind for good: when a picture
        // has been left waiting for a while, the older one goes.
        backlog = pending.size() > 1 ? backlog + 1 : 0;
        if (backlog > maxBacklog)
        {
            stats.dropped();
            av_frame_free(&pending.front().frame);
            pending.pop_front();
            backlog = 0;
        }
        if (!pending.empty())
        {
            auto [next, since] = pending.front();
            pending.pop_front();
            auto now     = Stats::Clock::now();
            auto arrival = Stats::Clock::time_point(Stats::Clock::duration(next->pts));
            stats.shown(now - since, next->pts != AV_NOPTS_VALUE ? now - arrival : now - since);
            av_frame_free(&shown[1]);
            shown[1] = shown[0];
            shown[0] = next;
        }
    }
    AVFrame* frame = shown[0];
    if (!frame || frame->format != AV_PIX_FMT_NVTEGRA || !frame->hw_frames_ctx)
        return false;

    // A new profile brings a new surface pool: wrap its surfaces afresh,
    // once the GPU is done with the old ones.
    if (!surfacePool || surfacePool->data != frame->hw_frames_ctx->data)
    {
        dkQueueWaitIdle(queue);
        dropSurfaces();
        surfacePool = av_buffer_ref(frame->hw_frames_ctx);
    }
    auto* surface = surfaceFor(frame);

    // The GPU ran the commands in this half two frames ago at the latest.
    commands.clear();
    commands.addMemory(commandMemory, half * commandHalf, commandHalf);
    half ^= 1;

    dk::ImageDescriptor luma, chroma;
    luma.initialize(surface->luma);
    chroma.initialize(surface->chroma);
    target.writeImage(commands, target.images[0], luma);
    target.writeImage(commands, target.images[1], chroma);
    // The decoder wrote the picture behind the GPU's caches.
    commands.barrier(DkBarrier_None, DkInvalidateFlags_Descriptors | DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);

    commands.setViewports(0, { { 0.0f, 0.0f, static_cast<float>(target.width), static_cast<float>(target.height), 0.0f, 1.0f } });
    commands.setScissors(0, { { 0, 0, target.width, target.height } });
    commands.bindShaders(DkStageFlag_GraphicsMask, { &vertex, &fragment });
    commands.bindRasterizerState(dk::RasterizerState{}.setCullMode(DkFace_None));
    commands.bindColorState(dk::ColorState{});
    commands.bindColorWriteState(dk::ColorWriteState{});
    commands.bindDepthStencilState(dk::DepthStencilState{}.setDepthTestEnable(false).setDepthWriteEnable(false));
    commands.bindTextures(DkStage_Fragment, 0,
        { dkMakeTextureHandle(target.images[0], target.sampler), dkMakeTextureHandle(target.images[1], target.sampler) });
    commands.draw(DkPrimitive_Triangles, 3, 1, 0, 0);
    // The UI is drawn next and expects the renderer's default rasterizer.
    commands.bindRasterizerState(dk::RasterizerState{});
    dkQueueSubmitCommands(queue, commands.finishList());
    return true;
}

} // namespace chiharu::detail
