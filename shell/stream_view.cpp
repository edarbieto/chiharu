// SPDX-License-Identifier: AGPL-3.0-only
//
// The full-screen stream: the session's progress until the first picture,
// then the picture. Input is not sent yet.

#include "tabs.hpp"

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
            return "The console is in use by another device.";
        case chiharu::StreamEvent::not_paired:
            return "This console is not paired with the signed-in account.";
        case chiharu::StreamEvent::unreachable:
            return "Could not reach the console.";
        case chiharu::StreamEvent::failed:
            return "The stream failed.";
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
        status->setText("Connecting to " + console.name + "...");
        addView(status);

        registerAction("Leave", brls::BUTTON_START, [this](brls::View*) {
            leave({});
            return true;
        });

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
        engine.stopStream();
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
    }

  private:
    chiharu::Engine& engine;
    brls::Label* status;
    // Image descriptor slots for the picture's two planes. The UI renderer
    // has no way to give them back, so they are taken once for the app.
    inline static std::optional<std::array<std::uint32_t, 2>> slots;
    bool leaving = false;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);

    void show(chiharu::StreamEvent event)
    {
        switch (event)
        {
            case chiharu::StreamEvent::connecting:
                return;
            case chiharu::StreamEvent::waking:
                status->setText("Waking the console...");
                return;
            case chiharu::StreamEvent::playing:
                status->setText("Playing. Press + to leave.");
                return;
            default:
                leave(endText(event));
        }
    }

    void leave(const std::string& message)
    {
        if (leaving)
            return;
        leaving = true;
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
