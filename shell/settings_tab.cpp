// SPDX-License-Identifier: AGPL-3.0-only
//
// Every change is saved at once and applies to the next stream.

#include "tabs.hpp"

namespace
{

brls::Header* header(const std::string& title)
{
    auto* h = new brls::Header();
    h->setTitle(title);
    return h;
}

template <class T>
struct Choice
{
    std::string label;
    T value;
};

// Changes one setting, saves them all, and says so if the card refused.
template <class Apply>
void change(chiharu::Engine& engine, Apply apply)
{
    auto settings = engine.settings();
    apply(settings);
    if (!engine.saveSettings(settings))
        showMessage(tr("settings/not_saved"));
}

// A setting picked from a list. A saved value not in the list (edited by
// hand) shows the first entry until changed.
template <class T>
brls::SelectorCell* selector(chiharu::Engine& engine, const std::string& title, std::vector<Choice<T>> choices,
    T chiharu::Settings::*field)
{
    std::vector<std::string> labels;
    int selected = 0;
    for (std::size_t i = 0; i < choices.size(); ++i)
    {
        labels.push_back(choices[i].label);
        if (choices[i].value == engine.settings().*field)
            selected = static_cast<int>(i);
    }
    auto* cell = new brls::SelectorCell();
    cell->init(title, std::move(labels), selected, [&engine, choices, field](int index) {
        change(engine, [&](chiharu::Settings& settings) { settings.*field = choices[index].value; });
    });
    return cell;
}

brls::BooleanCell* toggle(chiharu::Engine& engine, const std::string& title, bool chiharu::Settings::*field)
{
    auto* cell = new brls::BooleanCell();
    cell->init(title, engine.settings().*field, [&engine, field](bool on) {
        change(engine, [&](chiharu::Settings& settings) { settings.*field = on; });
    });
    return cell;
}

// A page of text (help, licences): borealis' text dialog centres it with
// wide margins, so a dozen lines overflow it. Smaller, left-aligned and
// with narrower margins they fit, in German too.
void showText(const std::string& text)
{
    auto* label = new brls::Label();
    label->setText(text);
    label->setFontSize(18);
    label->setSingleLine(false);

    auto* box = new brls::Box();
    box->setPadding(40, 50, 40, 50);
    box->addView(label);

    auto* dialog = new brls::Dialog(box);
    dialog->addButton(tr("app/ok"), [] {});
    dialog->open();
}

// A row that shows a value, or opens a longer text when there is one.
brls::DetailCell* textCell(const std::string& title, const std::string& detail, const std::string& text)
{
    auto* cell = new brls::DetailCell();
    cell->setText(title);
    if (!detail.empty())
        cell->setDetailText(detail);
    if (!text.empty())
        cell->registerClickAction([text](brls::View*) {
            showText(text);
            return true;
        });
    return cell;
}

} // namespace

static void showAccount(brls::DetailCell* cell, chiharu::Engine& engine)
{
    auto account = engine.account();
    cell->setDetailText(account ? *account : tr("settings/not_signed_in"));
}

brls::View* createSettingsTab(chiharu::Engine& engine)
{
    auto* frame = new brls::ScrollingFrame();
    auto* list  = addScrollingList(frame);

    using chiharu::Settings;
    list->addView(header(tr("settings/stream")));
    list->addView(selector<std::uint32_t>(engine, tr("settings/resolution"),
        { { "360p", 360 }, { "540p", 540 }, { "720p", 720 }, { "1080p", 1080 } }, &Settings::height));
    list->addView(selector<std::uint32_t>(engine, tr("settings/frame_rate"), { { "30 fps", 30 }, { "60 fps", 60 } }, &Settings::fps));
    list->addView(selector<std::uint32_t>(engine, tr("settings/bitrate"),
        { { tr("settings/auto"), 0 }, { "5 Mbps", 5000 }, { "10 Mbps", 10000 }, { "15 Mbps", 15000 }, { "20 Mbps", 20000 },
            { "30 Mbps", 30000 } },
        &Settings::bitrate_kbps));
    list->addView(selector<bool>(engine, tr("settings/codec"), { { "H.264", false }, { "H.265", true } }, &Settings::hevc));
    list->addView(toggle(engine, tr("settings/frame_pacing"), &Settings::frame_pacing));

    // Through PSN the network, not the Switch, sets the limits.
    list->addView(header(tr("settings/away")));
    list->addView(selector<std::uint32_t>(engine, tr("settings/resolution"),
        { { "360p", 360 }, { "540p", 540 }, { "720p", 720 }, { "1080p", 1080 } }, &Settings::away_height));
    list->addView(selector<std::uint32_t>(engine, tr("settings/bitrate"),
        { { "2 Mbps", 2000 }, { "3 Mbps", 3000 }, { "5 Mbps", 5000 }, { "8 Mbps", 8000 }, { "10 Mbps", 10000 },
            { "15 Mbps", 15000 } },
        &Settings::away_bitrate_kbps));
    list->addView(textCell(tr("settings/away_help"), "", tr("settings/away_help_text")));

    list->addView(header(tr("settings/controls")));
    list->addView(toggle(engine, tr("settings/swap_buttons"), &Settings::swap_buttons));
    list->addView(selector<std::uint32_t>(engine, tr("settings/vibration"),
        { { tr("settings/off"), 0 }, { tr("settings/low"), 1 }, { tr("settings/mid"), 2 }, { tr("settings/high"), 3 } },
        &Settings::vibration));

    list->addView(header(tr("settings/account")));
    auto* account = new brls::DetailCell();
    account->setText(tr("settings/psn_account"));
    showAccount(account, engine);
    // The cell outlives both dialogs: they are modal over this tab.
    account->registerClickAction([account, &engine](brls::View*) {
        if (!engine.account())
        {
            openSignIn(engine, [account, &engine] { showAccount(account, engine); });
            return true;
        }
        auto* dialog = new brls::Dialog(tr("settings/sign_out_question", *engine.account()));
        dialog->addButton(tr("app/cancel"), [] {});
        dialog->addButton(tr("settings/sign_out"), [account, &engine] {
            engine.signOut();
            showAccount(account, engine);
        });
        dialog->open();
        return true;
    });
    list->addView(account);

    list->addView(header(tr("settings/about")));
    list->addView(textCell(tr("settings/version"), CHIHARU_VERSION, {}));
    list->addView(textCell(tr("settings/licenses"), "", tr("settings/licenses_text")));

    return frame;
}
