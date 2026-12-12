// SPDX-License-Identifier: AGPL-3.0-only
//
// The full-screen stream: the session's progress until the first picture,
// then the picture.

#include "tabs.hpp"

#include <string>
#include <vector>

#ifdef BOREALIS_USE_DEKO3D
#include <borealis/platforms/switch/switch_video.hpp>
#endif

namespace
{

std::string endText(chiharu::StreamEvent event)
{
    switch (event)
    {
        case chiharu::StreamEvent::console_in_use:
            return tr("stream/in_use");
        case chiharu::StreamEvent::not_paired:
            return tr("stream/not_paired");
        case chiharu::StreamEvent::unreachable:
            return tr("stream/unreachable");
        case chiharu::StreamEvent::busy:
            return tr("stream/busy");
        case chiharu::StreamEvent::sign_in_needed:
            return tr("stream/sign_in_needed");
        case chiharu::StreamEvent::remote_play_disabled:
            return tr("stream/remote_play_off");
        case chiharu::StreamEvent::failed:
            return tr("stream/failed");
        default:
            return {};
    }
}

class StreamView : public brls::Box
{
  public:
    StreamView(chiharu::Engine& engine, const chiharu::ConsoleInfo& console)
        : engine(engine)
    {
        setFocusable(true);
        setHideHighlight(true);
        setAlignItems(brls::AlignItems::CENTER);
        setJustifyContent(brls::JustifyContent::CENTER);

        status = new brls::Label();
        status->setText(chiharu::overInternet(console) ? tr("stream/connecting_psn", console.name)
                                                        : tr("stream/connecting", console.name));
        addView(status);

        // The controller belongs to the console while streaming: the engine
        // reads it. The UI gets it back only for the stream menu.
        block();

        std::weak_ptr<bool> weak = alive;
        engine.startStream(console.id, [this, weak](chiharu::StreamEvent event) {
            brls::sync([this, weak, event] {
                if (weak.lock())
                    show(event);
            });
        });
    }

    ~StreamView() override
    {
        unblock();
        engine.stopStream(rest);
    }

    // The picture goes into the framebuffer before the UI renderer draws
    // anything (it only submits at the end of the frame), so whatever this
    // view and others draw lands on top. No background here: it would
    // cover the picture.
    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
        brls::FrameContext* ctx) override
    {
#ifdef BOREALIS_USE_DEKO3D
        auto* video = static_cast<brls::SwitchVideoContext*>(brls::Application::getPlatform()->getVideoContext());
        if (!slots)
            slots = std::array<std::uint32_t, 2>{ static_cast<std::uint32_t>(video->allocateImageIndex()),
                static_cast<std::uint32_t>(video->allocateImageIndex()) };
        chiharu::VideoTarget target{
            .device     = video->getDeko3dDevice(),
            .queue      = video->getQueue(),
            .width      = brls::Application::windowWidth,
            .height     = brls::Application::windowHeight,
            .images     = *slots,
            .sampler    = 0, // the UI renderer's linear, clamped sampler
            .writeImage = [video](DkCmdBuf commands, std::uint32_t slot, const DkImageDescriptor& image) {
                video->getImageDescriptor()->update(dk::CmdBuf{ commands }, slot, image);
            },
        };
        if (engine.drawVideo(target) && status->getVisibility() == brls::Visibility::VISIBLE)
            status->setVisibility(brls::Visibility::GONE);
#endif
        brls::Box::draw(vg, x, y, width, height, style, ctx);
        drawTouchAreas(vg, x, y, width / 1280, height / 720);
        if (engine.settings().show_stats)
            drawStats(vg, x, y);
#ifdef DEBUG
        else
            (void)engine.streamStats(); // the engine logs them every few seconds
#endif
    }

  private:
    // Shows the virtual touchpad while it is used: shown at a touch, faded
    // out over touchFade once touchShown has passed without one. Nothing is
    // drawn otherwise.
    void drawTouchAreas(NVGcontext* vg, float x, float y, float scaleX, float scaleY)
    {
        using namespace std::chrono_literals;
        constexpr auto touchShown = 700ms;
        constexpr auto touchFade  = 300ms;
        auto age = std::chrono::steady_clock::now() - engine.lastTouch();
        if (age >= touchShown + touchFade)
            return;
        float alpha = age <= touchShown ? 1.0f : 1.0f - std::chrono::duration<float>(age - touchShown) / touchFade;

        for (const auto& area : { chiharu::touchpadArea, chiharu::touchClickArea })
        {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, x + area.x * scaleX, y + area.y * scaleY, area.width * scaleX, area.height * scaleY,
                12 * scaleY);
            nvgFillColor(vg, nvgRGBAf(0, 0, 0, 0.35f * alpha));
            nvgFill(vg);
            nvgStrokeColor(vg, nvgRGBAf(1, 1, 1, 0.3f * alpha));
            nvgStrokeWidth(vg, 1.5f);
            nvgStroke(vg);
        }
    }

    // A few labelled lines in a corner, over a dark band so they read on
    // any picture. A line that is out of the ordinary turns amber.
    void drawStats(NVGcontext* vg, float x, float y)
    {
        auto stats = engine.streamStats();
        if (!stats || stats->width == 0)
            return;

        struct Line
        {
            std::string label, text;
            bool warn = false;
        };
        std::vector<Line> lines;
        char text[192];

        auto number = [](float value, int decimals) { return fmt::format("{:.{}f}", value, decimals); };
        std::snprintf(text, sizeof text, "%ux%u · %u fps · %s · %.1f Mbps · %s", stats->width, stats->height, stats->fps,
            stats->hevc ? "H.265" : "H.264", stats->mbps,
            tr(stats->over_internet ? "stats/through_psn" : stats->through_tunnel ? "stats/through_tailscale" : "stats/at_home")
                .c_str());
        lines.push_back({ {}, text });

        if (stats->round_trip_ms)
        {
            auto network = tr("stats/round_trip", number(*stats->round_trip_ms, 0));
            if (stats->round_trip_max_ms && *stats->round_trip_max_ms > *stats->round_trip_ms * 1.5f)
                network += " " + tr("stats/max", number(*stats->round_trip_max_ms, 0));
            if (stats->jitter_ms)
                network += " · " + tr("stats/jitter", number(*stats->jitter_ms, 0));
            if (stats->loss_percent)
                network += " · " + tr("stats/loss", number(*stats->loss_percent, 1));
            // Past these the stream is visibly late or patchy.
            lines.push_back({ tr("stats/network"), network,
                *stats->round_trip_ms > 100 || stats->loss_percent.value_or(0) > 2 });
        }
        else
            lines.push_back({ tr("stats/network"), tr("stats/not_measured") });

        lines.push_back({ tr("stats/frames"), tr("stats/shown", number(stats->fps_shown, 0), stats->fps, stats->dropped),
            stats->fps && stats->fps_shown < stats->fps * 0.9f });

        lines.push_back({ tr("stats/this_side"),
            stats->fps_shown > 0 ? tr("stats/times", number(stats->arrival_shown_ms, 0), number(stats->decode_ms, 1),
                                       number(stats->decoded_shown_ms, 1))
                                 : tr("stats/no_frames") });

        if (stats->stalled_ms >= 500)
        {
            lines.push_back({ {}, tr("stats/stalled", number(stats->stalled_ms / 1000, 1)), true });
        }

        constexpr float size = 15, pad = 6;
        nvgFontFaceId(vg, brls::Application::getFont(brls::FONT_REGULAR));
        nvgFontSize(vg, size);
        nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
        // Values line up after the widest label.
        float column = 0, width = 0;
        for (const auto& line : lines)
            if (!line.label.empty())
                column = std::max(column, nvgTextBounds(vg, 0, 0, line.label.c_str(), nullptr, nullptr) + 2 * pad);
        for (const auto& line : lines)
            width = std::max(width, (line.label.empty() ? 0 : column)
                    + nvgTextBounds(vg, 0, 0, line.text.c_str(), nullptr, nullptr));
        nvgBeginPath(vg);
        nvgRect(vg, x, y, width + 2 * pad, lines.size() * size + 2 * pad);
        nvgFillColor(vg, nvgRGBAf(0, 0, 0, 0.55f));
        nvgFill(vg);
        for (std::size_t i = 0; i < lines.size(); ++i)
        {
            nvgFillColor(vg, lines[i].warn ? nvgRGBf(1, 0.75f, 0.2f) : nvgRGBf(1, 1, 1));
            float top = y + pad + i * size;
            if (!lines[i].label.empty())
                nvgText(vg, x + pad, top, lines[i].label.c_str(), nullptr);
            nvgText(vg, x + pad + (lines[i].label.empty() ? 0 : column), top, lines[i].text.c_str(), nullptr);
        }
    }

    chiharu::Engine& engine;
    brls::Label* status;
    // Image descriptor slots for the picture's two planes. The UI renderer
    // has no way to give them back, so they are taken once for the app.
    inline static std::optional<std::array<std::uint32_t, 2>> slots;
    bool leaving = false;
    bool blocked = false;
    bool menuOpen = false;
    bool rest     = false; // put the console in rest mode on leaving
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);

    void show(chiharu::StreamEvent event)
    {
        switch (event)
        {
            case chiharu::StreamEvent::connecting:
                return;
            case chiharu::StreamEvent::waking:
                status->setText(tr("stream/waking"));
                return;
            case chiharu::StreamEvent::reaching:
                status->setText(tr("stream/reaching"));
                return;
            case chiharu::StreamEvent::starting:
                status->setText(tr("stream/starting"));
                return;
            case chiharu::StreamEvent::playing:
                status->setText(tr("stream/menu_hint"));
                return;
            case chiharu::StreamEvent::menu_requested:
                openMenu();
                return;
            default:
                leave(endText(event));
        }
    }

    void openMenu()
    {
        if (menuOpen || leaving)
            return;
        menuOpen = true;
        engine.pauseInput(true);
        unblock();

        // A list, not a dialog: borealis' dialog holds three buttons.
        brls::Application::pushActivity(new brls::Activity(new StreamMenu(this)));
    }

    enum Choice
    {
        keep_playing,
        ps_menu,
        ps_home,
        toggle_stats,
        disconnect,
        rest_mode,
    };

    // Runs once the menu is gone, so a choice that leaves pops the stream
    // and not the menu.
    void choose(int choice)
    {
        menuOpen = false;
        switch (choice)
        {
            case rest_mode:
                rest = true;
                [[fallthrough]];
            case disconnect:
                leave({});
                return;
            default:
                block();
                engine.pauseInput(false);
                if (choice == ps_menu || choice == ps_home)
                    engine.pressPs(choice == ps_home);
                if (choice == toggle_stats)
                {
                    auto settings       = engine.settings();
                    settings.show_stats = !settings.show_stats;
                    engine.saveSettings(settings);
                }
        }
    }

    // Dropdown only reports a picked row: B closes it without a word,
    // which the destructor catches as "keep playing".
    class StreamMenu : public brls::Dropdown
    {
      public:
        explicit StreamMenu(StreamView* view)
            : Dropdown(
                  tr("stream/menu_title"),
                  { tr("stream/keep_playing"), tr("stream/ps_menu"), tr("stream/ps_home"),
                      view->engine.settings().show_stats ? tr("stream/hide_stats") : tr("stream/show_stats"),
                      tr("stream/disconnect"), tr("stream/rest_mode") },
                  [this](int) { picked = true; }, 0, [view](int choice) { view->choose(choice); })
            , view(view)
        {
        }

        ~StreamMenu() override
        {
            if (!picked)
                view->choose(keep_playing);
        }

      private:
        StreamView* view;
        bool picked = false;
    };

    void block()
    {
        if (!blocked)
            brls::Application::blockInputs();
        blocked = true;
    }

    void unblock()
    {
        if (blocked)
            brls::Application::unblockInputs();
        blocked = false;
    }

    void leave(const std::string& message)
    {
        if (leaving)
            return;
        leaving = true;
        unblock(); // the message after leaving needs the controller
        brls::Application::popActivity(brls::TransitionAnimation::NONE, [message] {
            if (!message.empty())
                showMessage(message);
        });
    }
};

} // namespace

void openStream(chiharu::Engine& engine, const chiharu::ConsoleInfo& console)
{
    brls::Application::pushActivity(new brls::Activity(new StreamView(engine, console)),
        brls::TransitionAnimation::NONE);
}
