// SPDX-License-Identifier: AGPL-3.0-only
//
// Prototype: fake consoles, no engine yet.

#include "tabs.hpp"

#include <list>
#include <string>
#include <vector>

namespace
{

enum class State
{
    Ready,
    Standby,
    Unregistered,
};

struct Console
{
    std::string name;
    std::string host;
    State state;
};

const char* stateText(State state)
{
    switch (state)
    {
        case State::Ready:
            return "Ready";
        case State::Standby:
            return "Standby";
        case State::Unregistered:
            return "Not registered";
    }
    return "";
}

class ConsolesTab : public brls::ScrollingFrame
{
  public:
    ConsolesTab()
    {
        list = addScrollingList(this);

        auto* add = new brls::DetailCell();
        add->setText("Add console by IP");
        add->registerClickAction([this](brls::View*) {
            brls::Application::getImeManager()->openForText(
                [this](std::string host) {
                    if (!host.empty())
                        addConsole({ "PlayStation", host, State::Unregistered });
                },
                "Console IP address", "", 64);
            return true;
        });
        list->addView(add);

        addConsole({ "PS5", "192.0.2.10", State::Ready });
        addConsole({ "PS5 Digital", "192.0.2.11", State::Standby });
        addConsole({ "PS4 Pro", "192.0.2.12", State::Unregistered });
    }

  private:
    brls::Box* list;
    // std::list: cells hold pointers to their console, which must stay put.
    std::list<Console> consoles;

    void addConsole(Console console)
    {
        auto* cell = new brls::DetailCell();
        consoles.push_back(std::move(console));
        Console* data = &consoles.back();
        cell->setText(data->name + "  " + data->host);
        cell->setDetailText(stateText(data->state));
        cell->registerClickAction([this, cell, data](brls::View*) {
            openActions(cell, data);
            return true;
        });
        list->addView(cell);
    }

    void openActions(brls::DetailCell* cell, Console* console)
    {
        std::vector<std::string> actions;
        switch (console->state)
        {
            case State::Ready:
                actions = { "Connect", "Delete" };
                break;
            case State::Standby:
                actions = { "Wake up", "Delete" };
                break;
            case State::Unregistered:
                actions = { "Register", "Delete" };
                break;
        }

        // Act in the dismiss callback: it runs after the dropdown is gone,
        // so dialogs, the keyboard and focus changes land on this screen.
        auto* dropdown = new brls::Dropdown(
            console->name, actions, [](int) {}, 0,
            [this, cell, console, actions](int index) {
                runAction(cell, console, actions[index]);
            });
        brls::Application::pushActivity(new brls::Activity(dropdown));
    }

    void runAction(brls::DetailCell* cell, Console* console, const std::string& action)
    {
        if (action == "Connect")
        {
            auto* dialog = new brls::Dialog("Streaming is not implemented yet.");
            dialog->addButton("OK", [] {});
            dialog->open();
        }
        else if (action == "Wake up")
        {
            setState(cell, console, State::Ready);
            brls::Application::notify(console->name + " is awake");
        }
        else if (action == "Register")
        {
            brls::Application::getImeManager()->openForNumber(
                [this, cell, console](long) { setState(cell, console, State::Ready); },
                "PIN shown on the console", "", 8);
        }
        else if (action == "Delete")
        {
            // The add cell is always first, so focus can go there before
            // the cell is freed.
            brls::Application::giveFocus(list->getChildren().front());
            list->removeView(cell);
            consoles.remove_if([console](const Console& c) { return &c == console; });
        }
    }

    static void setState(brls::DetailCell* cell, Console* console, State state)
    {
        console->state = state;
        cell->setDetailText(stateText(state));
    }
};

} // namespace

brls::View* createConsolesTab()
{
    return new ConsolesTab();
}
