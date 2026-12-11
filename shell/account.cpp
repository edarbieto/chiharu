// SPDX-License-Identifier: AGPL-3.0-only
//
// PSN sign-in: the console has no browser, so the user approves on a phone
// by scanning a QR code; the phone then shows the same code as the dialog.

#include "tabs.hpp"

#include <qrcodegen.h>

#include <array>

namespace
{

class QrCode : public brls::View
{
  public:
    explicit QrCode(float side)
    {
        setWidth(side);
        setHeight(side);
        setVisibility(brls::Visibility::GONE);
    }

    void setText(const std::string& text)
    {
        std::array<std::uint8_t, qrcodegen_BUFFER_LEN_MAX> temp{};
        valid = qrcodegen_encodeText(text.c_str(), temp.data(), code.data(), qrcodegen_Ecc_LOW,
            qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX, qrcodegen_Mask_AUTO, true);
        setVisibility(valid ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style, brls::FrameContext*) override
    {
        if (!valid)
            return;
        // Dark on light with a quiet zone, whatever the theme: phone
        // cameras expect it.
        constexpr int quiet = 2;
        int size            = qrcodegen_getSize(code.data());
        float module        = std::min(width, height) / static_cast<float>(size + quiet * 2);

        nvgBeginPath(vg);
        nvgRect(vg, x, y, width, height);
        nvgFillColor(vg, nvgRGB(255, 255, 255));
        nvgFill(vg);

        nvgBeginPath(vg);
        for (int row = 0; row < size; ++row)
            for (int column = 0; column < size; ++column)
                if (qrcodegen_getModule(code.data(), column, row))
                    nvgRect(vg, x + (column + quiet) * module, y + (row + quiet) * module, module, module);
        nvgFillColor(vg, nvgRGB(0, 0, 0));
        nvgFill(vg);
    }

  private:
    std::array<std::uint8_t, qrcodegen_BUFFER_LEN_MAX> code{};
    bool valid = false;
};

class SignInDialog : public TaskDialog
{
  public:
    SignInDialog(chiharu::Engine& engine, std::function<void()> signedIn)
        : TaskDialog(engine, "Preparing sign-in...")
    {
        qr = new QrCode(320);
        qr->setMarginTop(20);
        addView(qr);

        engine.startSignIn(
            [this](const chiharu::SignInPrompt& prompt) { later([this, prompt] { show(prompt); }); },
            [this, signedIn = std::move(signedIn)](std::expected<std::string, chiharu::SignInError> result) {
                later([this, signedIn, result] { done(result, signedIn); });
            });
    }

  private:
    QrCode* qr;

    void show(const chiharu::SignInPrompt& prompt)
    {
        switch (prompt.step)
        {
            case chiharu::SignInStep::preparing:
                status->setText("Preparing sign-in...");
                break;
            case chiharu::SignInStep::awaiting_approval:
                status->setText("Scan with your phone and sign in to PSN.\nThe phone will show the code " + prompt.code + ".");
                qr->setText(prompt.url);
                break;
            case chiharu::SignInStep::signing_in:
                status->setText("Signing in...");
                qr->setVisibility(brls::Visibility::GONE);
                break;
        }
    }

    void done(const std::expected<std::string, chiharu::SignInError>& result, const std::function<void()>& signedIn)
    {
        if (result)
        {
            finish(signedIn);
            return;
        }
        std::string message;
        switch (result.error())
        {
            case chiharu::SignInError::cancelled:
                return; // the dialog is already closing
            case chiharu::SignInError::declined:
                message = "Sign-in was declined on the phone.";
                break;
            case chiharu::SignInError::expired:
                message = "The sign-in codes expired. Try again.";
                break;
            case chiharu::SignInError::network:
                message = "Could not reach PSN. Check the connection.";
                break;
            case chiharu::SignInError::failed:
                message = "Sign-in failed.";
                break;
        }
        finish([message] { showMessage(message); });
    }
};

} // namespace

void openSignIn(chiharu::Engine& engine, std::function<void()> signedIn)
{
    (new SignInDialog(engine, std::move(signedIn)))->open();
}

void showMessage(const std::string& text)
{
    auto* dialog = new brls::Dialog(text);
    dialog->addButton("OK", [] {});
    dialog->open();
}
