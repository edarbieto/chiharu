// SPDX-License-Identifier: AGPL-3.0-only

#include "tabs.hpp"

#include <cstdio>
#include <cstdlib>

#ifdef DEBUG
#include <malloc.h>
#include <switch.h>

// Prototype measurement: heap in use every few seconds. The kernel's "used
// memory" is useless here because libnx maps the whole heap at startup;
// malloc's counters are what the app (and Mesa/deko3d) actually take.
static void logMemory()
{
    struct mallinfo info = mallinfo();
    brls::Logger::info("heap: {:.1f} MiB in use, {:.1f} MiB arena (applet type {})",
        info.uordblks / 1048576.0, info.arena / 1048576.0,
        static_cast<int>(appletGetAppletType()));
}

// The core logs through svcOutputDebugString, which only a debugger sees;
// the linker wraps it (see CMakeLists.txt) so debug builds show its lines
// with the rest of the nxlink output.
extern "C" Result __wrap_svcOutputDebugString(const char* text, u64 size)
{
    std::fwrite(text, 1, size, stderr);
    return 0;
}
#endif

int main()
{
    if (!brls::Application::init())
    {
        brls::Logger::error("Unable to init borealis");
        return EXIT_FAILURE;
    }

    brls::Application::createWindow("Chiharu");
    brls::Application::getPlatform()->setThemeVariant(brls::ThemeVariant::DARK);

    auto engine = chiharu::Engine::open("sdmc:/switch/chiharu");
    if (!engine)
    {
        brls::Logger::error("Unable to open the engine ({})", static_cast<int>(engine.error()));
        return EXIT_FAILURE;
    }

    auto* tabs = new brls::TabFrame();
    tabs->addTab("Consoles", [&engine] { return createConsolesTab(**engine); });
    tabs->addTab("Settings", [&engine] { return createSettingsTab(**engine); });

    auto* frame = new brls::AppletFrame(tabs);
    frame->setTitle("Chiharu");
    brls::Application::pushActivity(new brls::Activity(frame));

#ifdef DEBUG
    brls::RepeatingTimer memoryTimer;
    memoryTimer.setCallback(logMemory);
    memoryTimer.start(5000);
#endif

    while (brls::Application::mainLoop())
        ;

    return EXIT_SUCCESS;
}
