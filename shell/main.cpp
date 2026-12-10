// SPDX-License-Identifier: AGPL-3.0-only

#include "tabs.hpp"

#include <cstdlib>

int main()
{
    if (!brls::Application::init())
    {
        brls::Logger::error("Unable to init borealis");
        return EXIT_FAILURE;
    }

    brls::Application::createWindow("Chiharu");
    brls::Application::getPlatform()->setThemeVariant(brls::ThemeVariant::DARK);

    auto* tabs = new brls::TabFrame();
    tabs->addTab("Consoles", createConsolesTab);
    tabs->addTab("Settings", createSettingsTab);

    auto* frame = new brls::AppletFrame(tabs);
    frame->setTitle("Chiharu");
    brls::Application::pushActivity(new brls::Activity(frame));

    while (brls::Application::mainLoop())
        ;

    return EXIT_SUCCESS;
}
