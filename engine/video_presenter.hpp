// SPDX-License-Identifier: AGPL-3.0-only
//
// Draws decoded pictures with deko3d, reading them where the decoder left
// them: no copy. The decoder thread hands over each picture; the render
// thread draws the newest one, and a picture that was never drawn is simply
// replaced, so no queue builds up between decode and screen.

#pragma once

#include "engine.hpp"
#include "stats.hpp"

#include <deko3d.hpp>

#include <deque>
#include <mutex>
#include <vector>

struct AVFrame;
struct AVBufferRef;

namespace chiharu::detail
{

class VideoPresenter
{
  public:
    // pacing: show every picture, one per screen refresh, instead of only
    // the newest; smoother when pictures arrive unevenly, at up to a
    // refresh more of delay.
    VideoPresenter(Stats& stats, bool pacing)
        : stats(stats)
        , pacing(pacing)
    {
    }
    ~VideoPresenter();

    VideoPresenter(const VideoPresenter&)            = delete;
    VideoPresenter& operator=(const VideoPresenter&) = delete;

    // Decoder thread: takes over the frame's reference.
    void push(AVFrame* frame);

    // Render thread.
    bool draw(const VideoTarget& target);

  private:
    // A decoder surface wrapped for deko3d: built once per surface, since
    // the decoder reuses a small pool of them.
    struct Surface
    {
        const void* map;
        dk::UniqueMemBlock memory;
        dk::Image luma, chroma;
    };

    bool setUp(const VideoTarget& target);
    Surface* surfaceFor(const AVFrame* frame);
    void dropSurfaces();

    struct Waiting
    {
        AVFrame* frame;
        Stats::Clock::time_point since; // decoded
    };

    // A second picture waiting this many refreshes running (half a second)
    // means pacing has fallen behind for good, not a passing burst.
    static constexpr int maxBacklog = 30;

    Stats& stats;
    const bool pacing;
    std::mutex mutex;
    std::deque<Waiting> pending; // guarded by mutex
    int backlog = 0; // guarded by mutex

    // Render thread only from here on.
    DkDevice device = nullptr;
    DkQueue queue   = nullptr;
    dk::UniqueMemBlock code;
    dk::Shader vertex, fragment;
    dk::UniqueMemBlock commandMemory;
    dk::UniqueCmdBuf commands;
    unsigned half = 0; // commands alternate between two halves of their memory

    // The pictures the GPU may still be reading: the one drawn last frame
    // and the one before. Released two frames after they were drawn.
    AVFrame* shown[2] = {};
    AVBufferRef* surfacePool = nullptr; // keeps the surfaces' memory alive
    std::vector<Surface> surfaces;
};

} // namespace chiharu::detail
