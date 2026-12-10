// SPDX-License-Identifier: AGPL-3.0-only

#include <borealis.hpp>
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

    auto* label = new brls::Label();
    label->setText("Chiharu");
    brls::Application::pushActivity(new brls::Activity(label));

    while (brls::Application::mainLoop())
        ;

    return EXIT_SUCCESS;
}
