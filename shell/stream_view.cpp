// SPDX-License-Identifier: AGPL-3.0-only
//
// The full-screen stream. For now it shows the session's progress; the
// picture is drawn here once presentation lands.

#include "tabs.hpp"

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
        setBackgroundColor(nvgRGB(0, 0, 0));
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

  private:
    chiharu::Engine& engine;
    brls::Label* status;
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
