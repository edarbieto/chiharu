// SPDX-License-Identifier: AGPL-3.0-only

#include "tabs.hpp"

#include <cstdio>
#include <cstdlib>
#include <string_view>

#ifdef DEBUG
#include <arpa/inet.h>
#include <sys/iosupport.h>

#include <mutex>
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

// Started from hbmenu rather than through nxlink (away from home, say),
// the log has nowhere to go: it goes to the SD card, and the next run
// through nxlink shows it first.
static constexpr const char* awayLog = "sdmc:/switch/chiharu/log.txt";
// Where a printed log is kept: printing it doesn't tell whether anyone on
// the other end received it.
static constexpr const char* printedLog = "sdmc:/switch/chiharu/log.old.txt";

// stdout and stderr, from every thread, write through the standard
// streams' devices: replacing those two sends both into one file. Opening
// the file twice instead (freopen on each) fails for the second: the
// Switch's file system lets only one handle write a file.
static std::FILE* awayFile;
static std::mutex awayMutex;

static ssize_t writeAway(struct _reent*, void*, const char* text, size_t size)
{
    std::scoped_lock lock(awayMutex);
    std::fwrite(text, 1, size, awayFile);
    std::fflush(awayFile);
    return static_cast<ssize_t>(size);
}

static devoptab_t awayDevice{}; // only writing is needed

static void routeLog()
{
    if (__nxlink_host.s_addr == 0)
    {
        awayFile = std::fopen(awayLog, "w");
        if (!awayFile)
            return;
        awayDevice.name        = "away";
        awayDevice.write_r     = writeAway;
        devoptab_list[STD_OUT] = &awayDevice;
        devoptab_list[STD_ERR] = &awayDevice;
        std::setvbuf(stdout, nullptr, _IOLBF, 0);
        std::fprintf(stderr, "log: started without nxlink\n");
        return;
    }
    if (std::FILE* previous = std::fopen(awayLog, "r"))
    {
        std::fprintf(stderr, "---- log of the last run away from nxlink\n");
        char line[512];
        while (std::fgets(line, sizeof line, previous))
            std::fputs(line, stderr);
        std::fclose(previous);
        std::remove(printedLog);
        std::rename(awayLog, printedLog);
        std::fprintf(stderr, "---- end of that log\n");
    }
}
#endif

int main(int argc, char** argv)
{
#ifdef DEBUG
    routeLog();
    // nxlink chiharu.nro --force-tunnel: the tunnel even at home, to test
    // it with the log at hand.
    for (int i = 1; i < argc; ++i)
        if (std::string_view(argv[i]) == "--force-tunnel")
            setenv("CHIHARU_FORCE_TUNNEL", "1", 1);
#else
    (void)argc;
    (void)argv;
#endif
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
    tabs->addTab(tr("app/consoles"), [&engine] { return createConsolesTab(**engine); });
    tabs->addTab(tr("app/settings"), [&engine] { return createSettingsTab(**engine); });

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
