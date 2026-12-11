// SPDX-License-Identifier: AGPL-3.0-only

#include "tabs.hpp"

#include <map>
#include <memory>
#include <string>

namespace
{

std::string presenceText(const chiharu::ConsoleInfo& console)
{
    std::string text;
    switch (console.presence)
    {
        case chiharu::Presence::ready:
            text = "Ready";
            break;
        case chiharu::Presence::standby:
            text = "Standby";
            break;
        case chiharu::Presence::not_nearby:
            text = "Not nearby";
            break;
        case chiharu::Presence::unknown:
            text = "Unknown";
            break;
    }
    return console.paired ? text : text + ", not registered";
}

void notImplemented()
{
    auto* dialog = new brls::Dialog("Not implemented yet.");
    dialog->addButton("OK", [] {});
    dialog->open();
}

class ConsolesTab : public brls::ScrollingFrame
{
  public:
    explicit ConsolesTab(chiharu::Engine& engine)
        : engine(engine)
    {
        list   = addScrollingList(this);
        header = new brls::Header();
        header->setTitle("On this network");
        header->setSubtitle("Searching...");
        list->addView(header);

        // The listener runs on the engine's thread; views are only touched
        // on the UI thread, and only while this tab still exists.
        std::weak_ptr<bool> weak = alive;
        engine.startSearch([this, weak](const chiharu::NetworkState& state) {
            brls::sync([this, weak, state] {
                if (weak.lock())
                    show(state);
            });
        });
    }

    // TabFrame destroys the tab when another one is focused.
    ~ConsolesTab() override
    {
        engine.stopSearch();
    }

  private:
    chiharu::Engine& engine;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    brls::Box* list;
    brls::Header* header;
    std::map<std::string, brls::DetailCell*> cells;

    void show(const chiharu::NetworkState& state)
    {
        if (state.failed)
            header->setSubtitle("Search failed");
        else if (!state.network_available)
            header->setSubtitle("No network");
        else if (state.consoles.empty())
            header->setSubtitle("Searching...");
        else
            // Not setSubtitle(""): borealis measures an empty label as wide
            // as the space it is offered, which squeezes the title into an
            // ellipsis. Hiding it takes it out of the layout.
            header->getView("brls/header/subtitle")->setVisibility(brls::Visibility::GONE);

        for (const auto& console : state.consoles)
        {
            auto& cell = cells[console.id];
            if (!cell)
            {
                cell = new brls::DetailCell();
                cell->registerClickAction([](brls::View*) {
                    notImplemented();
                    return true;
                });
                list->addView(cell);
            }
            cell->setText(console.name + "  " + console.host);
            cell->setDetailText(presenceText(console));
        }
    }
};

} // namespace

brls::View* createConsolesTab(chiharu::Engine& engine)
{
    return new ConsolesTab(engine);
}
