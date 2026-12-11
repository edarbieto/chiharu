// SPDX-License-Identifier: AGPL-3.0-only
//
// Stream, controls and advanced values are not stored yet; the account is real.

#include "tabs.hpp"

namespace
{

brls::Header* header(const std::string& title)
{
    auto* h = new brls::Header();
    h->setTitle(title);
    return h;
}

brls::SelectorCell* selector(const std::string& title, std::vector<std::string> values, int selected)
{
    auto* cell = new brls::SelectorCell();
    cell->init(title, std::move(values), selected, [](int) {});
    return cell;
}

brls::BooleanCell* toggle(const std::string& title, bool on)
{
    auto* cell = new brls::BooleanCell();
    cell->init(title, on, [](bool) {});
    return cell;
}

} // namespace

static void showAccount(brls::DetailCell* cell, chiharu::Engine& engine)
{
    auto account = engine.account();
    cell->setDetailText(account ? *account : "Not signed in");
}

brls::View* createSettingsTab(chiharu::Engine& engine)
{
    auto* frame = new brls::ScrollingFrame();
    auto* list  = addScrollingList(frame);

    list->addView(header("Stream"));
    list->addView(selector("Resolution", { "360p", "540p", "720p", "1080p" }, 2));
    list->addView(selector("Frame rate", { "30 fps", "60 fps" }, 1));
    list->addView(selector("Bitrate", { "Auto", "5 Mbps", "10 Mbps", "15 Mbps", "20 Mbps", "30 Mbps" }, 0));

    list->addView(header("Controls"));
    list->addView(toggle("Swap A/B and X/Y", false));
    list->addView(toggle("Motion controls", true));

    list->addView(header("Account"));
    auto* account = new brls::DetailCell();
    account->setText("PSN account");
    showAccount(account, engine);
    // The cell outlives both dialogs: they are modal over this tab.
    account->registerClickAction([account, &engine](brls::View*) {
        if (!engine.account())
        {
            openSignIn(engine, [account, &engine] { showAccount(account, engine); });
            return true;
        }
        auto* dialog = new brls::Dialog("Sign out of " + *engine.account() + "?\nPaired consoles stay paired.");
        dialog->addButton("Cancel", [] {});
        dialog->addButton("Sign out", [account, &engine] {
            engine.signOut();
            showAccount(account, engine);
        });
        dialog->open();
        return true;
    });
    list->addView(account);

    list->addView(header("Advanced"));
    list->addView(toggle("Stream statistics overlay", false));

    return frame;
}
