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
        return text + tr("consoles/away");
    switch (console.presence)
    {
        case chiharu::Presence::ready:
            text += tr("consoles/ready");
            break;
        case chiharu::Presence::standby:
            text += tr("consoles/standby");
            break;
        case chiharu::Presence::not_nearby:
            text += tr("consoles/not_nearby");
            break;
        case chiharu::Presence::unknown:
            // A paired console not heard from yet: the search has just begun.
            text += console.paired ? tr("consoles/looking") : tr("consoles/unknown");
            break;
    }
    if (!console.paired)
        text += ", " + tr("consoles/not_paired");
    if (console.ping_ms)
        text += " · " + std::to_string(std::max(1, static_cast<int>(*console.ping_ms + 0.5f))) + " ms";
    return text;
}

std::string addressErrorText(chiharu::AddressError error)
{
    switch (error)
    {
        case chiharu::AddressError::invalid:
            return tr("consoles/address_invalid");
        case chiharu::AddressError::too_many:
            return tr("consoles/address_too_many");
        case chiharu::AddressError::not_saved:
            break;
    }
    return tr("consoles/address_not_saved");
}

std::string pairErrorText(chiharu::PairError error)
{
    switch (error)
    {
        case chiharu::PairError::bad_pin:
            return tr("consoles/pair_bad_pin");
        case chiharu::PairError::not_signed_in:
            return tr("consoles/pair_not_signed_in");
        case chiharu::PairError::unknown_console:
            return tr("consoles/pair_unknown_console");
        case chiharu::PairError::refused:
            return tr("consoles/pair_refused");
        case chiharu::PairError::unreachable:
            return tr("consoles/pair_unreachable");
        case chiharu::PairError::timed_out:
            return tr("consoles/pair_timed_out");
        case chiharu::PairError::cancelled:
            return {};
        case chiharu::PairError::not_saved:
            return tr("consoles/pair_not_saved");
        case chiharu::PairError::failed:
            break;
    }
    return tr("consoles/pair_failed");
}

class PairDialog : public TaskDialog
{
  public:
    using Paired = std::function<void(const chiharu::ConsoleInfo&)>;

    PairDialog(chiharu::Engine& engine, const chiharu::ConsoleInfo& console, const std::string& pin, Paired paired)
        : TaskDialog(engine, tr("consoles/pairing", console.name))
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
        header->setTitle(tr("consoles/title"));
        header->setSubtitle(tr("consoles/searching"));
        list->addView(header);

        // For a console the search doesn't find: on another subnet, say.
        // Rows go above it.
        addCell = new brls::DetailCell();
        addCell->setText(tr("consoles/add"));
        addCell->registerClickAction([this](brls::View*) {
            askAddress();
            return true;
        });
        list->addView(addCell);
        search();

        // Asks the network again at once, for a console just turned on.
        // Rows stay: borealis doesn't move the focus off a removed view.
        registerAction(tr("consoles/refresh"), brls::BUTTON_Y, [this](brls::View*) {
            this->engine.stopSearch();
            setSubtitle(tr("consoles/searching"));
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
        cell->registerAction(tr("consoles/remove"), brls::BUTTON_X, [this, address](brls::View*) {
            if (!engine.removeAddress(address))
                showMessage(tr("consoles/address_not_removed"));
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
        cell->updateActionHint(brls::BUTTON_A, console.paired ? tr("consoles/play") : tr("consoles/pair"));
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
                cell->setDetailText(tr("consoles/no_answer"));
                cell->registerClickAction([](brls::View*) {
                    showMessage(tr("consoles/silent_help"));
                    return true;
                });
                cell->updateActionHint(brls::BUTTON_A, tr("consoles/details"));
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
            tr("consoles/address_title"), tr("consoles/address_help"),
            15);
    }

    void open(const chiharu::ConsoleInfo& console)
    {
        // Paired, not heard from yet: whether it is home or away isn't
        // known, and that decides the route.
        if (console.paired && console.presence == chiharu::Presence::unknown)
        {
            showMessage(tr("consoles/still_looking"));
            return;
        }
        if (chiharu::overInternet(console) && !engine.account())
        {
            showMessage(tr("consoles/away_needs_sign_in"));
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
            tr("consoles/pin_title"), tr("consoles/pin_help"), 8);
    }

    // Not setSubtitle(""): borealis measures an empty label as wide as the
    // space it is offered, which squeezes the title into an ellipsis.
    // Hiding it takes it out of the layout.
    void setSubtitle(const std::string& text)
    {
        auto* subtitle = header->getView("brls/header/subtitle");
        if (text.empty())
        {
            subtitle->setVisibility(brls::Visibility::GONE);
            return;
        }
        header->setSubtitle(text);
        subtitle->setVisibility(brls::Visibility::VISIBLE);
    }

    void show(const chiharu::NetworkState& state)
    {
        bool anyHere = std::ranges::any_of(state.consoles, [](const auto& c) {
            return c.presence == chiharu::Presence::ready || c.presence == chiharu::Presence::standby;
        });
        if (state.failed)
            setSubtitle(tr("consoles/search_failed"));
        else if (!state.network_available)
            setSubtitle(tr("consoles/no_network"));
        else
            setSubtitle(anyHere ? "" : tr("consoles/searching"));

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
