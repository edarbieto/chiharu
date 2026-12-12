// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include <borealis.hpp>
#include <engine.hpp>

#include <functional>
#include <memory>
#include <string>
#include <utility>

// One of Chiharu's strings in the system's language (i18n/<locale>/
// chiharu.json), English when it has none; {} marks are filled in order.
template <class... Args>
std::string tr(const std::string& key, Args&&... args)
{
    return brls::getStr("chiharu/" + key, std::forward<Args>(args)...);
}

brls::View* createConsolesTab(chiharu::Engine& engine);
brls::View* createSettingsTab(chiharu::Engine& engine);

// Opens the PSN sign-in dialog; signedIn runs on the UI thread on success.
void openSignIn(chiharu::Engine& engine, std::function<void()> signedIn);
// Joins the tailnet: a QR code to approve this device, closing once it is
// connected. Closed before that, the device leaves the tailnet again.
void openTailscaleSignIn(chiharu::Engine& engine, std::function<void()> changed);

void showMessage(const std::string& text);

// Pushes the full-screen stream; it ends the stream when it goes away.
void openStream(chiharu::Engine& engine, const chiharu::ConsoleInfo& console);

// A vertical, scrollable list of cells with the sidebar's padding, the
// standard look of a settings page.
inline brls::Box* addScrollingList(brls::ScrollingFrame* frame)
{
    auto style = brls::getStyle();
    auto* list = new brls::Box(brls::Axis::COLUMN);
    list->setAlignItems(brls::AlignItems::STRETCH);
    list->setPadding(style["brls/sidebar/padding_top"], style["brls/sidebar/padding_right"],
        style["brls/sidebar/padding_bottom"], style["brls/sidebar/padding_left"]);
    frame->setContentView(list);
    return list;
}

// The content of a dialog that owns the engine's task (sign-in, pairing).
// However the dialog goes away, by its button or with B, the task is
// cancelled with it.
class TaskDialog : public brls::Box
{
  public:
    TaskDialog(chiharu::Engine& engine, const std::string& text)
        : brls::Box(brls::Axis::COLUMN)
        , engine(engine)
    {
        auto style = brls::getStyle();
        setAlignItems(brls::AlignItems::CENTER);
        setPadding(style["brls/dialog/paddingTopBottom"], style["brls/dialog/paddingLeftRight"],
            style["brls/dialog/paddingTopBottom"], style["brls/dialog/paddingLeftRight"]);

        status = new brls::Label();
        status->setFontSize(style["brls/dialog/fontSize"]);
        status->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        status->setSingleLine(false);
        status->setText(text);
        addView(status);

        dialog = new brls::Dialog(this);
        dialog->addButton(tr("app/cancel"), [] {});
    }

    ~TaskDialog() override
    {
        engine.cancelTask();
    }

    void open()
    {
        dialog->open();
    }

    // Runs f on the UI thread, only while this dialog exists. For callbacks
    // that arrive on engine threads.
    void later(std::function<void()> f)
    {
        brls::sync([weak = std::weak_ptr<bool>(alive), f = std::move(f)] {
            if (weak.lock())
                f();
        });
    }

    // Closes the dialog, then runs then.
    void finish(std::function<void()> then = [] {})
    {
        dialog->close(std::move(then));
    }

  protected:
    chiharu::Engine& engine;
    brls::Label* status;

  private:
    brls::Dialog* dialog;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
};
