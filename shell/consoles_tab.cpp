// SPDX-License-Identifier: AGPL-3.0-only

#include "tabs.hpp"

#include <map>
#include <memory>
#include <cstdio>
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

std::string pairErrorText(chiharu::PairError error)
{
    switch (error)
    {
        case chiharu::PairError::bad_pin:
            return "The PIN has eight digits.";
        case chiharu::PairError::not_signed_in:
            return "Sign in to PSN first: Settings > Account.";
        case chiharu::PairError::unknown_console:
            return "The console is no longer on the list. Search again.";
        case chiharu::PairError::refused:
            return "The console refused. Check the PIN and that it is still on screen.";
        case chiharu::PairError::unreachable:
            return "Could not reach the console.";
        case chiharu::PairError::timed_out:
            return "The console did not answer in time.";
        case chiharu::PairError::cancelled:
            return {};
        case chiharu::PairError::not_saved:
            return "Paired, but it could not be saved to the SD card.";
        case chiharu::PairError::failed:
            break;
    }
    return "Pairing failed.";
}

class PairDialog : public TaskDialog
{
  public:
    using Paired = std::function<void(const chiharu::ConsoleInfo&)>;

    PairDialog(chiharu::Engine& engine, const chiharu::ConsoleInfo& console, const std::string& pin, Paired paired)
        : TaskDialog(engine, "Pairing with " + console.name + "...")
    {
        engine.startPairing(console.id, pin,
            [this, paired = std::move(paired)](std::expected<chiharu::ConsoleInfo, chiharu::PairError> result) {
                later([this, paired, result] {
                    if (result)
                        finish([paired, info = *result] { paired(info); });
                    else if (auto text = pairErrorText(result.error()); !text.empty())
                        finish([text] { showMessage(text); });
                });
            });
    }
};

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
        search();

        // Asks the network again at once, for a console just turned on.
        // Rows stay: borealis doesn't move the focus off a removed view.
        registerAction("Refresh", brls::BUTTON_Y, [this](brls::View*) {
            this->engine.stopSearch();
            header->setSubtitle("Searching...");
            header->getView("brls/header/subtitle")->setVisibility(brls::Visibility::VISIBLE);
            search();
            return true;
        });
    }

    // TabFrame destroys the tab when another one is focused.
    ~ConsolesTab() override
    {
        engine.stopSearch();
    }

  private:
    void search()
    {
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

    chiharu::Engine& engine;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    brls::Box* list;
    brls::Header* header;
    std::map<std::string, brls::DetailCell*> cells;
    std::map<std::string, chiharu::ConsoleInfo> consoles;

    void update(const chiharu::ConsoleInfo& console)
    {
        consoles[console.id] = console;
        auto& cell           = cells[console.id];
        if (!cell)
        {
            cell = new brls::DetailCell();
            cell->registerClickAction([this, id = console.id](brls::View*) {
                open(consoles.at(id));
                return true;
            });
            list->addView(cell);
        }
        cell->setText(console.name + "  " + console.host);
        cell->setDetailText(presenceText(console));
    }

    void open(const chiharu::ConsoleInfo& console)
    {
        if (console.paired)
        {
            openStream(engine, console);
            return;
        }
        if (!engine.account())
        {
            showMessage(pairErrorText(chiharu::PairError::not_signed_in));
            return;
        }
        // The number pad returns a number: leading zeros of the PIN are
        // restored by padding it back to eight digits.
        brls::Application::getImeManager()->openForNumber(
            [this, console](long pin) {
                char digits[16];
                std::snprintf(digits, sizeof digits, "%08ld", pin);
                std::weak_ptr<bool> weak = alive;
                (new PairDialog(engine, console, digits, [this, weak](const chiharu::ConsoleInfo& paired) {
                    if (weak.lock())
                        update(paired);
                }))->open();
            },
            "PIN shown on the console", "PS5: Settings > System > Remote Play > Pair Device", 8);
    }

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
            update(console);
    }
};

} // namespace

brls::View* createConsolesTab(chiharu::Engine& engine)
{
    return new ConsolesTab(engine);
}
