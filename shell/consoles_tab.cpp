// SPDX-License-Identifier: AGPL-3.0-only

#include "tabs.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <cstdio>
#include <string>

namespace
{

// "PS5 · Ready · 4 ms", "PS5 · Away, through PSN".
std::string detailText(const chiharu::ConsoleInfo& console)
{
    std::string text = console.generation == chiharu::Generation::ps5 ? "PS5 · " : "PS4 · ";
    if (chiharu::overInternet(console))
        return text + "Away, through PSN";
    switch (console.presence)
    {
        case chiharu::Presence::ready:
            text += "Ready";
            break;
        case chiharu::Presence::standby:
            text += "Standby";
            break;
        case chiharu::Presence::not_nearby:
            text += "Not nearby";
            break;
        case chiharu::Presence::unknown:
            text += "Unknown";
            break;
    }
    if (!console.paired)
        text += ", not registered";
    if (console.ping_ms)
        text += " · " + std::to_string(std::max(1, static_cast<int>(*console.ping_ms + 0.5f))) + " ms";
    return text;
}

std::string addressErrorText(chiharu::AddressError error)
{
    switch (error)
    {
        case chiharu::AddressError::invalid:
            return "That is not an IPv4 address, such as 192.168.1.20.";
        case chiharu::AddressError::too_many:
            return "There are too many addresses. Remove one first.";
        case chiharu::AddressError::not_saved:
            break;
    }
    return "The address could not be saved to the SD card.";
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
        header->setTitle("Consoles");
        header->setSubtitle("Searching...");
        list->addView(header);

        // For a console the search doesn't find: on another subnet, say.
        // Rows go above it.
        addCell = new brls::DetailCell();
        addCell->setText("Add a console by address");
        addCell->registerClickAction([this](brls::View*) {
            askAddress();
            return true;
        });
        list->addView(addCell);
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
    brls::DetailCell* addCell;
    std::map<std::string, brls::DetailCell*> cells; // by console id
    std::map<std::string, chiharu::ConsoleInfo> consoles;
    std::map<std::string, brls::DetailCell*> silentCells; // by address

    brls::DetailCell* newCell()
    {
        auto* cell = new brls::DetailCell();
        list->addView(cell, list->getChildren().size() - 1); // above addCell
        return cell;
    }

    // Rows are hidden, not removed (see Refresh); a hidden row hands the
    // focus on first.
    void hide(brls::DetailCell* cell)
    {
        if (cell->getVisibility() == brls::Visibility::GONE)
            return;
        if (brls::Application::getCurrentFocus() == cell)
            brls::Application::giveFocus(addCell);
        cell->setVisibility(brls::Visibility::GONE);
    }

    void allowRemoving(brls::DetailCell* cell, const std::string& address)
    {
        cell->registerAction("Remove address", brls::BUTTON_X, [this, address](brls::View*) {
            if (!engine.removeAddress(address))
                showMessage("The address could not be removed from the SD card.");
            return true;
        });
    }

    void update(const chiharu::ConsoleInfo& console)
    {
        consoles[console.id] = console;
        auto& cell           = cells[console.id];
        if (!cell)
        {
            cell = newCell();
            cell->registerClickAction([this, id = console.id](brls::View*) {
                open(consoles.at(id));
                return true;
            });
        }
        cell->setVisibility(brls::Visibility::VISIBLE);
        cell->setText(chiharu::overInternet(console) || console.host.empty() ? console.name
                                                                               : console.name + "  " + console.host);
        cell->setDetailText(detailText(console));
        if (console.added_by_hand)
            allowRemoving(cell, console.host);
        else
            cell->setActionAvailable(brls::BUTTON_X, false);
    }

    void updateSilent(const std::vector<std::string>& addresses)
    {
        for (auto& [address, cell] : silentCells)
            if (!std::ranges::contains(addresses, address))
                hide(cell);
        for (const auto& address : addresses)
        {
            auto& cell = silentCells[address];
            if (!cell)
            {
                cell = newCell();
                cell->setText(address);
                cell->setDetailText("No answer");
                cell->registerClickAction([](brls::View*) {
                    showMessage("No console answers at this address. Check that it is on, or in rest mode with "
                                "\"Stay connected to the internet\" on.");
                    return true;
                });
                allowRemoving(cell, address);
            }
            cell->setVisibility(brls::Visibility::VISIBLE);
        }
    }

    void askAddress()
    {
        brls::Application::getImeManager()->openForText(
            [this](std::string address) {
                if (address.empty())
                    return;
                if (auto added = engine.addAddress(address); !added)
                    showMessage(addressErrorText(added.error()));
            },
            "Console address", "Its IPv4 address, such as 192.168.1.20. Shown on the console in Settings > Network.",
            15);
    }

    void open(const chiharu::ConsoleInfo& console)
    {
        if (chiharu::overInternet(console) && !engine.account())
        {
            showMessage("Playing away from home goes through PSN: sign in first, in Settings > Account.");
            return;
        }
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
        else if (std::ranges::none_of(state.consoles, [](const auto& c) { return !chiharu::overInternet(c); }))
            header->setSubtitle("Searching...");
        else
            // Not setSubtitle(""): borealis measures an empty label as wide
            // as the space it is offered, which squeezes the title into an
            // ellipsis. Hiding it takes it out of the layout.
            header->getView("brls/header/subtitle")->setVisibility(brls::Visibility::GONE);

        for (const auto& console : state.consoles)
            update(console);
        // A console seen on one search and not the next (the list is
        // rebuilt on a refresh or an address change) keeps its row.
        updateSilent(state.silent_addresses);
    }
};

} // namespace

brls::View* createConsolesTab(chiharu::Engine& engine)
{
    return new ConsolesTab(engine);
}
