// The PS Vita entry point (vita_main.hpp).
//
// Everything lives in ux0:data/chronicle/:
//   data/ or data.zip  the game data extracted with dcdata on a PC
//   save/              saves and settings
//   args.txt           extra command-line words, as on the Switch
//   log.txt            stdout and stderr of the last run
//   memlog.txt         memory use, sampled every two seconds (Phase 1's measurement)

#include "vita_main.hpp"

#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <psp2/touch.h>

#include <malloc.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "vita_memory.hpp"

// The build named in the logs.
#define VITA_BUILD_TAG "Chronicle on PS Vita, build " __DATE__ " " __TIME__ " (v120: release candidate, new LiveArea)"

// The rear touchpad stands in for the buttons the Vita lacks: its top left is L2 (the camera behind
// the player, in a dungeon), its top right R2 (the first-person look). Only the top half counts, so
// holding the Vita presses nothing. Read with the pad, each pad read.
extern "C" unsigned VitaRearTouchButtons() {
    static bool started = false;
    if (!started) {
        sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
        started = true;
    }
    SceTouchData touch{};
    if (sceTouchPeek(SCE_TOUCH_PORT_BACK, &touch, 1) < 1) return 0;
    unsigned buttons = 0;
    for (unsigned i = 0; i < touch.reportNum && i < SCE_TOUCH_MAX_REPORT; i++) {
        const int x = touch.report[i].x, y = touch.report[i].y; // the back panel: x 0-1919, y about 108-889
        if (y >= 500) continue;
        buttons |= x < 960 ? 0x0001u /* L2 */ : 0x0002u /* R2 */;
    }
    return buttons;
}

// The newlib heap VitaSDK gives the program. The default is small; the game's arenas, the data
// archive index and the decoded assets all come from here. The executable's own globals take another
// ~35 MB (the PS2's 26 MB GlobalDataBuffer among them), so 240 MB keeps the total well inside the
// ~365 MB extended-memory budget with room for stacks, SDL and the kernel's own use.
extern "C" {
__attribute__((used)) int          _newlib_heap_size_user = 270 * 1024 * 1024;
}

namespace dc::platform {
void VitaAllocTraceDump(std::FILE *log);
extern volatile unsigned g_vgl_free[3]; // vitaGL free memory (vram, ram, phycont), sampled by the renderer
}

namespace {

constexpr const char *kRoot = "ux0:data/chronicle";

std::atomic<bool> g_running{true};
std::size_t       g_peak_heap = 0;
std::size_t       g_peak_arenas = 0;

void LogMemory(std::FILE *log, unsigned seconds) {
    struct mallinfo info = mallinfo();
    std::size_t     heap = static_cast<std::size_t>(info.uordblks);
    std::size_t     arenas = dc::platform::VitaArenaBytes();
    g_peak_heap = heap > g_peak_heap ? heap : g_peak_heap;
    g_peak_arenas = arenas > g_peak_arenas ? arenas : g_peak_arenas;

    SceKernelFreeMemorySizeInfo free_info{};
    free_info.size = sizeof(free_info);
    sceKernelGetFreeMemorySize(&free_info);

    std::fprintf(log,
                 "t=%4us heap_used=%6.1f MB (peak %6.1f)  arenas=%6.1f MB (peak %6.1f)  "
                 "free_user=%6.1f MB  free_cdram=%6.1f MB  cpu=%d MHz  gl free vram %.1f ram %.1f phycont %.1f MB\n",
                 seconds, heap / 1048576.0, g_peak_heap / 1048576.0, arenas / 1048576.0, g_peak_arenas / 1048576.0,
                 free_info.size_user / 1048576.0, free_info.size_cdram / 1048576.0, scePowerGetArmClockFrequency(),
                 dc::platform::g_vgl_free[0] / 1048576.0, dc::platform::g_vgl_free[1] / 1048576.0,
                 dc::platform::g_vgl_free[2] / 1048576.0);
    std::fflush(log);
}

void MemoryLogger() {
    std::string   path = std::string(kRoot) + "/memlog.txt";
    std::FILE    *log = std::fopen(path.c_str(), "w");
    if (log == nullptr) {
        return;
    }
    std::fprintf(log, VITA_BUILD_TAG ". Newlib heap: %d MB.\n",
                 _newlib_heap_size_user / (1024 * 1024));
    unsigned seconds = 0;
    while (g_running.load()) {
        LogMemory(log, seconds);
        if (seconds % 6 == 4) dc::platform::VitaAllocTraceDump(log);
        std::this_thread::sleep_for(std::chrono::seconds(2));
        seconds += 2;
    }
    LogMemory(log, seconds);
    dc::platform::VitaAllocTraceDump(log);
    std::fprintf(log, "exit: peak heap %.1f MB, peak arenas %.1f MB\n", g_peak_heap / 1048576.0,
                 g_peak_arenas / 1048576.0);
    std::fclose(log);
}

} // namespace

namespace dc::platform {

int VitaMain(int argc, const char **argv, VitaRunFunction run) {
    // A marker written before anything else, so a start that dies early still shows how far it got.
    mkdir(kRoot, 0777);
    if (std::FILE *marker = std::fopen("ux0:data/chronicle/started.txt", "w")) {
        std::fprintf(marker, "VitaMain reached\n");
        std::fclose(marker);
    }
    // The game's logic ran on a 294 MHz PS2; give the Cortex-A9 its full 444 MHz.
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);

    mkdir(kRoot, 0777);
    std::string log_path = std::string(kRoot) + "/log.txt";
    // Emptied first, then both streams append: a stream opened to write from the start wrote over
    // the other's first lines (the start-up's).
    if (std::FILE *fresh = std::fopen(log_path.c_str(), "w")) std::fclose(fresh);
    std::freopen(log_path.c_str(), "a", stdout);
    std::freopen(log_path.c_str(), "a", stderr);
    std::fprintf(stderr, VITA_BUILD_TAG "\n");
    // Buffered, and written out by a thread twice a second: every unbuffered line was its own write
    // to the memory card, and a burst of them (the profile report) held up a frame.
    static char out_buffer[32 * 1024], err_buffer[64 * 1024];
    setvbuf(stdout, out_buffer, _IOFBF, sizeof out_buffer);
    setvbuf(stderr, err_buffer, _IOFBF, sizeof err_buffer);
    std::thread([] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            std::fflush(stdout);
            std::fflush(stderr);
        }
    }).detach();

    // The PC port keeps up to 64 MB of decoded PNGs to skip decoding a texture twice; on the Vita that
    // memory is worth more than the time. args.txt can turn it back on with --env DC_PNG_CACHE=1.
    setenv("DC_PNG_CACHE", "0", 0);

    // The engine's paths treat "ux0:..." as relative and prefix the working directory (app0:), so
    // the game runs inside kRoot and names its folders relative to it.
    if (chdir(kRoot) != 0) {
        std::fprintf(stderr, "vita: cannot enter %s\n", kRoot);
    }
    std::string data = "data";
    std::string save = "save";
    mkdir((std::string(kRoot) + "/save").c_str(), 0777);

    std::vector<std::string> words;
    if (std::ifstream args_file(std::string(kRoot) + "/args.txt"); args_file) {
        std::string word;
        while (args_file >> word) {
            words.push_back(std::move(word));
        }
    }
    std::vector<const char *> args;
    args.push_back(argc > 0 && argv != nullptr && argv[0] != nullptr ? argv[0] : "darkcloud");
    args.push_back("--data");
    args.push_back(data.c_str());
    args.push_back("--save");
    args.push_back(save.c_str());
    for (std::size_t i = 0; i < words.size(); ++i) {
        if (words[i] == "--env" && i + 1 < words.size()) {
            const std::string &setting = words[++i];
            const std::size_t  equals = setting.find('=');
            if (equals != std::string::npos && equals > 0) {
                setenv(setting.substr(0, equals).c_str(), setting.c_str() + equals + 1, 1);
            }
            continue;
        }
        args.push_back(words[i].c_str());
    }
    args.push_back(nullptr);

    // Diagnostics are asked for in args.txt ("--env DC_VITA_DIAG=1"): memlog.txt, load and draw
    // timing, the renderer's reports. Without it the log holds the start-up and any errors.
    std::thread memory_logger;
    if (std::getenv("DC_VITA_DIAG") != nullptr) {
        setenv("DC_PERF_TRANSITIONS", "1", 0);
        setenv("DC_PERF_GAME_PHASES", "1", 0);
        memory_logger = std::thread(MemoryLogger);
    }

    char cwd[256] = {};
    std::fprintf(stderr, "vita: working directory %s, data in %s\n", getcwd(cwd, sizeof(cwd)) ? cwd : "?",
                 data.c_str());
    std::fprintf(stderr, "startup: the game's main begins %.0f ms after the process started\n", sceKernelGetProcessTimeWide() / 1000.0);
    const int result = run(static_cast<int>(args.size()) - 1, args.data());
    std::fprintf(stderr, "vita: game returned %d\n", result);

    g_running.store(false);
    if (memory_logger.joinable()) memory_logger.join();
    sceKernelExitProcess(result);
    return result;
}

void VitaDisplaySize(int &width, int &height) {
    width = 960;
    height = 544;
}

// GPU memory is short: render at the PS2's own 640x480 and stretch it at present.
void VitaConfigureRenderer(gfx::RendererConfig &config) { config.render_scale = 1.0f; }

void VitaShowMissingData() {
    std::fprintf(stderr,
                 "vita: no game data. On a PC, extract your disc with dcdata and copy the data folder to "
                 "%s/data on the Vita.\n",
                 kRoot);
}

} // namespace dc::platform
