// The PS Vita renderer (Phase 2 of the Vita port), on vitaGL.
//
// It draws each gfx call as the game makes it, straight into the back buffer, instead of recording
// display lists and replaying them as Kazarov's Vulkan renderer does: the console builds turn frame
// interpolation off, so a tick's drawing is shown once, at its present. Phase 2 covers what the
// title screen needs: textures (RGBA and the PS2's 8-bit paletted ones), 2D draws with the GS
// blend modes, alpha test, scissor, depth and clears, letterboxed into the 960x544 screen. 3D meshes,
// off-screen render targets and fog are left for Phase 3 (they are accepted and skipped).
//
// vitaGL compiles its shaders on the Vita with SceShaccCg, which homebrew loads from
// ur0:data/libshacccg.suprx (extracted with ShaRKBR33D).

#include "gfx/displaylist.hpp"
#include "gfx/gfx.hpp"

#include <vitaGL.h>
// In the vitaGL built from source (vita.cmake DC_VITA_VITAGL), not yet in the SDK header.
extern "C" void vglSetFramebufferStoreLoadMode(GLuint id, GLboolean store, GLboolean load);
#include <psp2/kernel/processmgr.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/gxm.h>
extern "C" void vglSetupRenderTargetScenesNum(uint8_t display_size, uint8_t fbo_size); // our vitaGL build has it

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <sys/stat.h>
#include <unordered_map>
#include <vector>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <atomic>
#include <cstdint>
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>

namespace dc::platform {
volatile unsigned g_vgl_free[3] = {0, 0, 0};
}

// Ticks whose rendering was skipped (see RenderList), since the last profile line.
static unsigned long long g_skipped_ticks_window = 0;
// Set by MGEndFrame (mglib.cpp) when a tick's logic ran past its slot: that tick isn't rendered.
extern "C" volatile int g_vita_tick_late = 0;
extern "C" unsigned long long g_vita_wait_us = 0;
static unsigned long long g_tick_wall_us = 0, g_last_begin_us = 0;
static unsigned long long g_prof_slots[8] = {};
static unsigned long long g_sub_us[8] = {}, g_d2_verts = 0;
static GLuint g_cur_program = 0;
static GLenum g_front_face = GL_CW;
// Shadow volumes push their depth back by this many units, so a volume's end lying on the ground
// fails the depth test against it; L + R + Left cycles it (testing).
static const float kVolumeOffsets[] = {0.0f, 0.0f, 0.0f, 0.0f};
// How shadow volumes pick their faces (L + R + Left cycles, testing): 0 GL culling, 1 culling done by
// two-sided stencil ops, 2 the same with the sides swapped.
static bool Diag(); // whether timing reports go to the log (DC_VITA_DIAG)
static int g_volume_mode = 0; // GL culling, as the game asks
// Shadows on or off: L + R + Left switches, and the choice is kept in ux0:data/chronicle/shadows.txt.
static std::atomic<bool> g_shadows_on{false}; // off until asked for: they cost the most of anything
static const char *const kShadowsFile = "ux0:data/chronicle/shadows.txt";
static void LoadShadowsSetting() {
    if (std::FILE *file = std::fopen(kShadowsFile, "r")) {
        char text[8] = {};
        std::fgets(text, sizeof text, file);
        std::fclose(file);
        g_shadows_on = text[0] != '0';
    }
    std::fprintf(stderr, "gfx: shadows %s (L + R + Left switches them)\n", g_shadows_on ? "on" : "off");
}
static void SaveShadowsSetting() {
    if (std::FILE *file = std::fopen(kShadowsFile, "w")) {
        std::fputs(g_shadows_on ? "1\n" : "0\n", file);
        std::fclose(file);
    }
}
// Wide (the picture fills the screen, more of the world at the sides) or 4:3: L + R + Right switches,
// and the choice is kept in ux0:data/chronicle/aspect.txt.
static std::atomic<bool> g_wide{true};
static const char *const kAspectFile = "ux0:data/chronicle/aspect.txt";
static void LoadAspectSetting() {
    if (std::FILE *file = std::fopen(kAspectFile, "r")) {
        char text[8] = {};
        std::fgets(text, sizeof text, file);
        std::fclose(file);
        g_wide = text[0] != '4';
    }
    std::fprintf(stderr, "gfx: picture %s (L + R + Right switches)\n", g_wide ? "wide" : "4:3");
}
// Performance mode: no depth-of-field blur in town and the water drawn in one pass from the game's
// own copy of the frame instead of the three-pass refraction. L + R + Up switches; kept in perf.txt.
static std::atomic<bool> g_perf_mode{true};
static const char *const kPerfFile = "ux0:data/chronicle/perf.txt";
static void LoadPerfSetting() {
    if (std::FILE *file = std::fopen(kPerfFile, "r")) {
        char text[8] = {};
        std::fgets(text, sizeof text, file);
        std::fclose(file);
        g_perf_mode = text[0] != '0';
    }
    std::fprintf(stderr, "gfx: performance mode %s (L + R + Up switches)\n", g_perf_mode ? "on" : "off");
}
static void SavePerfSetting() {
    if (std::FILE *file = std::fopen(kPerfFile, "w")) {
        std::fputs(g_perf_mode ? "1\n" : "0\n", file);
        std::fclose(file);
    }
}
static void SaveAspectSetting() {
    if (std::FILE *file = std::fopen(kAspectFile, "w")) {
        std::fputs(g_wide ? "wide\n" : "4:3\n", file);
        std::fclose(file);
    }
}
static int g_volume_offset = 0;
static int g_main_scenes = 1, g_other_scenes = 1;
static unsigned long long g_drawcall_n[4] = {}, g_drawcall_us[4] = {}, g_drawcall_tris[4] = {};
// Snapshots of the main image: copied, or reused because the main image has not changed since but
// for draws that sample the copy (a run of sprites over the frame); and the main depth's last user.
static unsigned long long g_snap_copied = 0, g_snap_reused = 0, g_depth_dropped = 0;
static unsigned long long g_snap_why_overlap = 0, g_snap_why_other = 0;
static std::map<std::string, unsigned long long> g_snap_names;
static unsigned long long g_batched_draws = 0, g_batch_flushes = 0;
static unsigned long long g_draws_discard = 0, g_draws_plain = 0;

// --- The GL thread ---------------------------------------------------------------------------------
// The tick's render and present run on a second core while the game works out the next tick. All GL
// work is serialised by g_gl_mutex: the GL thread holds it one command at a time, the game thread's
// own calls (textures, meshes) take it too, so they slot in between commands.
static std::recursive_mutex g_gl_mutex;
using GlLock = std::lock_guard<std::recursive_mutex>;
static std::mutex                        g_q_mutex;
static std::condition_variable           g_q_cv, g_q_done;
static std::deque<std::function<void()>> g_queue;
static int                               g_q_pending = 0;
static std::atomic<int>                  g_canonical_inflight{0};
// Even pacing: how long the GL thread takes for a picture, start of the render to the end of its
// present (the GPU included), smoothed; pictures are drawn every N ticks with N from that, so they
// come at a steady rhythm rather than 2, 3, 2, 3 ticks apart.
static std::atomic<uint64_t>             g_frame_start_us{0};
static std::atomic<uint32_t>             g_frame_ema_us{16000};
static std::atomic<uint32_t>             g_frame_render_us{0};
static int                               g_ticks_since_render = 0;
static int                               g_cadence = 1;
static bool                              g_tick_shown = true; // decided when the tick's recording begins
// A tick whose picture is not drawn has its recording thrown away: its draws are not recorded at all.
static bool                              g_drop_recording = false;
// How long a game tick's recording takes (logic and drawing calls), smoothed: a tick may be shown
// while the GL thread is still on the last picture if that will be done by the time this one is.
static uint64_t                          g_rec_begin_us = 0;
static double                            g_rec_ema_us = 10000.0;
static unsigned long long                g_late_skips = 0;
static double                            g_late_ema = 16667.0; // microseconds between game ticks, smoothed
static int                               g_shadow_budget = 4, g_shadow_hold = 0;
static bool g_skipped_last = false; // the last tick's picture was left out
// Dynamic resolution: images of the frame are drawn into the top-left part of their pixels, this
// fraction of each side, and the screen shows that part stretched. Lowered while the GPU finishes
// pictures well after the GL thread has issued them, raised again when it keeps up. Each thread
// holds the scale of the picture it works on: the game thread the one it records, the GL thread
// the one it draws (set from the list), so a change lands on a whole picture.
static std::atomic<float>                g_dyn_wanted{1.0f};
static thread_local float                t_dyn = 1.0f;
static double                            g_tail_ema_us = 0.0;
static int                               g_dyn_hold = 0;
static constexpr float                   kDynMin = 0.70f;
// Steered by the GPU's time for a picture (the fence), not the tail the GL thread sees, which swung
// from under 1 ms to 15 ms at the same scale.
static constexpr bool                    kDynEnabled = true;
// Even pacing: each picture stays on screen for the cadence's number of vertical blanks (vitaGL's
// swap interval), so pictures every 2 ticks come out every 33 ms instead of whenever they finish.
static int                               g_cadence_low = 0;
static int                               g_swap_interval = 1;
// What decides between 60 and 30 pictures a second. Not the smoothed picture time: that includes
// waiting at the swap, which says nothing of what the hardware could do.
//  - down from 60 when more than 8 of the last 60 ticks could not be shown (the game's tick ran
//    late, or the GL thread or the GPU was still on the last picture);
//  - back up when, at 30, a shown tick's logic, the GL thread's work on a picture and the GPU's
//    time on it would each fit a 60th of a second with room to spare, for long enough (twice as
//    long after each try that failed quickly).
static std::atomic<uint32_t>             g_work_ema_us{10000}; // GL thread: a picture's start to its swap
static std::atomic<uint32_t>             g_gpu_ema_us{10000};  // the swap call until the GPU has finished the picture
static std::atomic<uint64_t>             g_fence_time{0};      // the swap whose picture the GPU is still on
static std::atomic<uint32_t>             g_fence_value{0};
static double                            g_shown_ema_us = 10000.0; // game thread: a shown tick's logic and recording
static uint64_t                          g_miss_hist = 0;
static int                               g_ticks_at_cadence = 0, g_promote_wait = 120, g_promote_ok = 0;
static unsigned long long                g_promotions = 0, g_demotions = 0;
// 60 pictures a second where the hardware manages it, or always 30: L + R + Down switches, kept in fps.txt.
static std::atomic<bool>                 g_allow_60{true};
static const char *const kFpsFile = "ux0:data/chronicle/framerate.txt";
static void LoadFpsSetting() {
    if (std::FILE *file = std::fopen(kFpsFile, "r")) {
        char text[8] = {};
        std::fgets(text, sizeof text, file);
        std::fclose(file);
        g_allow_60 = text[0] != '3';
    }
    std::fprintf(stderr, "gfx: frame rate %s (L + R + Down switches)\n", g_allow_60 ? "60 where possible" : "30");
}
static void SaveFpsSetting() {
    if (std::FILE *file = std::fopen(kFpsFile, "w")) {
        std::fputs(g_allow_60 ? "60\n" : "30\n", file);
        std::fclose(file);
    }
}
// Even pictures: each tick's picture is shown a fixed number of vertical blanks after the tick began
// (g_flip_latency), not whenever it happens to be done. vitaGL's display queue calls FlipHold before
// it shows a picture; it waits there for the blank before the picture's. The latency follows how
// early the GPU finishes: up when pictures miss their blank, down when all have a blank to spare.
static std::atomic<int>                  g_flip_latency{2};
// One picture in 64 waits for the GPU as soon as its drawing is issued (glFinish): how long the GPU
// still needs for a picture, whatever the display queue is doing.
static std::atomic<uint32_t>             g_gpu_wait_ema_us{0};
static std::atomic<int>                  g_cadence_now{1};
static std::atomic<bool>                 g_flip_struggling{false}; // pictures miss their blank at the longest latency
static std::atomic<int>                  g_flip_ring[8];
static std::atomic<unsigned>             g_flip_w{0}, g_flip_r{0};
static std::atomic<int>                  g_fence_target{0};
static std::atomic<unsigned>             g_flips_late{0}, g_flips_held{0};
static int                               g_tick_vcount = 0;   // game thread: the blank this tick began on
static int                               g_gl_flip_target = 0; // GL thread: the blank the picture in hand is for
extern "C" {
extern SceGxmNotification query_fence; // vitaGL: signalled as the GPU finishes each scene
}
static void GpuSample(uint64_t us) {
    const double ema = g_gpu_ema_us.load();
    g_gpu_ema_us.store(static_cast<uint32_t>(ema + (static_cast<double>(std::min<uint64_t>(us, 100000)) - ema) * 0.1));
}
// Before a swap: the blank its picture is for (0: as soon as it is done), read back by FlipHold.
static void PushFlipTarget(int target) {
    const unsigned w = g_flip_w.load();
    g_flip_ring[w & 7].store(target);
    g_flip_w.store(w + 1);
}
// vitaGL's display queue thread, as a finished picture is about to be shown at the next blank.
static void FlipHold(void *) {
    const unsigned r = g_flip_r.load();
    if (r == g_flip_w.load()) return;
    const int target = g_flip_ring[r & 7].load();
    g_flip_r.store(r + 1);
    if (target == 0) return;
    int ahead = target - 1 - sceDisplayGetVcount();
    if (ahead > 0 && ahead <= 4) {
        g_flips_held++;
        for (int waits = 0; waits < 4 && sceDisplayGetVcount() < target - 1; waits++) sceDisplayWaitVblankStart();
    }
}
// After a swap: the GPU has this picture's last scene to finish; FencePoll times it.
static void NoteSwap(uint64_t swap_start, int target) {
    const uint64_t now = sceKernelGetProcessTimeWide();
    const uint64_t old = g_fence_time.exchange(0);
    if (old != 0) GpuSample(now - old); // still on the picture before: at least this long
    g_fence_value.store(query_fence.value);
    g_fence_target.store(target);
    g_fence_time.store(swap_start);
}
// How long before its blank each picture was done, and the latency from that.
static void NoteFlipMargin(int64_t margin_us) {
    static uint32_t late_hist = 0;
    static int      window = 0;
    static int64_t  least = INT64_MAX;
    const bool late = margin_us < 1500;
    if (late) g_flips_late++;
    late_hist = (late_hist << 1) | (late ? 1u : 0u);
    least = std::min(least, margin_us);
    window++;
    if (__builtin_popcount(late_hist & 0x3FFFFFFFu) >= 3) {
        const bool sixty = g_cadence_now.load() == 1;
        if (g_flip_latency.load() < (sixty ? 3 : 5)) g_flip_latency++;
        else if (sixty) g_flip_struggling = true;
        late_hist = 0;
        window = 0;
        least = INT64_MAX;
    } else if (window >= 120) {
        if (least > 16683 + 4000 && g_flip_latency.load() > 2) g_flip_latency--;
        window = 0;
        least = INT64_MAX;
    }
}
static void *FencePoll(void *) {
    int      last_vcount = 0;
    uint64_t last_blank_us = 0;
    for (;;) {
        sceKernelDelayThread(1000);
        const uint64_t now = sceKernelGetProcessTimeWide();
        const int      vcount = sceDisplayGetVcount();
        if (vcount != last_vcount) {
            last_vcount = vcount;
            last_blank_us = now;
        }
        uint64_t time = g_fence_time.load();
        if (time == 0 || query_fence.address == nullptr) continue;
        if (static_cast<int32_t>(*query_fence.address - g_fence_value.load()) >= 0 &&
            g_fence_time.compare_exchange_strong(time, 0)) {
            GpuSample(now - time);
            const int target = g_fence_target.load();
            if (target != 0 && target - vcount < 16 && vcount - target < 16) {
                NoteFlipMargin(static_cast<int64_t>(target - vcount) * 16683 - static_cast<int64_t>(now - last_blank_us));
            }
        }
    }
    return nullptr;
}
static void NoteFramePresented() {
    const uint64_t start = g_frame_start_us.exchange(0);
    if (start == 0) return;
    const double took = static_cast<double>(sceKernelGetProcessTimeWide() - start);
    if (took > 70000) {
        if (Diag()) std::fprintf(stderr, "hitch: a picture took %.1f ms on the GL thread (render %.1f ms, the rest present and GPU)\n",
                     took / 1000.0, g_frame_render_us.load() / 1000.0);
    }
    const double ema = g_frame_ema_us.load();
    g_frame_ema_us.store(static_cast<uint32_t>(ema + (took - ema) * 0.05));
    // The GPU's tail: the time from the end of issuing to the picture's present.
    const double tail = std::max(0.0, took - static_cast<double>(g_frame_render_us.load()));
    g_tail_ema_us += (tail - g_tail_ema_us) * 0.1;
    // A stall (a load, textures arriving) says nothing about the scene: the resolution waits it out.
    if (took > 70000) g_dyn_hold = std::max(g_dyn_hold, 45);
    // Dynamic resolution, by the GPU's measured time for a picture: fewer pixels while it cannot
    // finish one in its slot (two blanks at 30, one at 60), back up when it has room. Performance
    // mode only.
    if (!kDynEnabled || !g_perf_mode) {
        if (g_dyn_wanted.load() < 0.999f) g_dyn_wanted.store(1.0f);
    } else if (g_dyn_hold > 0) {
        g_dyn_hold--;
    } else {
        float        dyn = g_dyn_wanted.load();
        const double gpu = g_gpu_ema_us.load();
        const bool   sixty = g_cadence_now.load() == 1;
        const double high = sixty ? 13000.0 : 29000.0, low = sixty ? 10500.0 : 22000.0;
        // 60 is only worth a little softness: it gives up no more than a fifth of the resolution.
        const float floor = sixty ? 0.80f : kDynMin;
        if (gpu > high && dyn > floor + 0.001f) {
            dyn = std::max(floor, dyn - 0.05f);
            g_dyn_wanted.store(dyn);
            g_dyn_hold = sixty ? 40 : 20; // counted in pictures: the same time at either rate
        } else if (gpu < low && dyn < 0.999f) {
            // With lots of room (a heavy view left for an interior) it comes back quickly.
            const bool roomy = !sixty && gpu < 14000.0;
            dyn = std::min(1.0f, dyn + (roomy ? 0.15f : 0.05f));
            g_dyn_wanted.store(dyn);
            g_dyn_hold = sixty ? 120 : roomy ? 30 : 60;
        }
    }
}
static bool                              g_worker_on = false;
static unsigned long long                g_busy_skips = 0;

static void *GlWorkerMain(void *) {
    sceKernelChangeThreadCpuAffinityMask(0, SCE_KERNEL_CPU_MASK_USER_1); // 0: this thread
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock lock(g_q_mutex);
            g_q_cv.wait(lock, [] { return !g_queue.empty(); });
            job = std::move(g_queue.front());
            g_queue.pop_front();
        }
        job();
        {
            std::lock_guard lock(g_q_mutex);
            g_q_pending--;
        }
        g_q_done.notify_all();
    }
    return nullptr;
}
static void GlStartWorker() {
    // A pthread, not a bare kernel thread: std::mutex and condition_variable need pthread's thread data.
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 2 * 1024 * 1024);
    pthread_t thread;
    int r = pthread_create(&thread, &attr, GlWorkerMain, nullptr);
    pthread_attr_destroy(&attr);
    if (r != 0) {
        std::fprintf(stderr, "gfx: no GL thread (%d): rendering on the game thread\n", r);
        return;
    }
    sceKernelChangeThreadCpuAffinityMask(0, SCE_KERNEL_CPU_MASK_USER_0);
    std::fprintf(stderr, "gfx: GL thread started\n");
    pthread_t poll;
    if (pthread_create(&poll, nullptr, FencePoll, nullptr) != 0) std::fprintf(stderr, "gfx: no GPU timing thread\n");
}
static void GlEnqueue(std::function<void()> job) {
    if (!g_worker_on) {
        GlLock lock(g_gl_mutex);
        job();
        return;
    }
    {
        std::lock_guard lock(g_q_mutex);
        g_queue.push_back(std::move(job));
        g_q_pending++;
    }
    g_q_cv.notify_one();
}
static bool GlBusy() {
    std::lock_guard lock(g_q_mutex);
    return g_q_pending > 0;
}
// Hitch hunting: what a slow tick spent its time on.
static unsigned long long g_tick_drain_us = 0, g_tick_upload_bytes = 0, g_tick_creates = 0;
static void GlDrain() {
    if (!g_worker_on) return;
    const uint64_t t0 = sceKernelGetProcessTimeWide();
    std::unique_lock lock(g_q_mutex);
    g_q_done.wait(lock, [] { return g_q_pending == 0; });
    g_tick_drain_us += sceKernelGetProcessTimeWide() - t0;
}
// The game thread's render target (SetRenderTarget); S().target is the one being drawn into.
static gfx::TextureHandle g_api_target = gfx::kMainTarget;
// The game thread's own view of what exists, so its frequent questions don't wait on the GL thread.
static std::unordered_map<gfx::TextureHandle, gfx::TextureInfo> g_game_info;
static std::unordered_map<uint64_t, bool>                       g_game_meshes;
// GPU experiments, one per profiling window in turn: 0 normal, 1 no side targets (blits, snapshots,
// draws into other images), 2 no 2D draws on the main image, 3 no 3D meshes, 4 main depth not kept.
static int g_exp_mode = 0;
static const char *const kExpNames[4] = {"normal", "side work first", "no copies of the main image", "side work first + no copies"};
static unsigned long long g_hoisted = 0;
static unsigned long long g_logic_us[12] = {};
static const char *const kLogicNames[12] = {"loop", "move", "edit mode|dungeon draw", "camera|player draw", "area clip|snd driver", "main draw|dungeon map", "mouse|monsters", "after draw|dungeon sound", "recording", "snd se seq", "dungeon shadows", "character shadows"};
// The same for the ticks whose picture is drawn only, and why the others were not shown.
static unsigned long long g_logic_shown_us[12] = {};
static unsigned long long g_shown_n = 0, g_unshown_n = 0, g_shown_us = 0, g_unshown_us = 0, g_shown_over = 0, g_shown_max = 0;
static unsigned long long g_why_cadence = 0, g_why_gl = 0;
extern "C" void VitaLogicProf(int slot, unsigned long long us) {
    if (slot < 0 || slot >= 12) return;
    g_logic_us[slot] += us;
    if (g_tick_shown) g_logic_shown_us[slot] += us;
}
// Timing reports, hitch notes and frame counts go to the log only when asked for: args.txt with
// "--env DC_VITA_DIAG=1" (read once the arguments are in).
static bool Diag() {
    static const bool on = std::getenv("DC_VITA_DIAG") != nullptr;
    return on;
}
static inline void UseFfp() { if (g_cur_program != 0) { glUseProgram(0); g_cur_program = 0; } }
static inline uint64_t ProfNow() { return sceKernelGetProcessTimeWide(); }
static unsigned long long g_kind_us[6] = {}, g_kind_n[6] = {}, g_upload_bytes = 0, g_upload_n = 0, g_new_vbo_n = 0;
extern "C" void VitaProfAdd(int slot, unsigned long long us) {
    if (slot >= 0 && slot < 8) g_prof_slots[slot] += us;
}

// vitaGL built with LOG_ERRORS sends its messages here (see vita.cmake DC_VITA_VITAGL).
extern "C" void chronicle_vgl_log(const char *format, ...) {
    if (std::strstr(format, "Circular pool overrun") != nullptr) return; // routine, and each line was a flush
    static int lines = 0;
    if (lines++ > 3000) return;
    std::fputs("vitagl: ", stderr);
    va_list args;
    va_start(args, format);
    std::vfprintf(stderr, format, args);
    va_end(args);
    std::fflush(stderr); // vitaGL's errors usually come just before a crash
}

namespace gfx {

namespace {

constexpr uint32_t kScreenWidth = 960;
constexpr uint32_t kScreenHeight = 544;

struct VglTexture {
    TextureInfo           info{};
    GLuint                gl = 0;
    bool                  indexed = false;
    std::vector<uint8_t>  indices;      // Index8 texels, kept to convert with the bound palette
    TextureHandle         converted_palette = kNullTexture;
    uint32_t              converted_generation = 0;
    bool                  dirty = true;
    bool                  is_palette = false;
    std::array<uint32_t, 256> palette{}; // when is_palette
    uint32_t              palette_generation = 1;
    bool                  is_target = false;
    GLuint                fbo = 0;      // render targets: the framebuffer drawing into gl
    GLuint                depth = 0;    // and its depth-stencil renderbuffer
    GLuint                attached_depth = 0; // the depth attached now: its own, or the main image's
    bool                  keeps_depth = false; // depth stored across scenes (only targets drawn with depth)
    bool                  loads_depth = false; // and loaded again: from the first scene after it was stored
    bool                  wide = false; // an image of the frame: the logical frame centred in a wider picture
    // The dynamic scale its picture was last drawn at. It is read back at that scale: a picture kept
    // over many frames (a menu's copy of the frame) stays whole when the scale has moved on since.
    float                 content_dyn = 1.0f;
};

struct VglState {
    RendererConfig                                    config;
    bool                                              initialised = false;
    bool                                              ready = false; // vitaGL up and running
    bool                                              in_frame = false;
    bool                                              recording = false;
    TextureHandle                                     target = kMainTarget;
    TextureHandle                                     canonical[2] = {kNullTexture, kNullTexture}; // main image, ping-pong
    int                                               current = 0;            // canonical[current] is kMainTarget
    TextureHandle                                     display = kNullTexture; // display renders: tick image + overlays
    TextureHandle                                     main_override = kNullTexture; // what kMainTarget means right now
    GLuint                                            bound_fbo = ~0u;        // what is bound now (~0: unknown)
    GLuint                                            main_depth = 0;         // the main images' shared depth
    uint32_t                                          main_w = 0, main_h = 0;
    float                                             target_sx = 1.0f, target_sy = 1.0f; // logical to target pixels
    float                                             target_ox = 0.0f;  // pixel column of logical x 0
    bool                                              target_extends = false; // wide picture: what reaches the frame's sides goes on
    float                                             target_left = 0.0f, target_right = 0.0f; // its logical extent then
    TextureHandle                                     next_texture = 3;
    MeshHandle                                        next_mesh = 1;
    std::unordered_map<TextureHandle, VglTexture>     textures;
    std::map<std::string, TextureHandle, std::less<>> named;
    FrameLayout                                       layout;
    UiAnchor                                          anchor;
    float                                             render_scale = 1.0f;
    InterpKey                                         interp_key = 0;
    bool                                              no_interpolation = false;
    Interp2D                                          interp_2d;
    std::vector<float>                                positions;
    std::vector<float>                                uvs;
    std::vector<uint8_t>                              colors;
    std::vector<uint32_t>                             rgba_scratch;
    uint64_t                                          frames = 0;
    uint64_t                                          draws_this_frame = 0;
    uint64_t                                          skipped_target = 0;
    uint64_t                                          skipped_texture = 0;
    uint64_t                                          skipped_other = 0;
    uint64_t                                          mesh_draws = 0, prog0_draws = 0, skinned_skipped = 0;
    // Profiling, per 300 presents: microseconds and counts.
    uint64_t prof_canonical_us = 0, prof_present_us = 0, prof_mesh_cpu_us = 0, prof_convert_us = 0;
    uint64_t prof_conversions = 0, prof_convert_texels = 0, prof_mesh_vertices = 0, prof_fbo_binds = 0;
    uint64_t prof_window_start = 0;
    uint64_t prof_record_us = 0, prof_commands = 0, prof_record_start = 0, prof_ticks = 0;
    // A mesh draw's range, expanded once; its colours are kept while the lighting inputs stay the same.
    struct MeshRange {
        std::vector<float>   positions, uvs;
        std::vector<uint8_t> colors;
        uint64_t             color_key = 0;
        std::vector<Vertex3D> expanded; // for the GPU path
        GLuint               vbo = 0;
    };
    struct MeshData {
        std::vector<Vertex3D> vertices;
        std::vector<uint32_t> indices;
        std::unordered_map<uint64_t, MeshRange> ranges; // by first << 32 | count
        GLuint vbo = 0, ibo = 0; // the whole mesh on the GPU, drawn by index ranges
        bool   vertices_dirty = false;
    };
    uint64_t prof_color_hits = 0, prof_color_misses = 0;
    std::unordered_map<MeshHandle, MeshData>          meshes;
};

VglState &S() {
    static VglState state;
    return state;
}

// Logs the first few calls of each kind, to show where the frame flow goes on the Vita.
void TraceFirst(const char *what, int &count, const char *detail = "") {
    if (count < 5) {
        std::fprintf(stderr, "gfx: %s #%d %s\n", what, count + 1, detail);
    }
    count++;
}
int g_trace_begin_recording = 0, g_trace_end_recording = 0, g_trace_render_list = 0, g_trace_present_canonical = 0,
    g_trace_draw2d = 0, g_trace_clear = 0, g_trace_begin_frame = 0, g_trace_end_frame = 0, g_trace_present = 0,
    g_trace_create_texture = 0;

constexpr std::array<float, 16> kIdentity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

// The 4:3 logical frame letterboxed in the screen.
float FrameScale() { return kScreenHeight / S().config.logical_height; }
float FrameOffsetX() { return (kScreenWidth - S().config.logical_width * FrameScale()) / 2.0f; }

// Images of the frame (render targets that share the main depth or are frame targets) hold the
// logical frame centred in a picture as wide as the screen's shape: Wide shows all of it, 4:3 the
// frame. Everything else maps its logical size onto its pixels.
bool WideInfo(const TextureInfo &info) {
    return info.render_target && (info.shares_main_depth || info.frame_target);
}
struct Place {
    float sx, sy, ox; // logical to pixels: x * sx + ox, y * sy
};
// The pixels an image's picture uses across: all of them, or for an image of the frame the dynamic scale's part.
float RegionW(const TextureInfo &info, bool wide) { return wide ? info.pixel_width * t_dyn : static_cast<float>(info.pixel_width); }
Place PlaceOf(const TextureInfo &info, bool wide) {
    if (!wide) {
        return {static_cast<float>(info.pixel_width) / std::max(1u, info.width),
                static_cast<float>(info.pixel_height) / std::max(1u, info.height), 0.0f};
    }
    const float sy = static_cast<float>(info.pixel_height) / std::max(1u, info.height) * t_dyn;
    return {sy, sy, std::floor((RegionW(info, true) - info.width * sy) * 0.5f)};
}
Place PlaceOf(const VglTexture &texture) { return PlaceOf(texture.info, texture.wide); }
// While in scope, places are worked out at the scale the image's picture was drawn with.
struct SourceScale {
    float saved;
    explicit SourceScale(const VglTexture &texture) : saved(t_dyn) {
        if (texture.wide) t_dyn = texture.content_dyn;
    }
    ~SourceScale() { t_dyn = saved; }
};

TextureHandle AddTexture(const TextureInfo &info) {
    TextureHandle handle = S().next_texture++;
    VglTexture    texture;
    texture.info = info;
    texture.wide = WideInfo(info);
    S().textures[handle] = std::move(texture);
    return handle;
}

TextureInfo TargetInfo(uint32_t w, uint32_t h, bool alpha, bool shares_depth, bool frame) {
    float    scale = S().render_scale;
    uint32_t pw = static_cast<uint32_t>(std::lround(w * scale));
    uint32_t ph = static_cast<uint32_t>(std::lround(h * scale));
    if ((shares_depth || frame) && S().main_w != 0) {
        // As wide as the main image, in proportion to its logical width.
        pw = (static_cast<uint32_t>(std::lround(S().main_w * (w / S().config.logical_width))) + 1u) & ~1u;
        if (shares_depth && w == static_cast<uint32_t>(S().config.logical_width) &&
            h == static_cast<uint32_t>(S().config.logical_height)) {
            pw = S().main_w;
            ph = S().main_h;
        }
    }
    return {w, h, pw, ph, TextureFormat::Rgba8, 1, alpha, true, shares_depth, frame};
}

struct VglTexture;
VglTexture *Resolve(TextureHandle handle);
bool BindTarget(VglTexture *texture);

void OpenFrameIfNeeded() {}

// --- GPU profile (L + R + Down: 300 pictures) ---------------------------------------------------------
// At every switch of render target the GPU is made to finish the scene so far (glFinish), and the time
// since the last switch goes to the target that scene drew into: what each pass costs, the GPU's work
// and the GL thread's issuing together. Slows the game while it runs.
int g_gpuprof_left = 0, g_gpuprof_pictures = 0;
struct GpuProfSeg {
    unsigned long long us = 0, n = 0;
};
std::map<std::string, GpuProfSeg> g_gpuprof;
std::string                      g_gpuprof_label;
unsigned long long               g_gpuprof_mark = 0;

std::string TargetLabel(const VglTexture *texture) {
    if (texture == nullptr) return "?";
    for (int i = 0; i < 2; i++) {
        auto found = S().textures.find(S().canonical[i]);
        if (found != S().textures.end() && &found->second == texture) return "main";
    }
    if (auto found = S().textures.find(S().display); found != S().textures.end() && &found->second == texture) return "display";
    for (const auto &[name, handle] : S().named) {
        auto found = S().textures.find(handle);
        if (found != S().textures.end() && &found->second == texture) return name;
    }
    char text[48];
    std::snprintf(text, sizeof text, "target %ux%u", texture->info.width, texture->info.height);
    return text;
}

// Ends the current target's scene, waits for the GPU, and starts timing the next.
void GpuProfMark(const std::string &next) {
    if (g_gpuprof_left <= 0) return;
    glFinish();
    const unsigned long long now = sceKernelGetProcessTimeWide();
    if (!g_gpuprof_label.empty() && g_gpuprof_mark != 0) {
        GpuProfSeg &seg = g_gpuprof[g_gpuprof_label];
        seg.us += now - g_gpuprof_mark;
        seg.n++;
    }
    g_gpuprof_label = next;
    g_gpuprof_mark = now;
}

void GpuProfReport() {
    const double pictures = std::max(1, g_gpuprof_pictures);
    std::vector<std::pair<std::string, GpuProfSeg>> order(g_gpuprof.begin(), g_gpuprof.end());
    std::sort(order.begin(), order.end(), [](const auto &a, const auto &b) { return a.second.us > b.second.us; });
    double total = 0;
    for (const auto &[name, seg] : order) total += seg.us;
    std::fprintf(stderr, "gpuprof: %d pictures, %.1f ms a picture in all (GPU and issuing, serialised):\n", g_gpuprof_pictures,
                 total / 1000.0 / pictures);
    for (const auto &[name, seg] : order) {
        std::fprintf(stderr, "gpuprof:   %7.2f ms  x%4.1f  %s\n", seg.us / 1000.0 / pictures, seg.n / pictures, name.c_str());
    }
    g_gpuprof.clear();
    g_gpuprof_label.clear();
    g_gpuprof_mark = 0;
}

// A new tick image: the last one becomes kPreviousFrame.
void StartTickImage() {
    S().current ^= 1;
    S().main_override = kNullTexture;
    if (!BindTarget(Resolve(kMainTarget))) {
        return;
    }
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
}

// Render targets the game destroyed, kept for reuse: deleting framebuffers in vitaGL while scenes
// still refer to them crashes the GPU driver, and the game recreates the same sizes often.
struct SpareTarget {
    GLsizei w, h;
    bool    shared_depth;
    GLuint  gl, fbo, depth, attached_depth;
};
std::vector<SpareTarget> g_spare_targets;
// Destroyed targets wait for the next present to be deleted, when no scene uses them any more.
std::vector<SpareTarget> g_doomed_targets;

void DeleteDoomedTargets() {
    if (g_doomed_targets.empty()) return;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    for (const SpareTarget &t : g_doomed_targets) {
        glDeleteFramebuffers(1, &t.fbo);
        if (t.depth != 0) glDeleteRenderbuffers(1, &t.depth);
        if (t.gl != 0) glDeleteTextures(1, &t.gl);
    }
    g_doomed_targets.clear();
}

void DrawImageToScreen(VglTexture *image);
bool BindTarget(VglTexture *texture);

// Writes a render target to ux0:data/chronicle/<name>.tga (debugging on hardware).
void DumpTarget(VglTexture *image, const char *name) {
    if (image == nullptr || image->fbo == 0) return;
    BindTarget(image);
    const int w = image->info.pixel_width, h = image->info.pixel_height;
    std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    char path[128];
    std::snprintf(path, sizeof path, "ux0:data/chronicle/%s.tga", name);
    std::FILE *file = std::fopen(path, "wb");
    if (file == nullptr) return;
    uint8_t header[18] = {0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, static_cast<uint8_t>(w), static_cast<uint8_t>(w >> 8),
                          static_cast<uint8_t>(h), static_cast<uint8_t>(h >> 8), 32, 0x28}; // top-left origin
    std::fwrite(header, 1, 18, file);
    for (size_t i = 0; i < rgba.size(); i += 4) {
        uint8_t bgra[4] = {rgba[i + 2], rgba[i + 1], rgba[i], rgba[i + 3]};
        std::fwrite(bgra, 1, 4, file);
    }
    std::fclose(file);
    std::fprintf(stderr, "gfx: wrote %s (%dx%d)\n", path, w, h);
}

// A short message over the picture for a couple of seconds after a setting's shortcut, so the
// change shows on the screen. GL thread only: set where the shortcuts are read, drawn at the present.
struct ToastGlyph {
    char        c;
    const char *rows[7];
};
static const ToastGlyph kToastFont[] = {
    {'A', {"01110", "10001", "10001", "11111", "10001", "10001", "10001"}},
    {'B', {"11110", "10001", "10001", "11110", "10001", "10001", "11110"}},
    {'C', {"01110", "10001", "10000", "10000", "10000", "10001", "01110"}},
    {'D', {"11110", "10001", "10001", "10001", "10001", "10001", "11110"}},
    {'E', {"11111", "10000", "10000", "11110", "10000", "10000", "11111"}},
    {'F', {"11111", "10000", "10000", "11110", "10000", "10000", "10000"}},
    {'G', {"01110", "10001", "10000", "10111", "10001", "10001", "01111"}},
    {'H', {"10001", "10001", "10001", "11111", "10001", "10001", "10001"}},
    {'I', {"01110", "00100", "00100", "00100", "00100", "00100", "01110"}},
    {'J', {"00111", "00010", "00010", "00010", "00010", "10010", "01100"}},
    {'K', {"10001", "10010", "10100", "11000", "10100", "10010", "10001"}},
    {'L', {"10000", "10000", "10000", "10000", "10000", "10000", "11111"}},
    {'M', {"10001", "11011", "10101", "10101", "10001", "10001", "10001"}},
    {'N', {"10001", "11001", "10101", "10011", "10001", "10001", "10001"}},
    {'O', {"01110", "10001", "10001", "10001", "10001", "10001", "01110"}},
    {'P', {"11110", "10001", "10001", "11110", "10000", "10000", "10000"}},
    {'Q', {"01110", "10001", "10001", "10001", "10101", "10010", "01101"}},
    {'R', {"11110", "10001", "10001", "11110", "10100", "10010", "10001"}},
    {'S', {"01111", "10000", "10000", "01110", "00001", "00001", "11110"}},
    {'T', {"11111", "00100", "00100", "00100", "00100", "00100", "00100"}},
    {'U', {"10001", "10001", "10001", "10001", "10001", "10001", "01110"}},
    {'V', {"10001", "10001", "10001", "10001", "10001", "01010", "00100"}},
    {'W', {"10001", "10001", "10001", "10101", "10101", "11011", "10001"}},
    {'X', {"10001", "10001", "01010", "00100", "01010", "10001", "10001"}},
    {'Y', {"10001", "10001", "01010", "00100", "00100", "00100", "00100"}},
    {'Z', {"11111", "00001", "00010", "00100", "01000", "10000", "11111"}},
    {'0', {"01110", "10001", "10011", "10101", "11001", "10001", "01110"}},
    {'1', {"00100", "01100", "00100", "00100", "00100", "00100", "01110"}},
    {'2', {"01110", "10001", "00001", "00010", "00100", "01000", "11111"}},
    {'3', {"11110", "00001", "00001", "01110", "00001", "00001", "11110"}},
    {'4', {"00010", "00110", "01010", "10010", "11111", "00010", "00010"}},
    {'5', {"11111", "10000", "11110", "00001", "00001", "10001", "01110"}},
    {'6', {"00110", "01000", "10000", "11110", "10001", "10001", "01110"}},
    {'7', {"11111", "00001", "00010", "00100", "01000", "01000", "01000"}},
    {'8', {"01110", "10001", "10001", "01110", "10001", "10001", "01110"}},
    {'9', {"01110", "10001", "10001", "01111", "00001", "00010", "01100"}},
    {':', {"00000", "00100", "00100", "00000", "00100", "00100", "00000"}},
    {'%', {"11001", "11010", "00010", "00100", "01000", "01011", "10011"}},
    {'-', {"00000", "00000", "00000", "11111", "00000", "00000", "00000"}},
};
static char     g_toast_text[41] = "";
static uint64_t g_toast_until = 0;
static GLuint   g_toast_gl = 0;
static bool     g_toast_dirty = false;
static void ShowToast(const char *text) {
    std::snprintf(g_toast_text, sizeof g_toast_text, "%s", text);
    g_toast_until = sceKernelGetProcessTimeWide() + 2500000;
    g_toast_dirty = true;
}
static void DrawToast() {
    if (g_toast_until == 0) return;
    if (sceKernelGetProcessTimeWide() > g_toast_until) {
        g_toast_until = 0;
        return;
    }
    constexpr int kW = 256, kH = 16, kPad = 4;
    const int     length = static_cast<int>(std::strlen(g_toast_text));
    if (length == 0) return;
    const int box_w = kPad * 2 + length * 6 - 1, box_h = kPad * 2 + 7;
    if (g_toast_gl == 0) {
        glGenTextures(1, &g_toast_gl);
        g_toast_dirty = true;
    }
    glBindTexture(GL_TEXTURE_2D, g_toast_gl);
    if (g_toast_dirty) {
        static uint32_t pixels[kW * kH];
        for (uint32_t &pixel : pixels) pixel = 0xB0000000u; // black, mostly opaque (bytes R G B A)
        for (int i = 0; i < length; i++) {
            const ToastGlyph *glyph = nullptr;
            for (const ToastGlyph &known : kToastFont) {
                if (known.c == g_toast_text[i]) glyph = &known;
            }
            if (glyph == nullptr) continue; // a space, or a character the font lacks
            for (int row = 0; row < 7; row++) {
                for (int column = 0; column < 5; column++) {
                    if (glyph->rows[row][column] == '1') pixels[(kPad + row) * kW + kPad + i * 6 + column] = 0xFFFFFFFFu;
                }
            }
        }
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kW, kH, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        g_toast_dirty = false;
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    const float scale = 3.0f;
    const float w = box_w * scale, h = box_h * scale;
    const float x0 = (kScreenWidth - w) / 2.0f, y0 = kScreenHeight - h - 28.0f, x1 = x0 + w, y1 = y0 + h;
    const float u1 = static_cast<float>(box_w) / kW, v1 = static_cast<float>(box_h) / kH;
    const float positions[] = {x0, y0, 0, x1, y0, 0, x1, y1, 0, x0, y0, 0, x1, y1, 0, x0, y1, 0};
    const float uvs[] = {0, 0, u1, 0, u1, v1, 0, 0, u1, v1, 0, v1};
    static const uint8_t white[24] = {255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
                                      255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255};
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glDepthMask(GL_FALSE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_TEXTURE_2D);
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_COLOR_ARRAY);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glVertexPointer(3, GL_FLOAT, 0, positions);
    glColorPointer(4, GL_UNSIGNED_BYTE, 0, white);
    glTexCoordPointer(2, GL_FLOAT, 0, uvs);
    UseFfp();
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glDisable(GL_BLEND);
}

// Shows an image (a tick's or a display render's) on the screen.
void PresentImage(VglTexture *image) {
    TraceFirst("Present", g_trace_present);
    if (!S().ready) {
        return;
    }
    const uint64_t present_start = sceKernelGetProcessTimeWide();
    {
        // A long gap between presents is a hitch (loading); say how long, to match against the log.
        static uint64_t last_present = 0;
        if (last_present != 0 && present_start - last_present > 500000) {
            if (Diag()) std::fprintf(stderr, "gfx: %.1f s since the last frame\n", (present_start - last_present) / 1e6);
        }
        last_present = present_start;
    }
    DrawImageToScreen(image);
    DrawToast();
    const uint64_t swap_start = sceKernelGetProcessTimeWide();
    if (const uint64_t start = g_frame_start_us.load(); start != 0 && swap_start > start) {
        const double ema = g_work_ema_us.load();
        g_work_ema_us.store(static_cast<uint32_t>(ema + (static_cast<double>(std::min<uint64_t>(swap_start - start, 100000)) - ema) * 0.1));
    }
    const int flip_target = g_gl_flip_target;
    g_gl_flip_target = 0;
    PushFlipTarget(flip_target);
    vglSwapBuffers(GL_FALSE);
    NoteSwap(swap_start, flip_target);
    if (g_gpuprof_left > 0) GpuProfMark("");
    DeleteDoomedTargets();
    S().bound_fbo = ~0u;
    if (S().frames % 60 == 0) { // vitaGL's allocator is not safe to query from another thread
        dc::platform::g_vgl_free[0] = static_cast<unsigned>(vglMemFree(VGL_MEM_VRAM));
        dc::platform::g_vgl_free[1] = static_cast<unsigned>(vglMemFree(VGL_MEM_RAM));
        dc::platform::g_vgl_free[2] = static_cast<unsigned>(vglMemFree(VGL_MEM_PHYCONT));
    }
    const uint64_t now = sceKernelGetProcessTimeWide();
    S().prof_present_us += now - present_start;
    if (S().frames % 300 == 0 && S().frames > 0) {
        const double secs = (now - S().prof_window_start) / 1e6;
        if (Diag()) std::fprintf(stderr, "prof: 300 presents in %.1f s (%.1f fps); per present: canonical %.1f ms, present+swap %.1f ms, "
                     "tick wall %.1f ms (waiting %.1f ms), game tick (logic + recording) %.1f ms over %.0f ticks (%llu skipped), %.0f commands a tick, mesh cpu %.1f ms (colour cache %.0f hits / %.0f misses), palette conversions %.1f (%.0f KB, %.1f ms), mesh vertices %.0f, fbo binds %.1f\n",
                     secs, 300 / secs, S().prof_canonical_us / 300e3, S().prof_present_us / 300e3,
                     S().prof_ticks ? g_tick_wall_us / 1000.0 / S().prof_ticks : 0.0,
                     S().prof_ticks ? g_vita_wait_us / 1000.0 / S().prof_ticks : 0.0,
                     S().prof_ticks ? S().prof_record_us / 1000.0 / S().prof_ticks : 0.0, static_cast<double>(S().prof_ticks), static_cast<unsigned long long>(g_skipped_ticks_window),
                     S().prof_ticks ? static_cast<double>(S().prof_commands) / S().prof_ticks : 0.0,
                     S().prof_mesh_cpu_us / 300e3, S().prof_color_hits / 300.0, S().prof_color_misses / 300.0, S().prof_conversions / 300.0, S().prof_convert_texels * 4 / 300.0 / 1024,
                     S().prof_convert_us / 300e3, S().prof_mesh_vertices / 300.0, S().prof_fbo_binds / 300.0);
        S().prof_canonical_us = S().prof_present_us = S().prof_mesh_cpu_us = S().prof_convert_us = 0;
        S().prof_conversions = S().prof_convert_texels = S().prof_mesh_vertices = S().prof_fbo_binds = 0;
        S().prof_color_hits = S().prof_color_misses = 0;
        if (S().prof_ticks) {
            const double t = static_cast<double>(S().prof_ticks) * 1000.0;
            if (Diag()) std::fprintf(stderr, "prof:   per tick: endframe-to-recording-end %.2f ms, render tick %.2f ms, picks+pacing %.2f ms, "
                         "present tick end %.2f ms, between frames %.2f ms\n",
                         g_prof_slots[0] / t, g_prof_slots[1] / t, g_prof_slots[2] / t, g_prof_slots[3] / t, g_prof_slots[4] / t);
        }
        if (Diag()) std::fprintf(stderr, "prof:   per present by kind (ms / count): draw2d %.2f/%.0f clear %.2f/%.0f blit %.2f/%.0f snapshot %.2f/%.0f mesh %.2f/%.0f meshupdate %.2f/%.0f; vbo uploads %.0f (%.0f KB), new vbos %.1f\n",
                     g_kind_us[0] / 300e3, g_kind_n[0] / 300.0, g_kind_us[1] / 300e3, g_kind_n[1] / 300.0, g_kind_us[2] / 300e3, g_kind_n[2] / 300.0,
                     g_kind_us[3] / 300e3, g_kind_n[3] / 300.0, g_kind_us[4] / 300e3, g_kind_n[4] / 300.0, g_kind_us[5] / 300e3, g_kind_n[5] / 300.0,
                     g_upload_n / 300.0, g_upload_bytes / 300.0 / 1024, g_new_vbo_n / 300.0);
        if (Diag()) std::fprintf(stderr, "prof:   mesh parts per present: texture %.2f, state %.2f, uniforms %.2f, draw call %.2f, tail %.2f ms; draw2d prep %.2f, draw2d call %.2f ms, %.0f verts\n",
                     g_sub_us[0] / 300e3, g_sub_us[1] / 300e3, g_sub_us[2] / 300e3, g_sub_us[3] / 300e3, g_sub_us[4] / 300e3,
                     g_sub_us[5] / 300e3, g_sub_us[6] / 300e3, g_d2_verts / 300.0);
        if (S().prof_ticks) {
            char line[768]; int len = std::snprintf(line, sizeof line, "prof:   logic per tick (ms):");
            for (int i = 0; i < 12; i++) len += std::snprintf(line + len, sizeof line - len, " %s %.2f%s", kLogicNames[i], g_logic_us[i] / 1000.0 / S().prof_ticks, i < 11 ? "," : "");
            if (Diag()) std::fprintf(stderr, "%s\n", line);
        }
        if (g_shown_n + g_unshown_n) {
            char line[900];
            int  len = std::snprintf(line, sizeof line,
                                     "prof:   ticks shown %llu (%.2f ms each, longest %.1f, %.0f%% over 16.7 ms), not shown %llu (%.2f ms each; by pacing %llu, GL thread busy %llu, catching up %llu); shown ticks (ms):",
                                     g_shown_n, g_shown_n ? g_shown_us / 1000.0 / g_shown_n : 0.0, g_shown_max / 1000.0,
                                     g_shown_n ? 100.0 * g_shown_over / g_shown_n : 0.0, g_unshown_n,
                                     g_unshown_n ? g_unshown_us / 1000.0 / g_unshown_n : 0.0, g_why_cadence, g_why_gl, g_late_skips);
            for (int i = 0; i < 12 && g_shown_n; i++) {
                if (g_logic_shown_us[i] == 0) continue;
                len += std::snprintf(line + len, sizeof line - len, " %s %.2f,", kLogicNames[i], g_logic_shown_us[i] / 1000.0 / g_shown_n);
            }
            if (Diag()) std::fprintf(stderr, "%s\n", line);
        }
        if (Diag()) std::fprintf(stderr, "prof:   pacing: picture every %d ticks%s; shown tick %.1f ms, GL work %.1f ms, GPU %.1f ms (60 needs under 14.0 / 14.0 / 15.0); to 60 %llu times, to 30 %llu, wait %d ticks; shown %d blanks after the tick, %u pictures missed their blank, %u held for it; GPU by waiting %.1f ms\n",
                     g_cadence, g_allow_60 ? "" : " (30 chosen)", g_shown_ema_us / 1000.0, g_work_ema_us.load() / 1000.0,
                     g_gpu_ema_us.load() / 1000.0, g_promotions, g_demotions, g_promote_wait, g_flip_latency.load(),
                     g_flips_late.exchange(0), g_flips_held.exchange(0), g_gpu_wait_ema_us.load() / 1000.0);
        g_promotions = g_demotions = 0;
        for (auto &v : g_logic_shown_us) v = 0;
        g_shown_n = g_unshown_n = g_shown_us = g_unshown_us = g_shown_over = g_shown_max = g_why_cadence = g_why_gl = 0;
        for (auto &v : g_logic_us) v = 0;
        for (auto &v : g_sub_us) v = 0;
        g_d2_verts = 0;
        for (int i = 0; i < 6; ++i) g_kind_us[i] = g_kind_n[i] = 0;
        g_upload_bytes = g_upload_n = g_new_vbo_n = 0;
        S().prof_record_us = S().prof_commands = S().prof_ticks = 0;
        g_skipped_ticks_window = 0;
        for (auto &slot : g_prof_slots) slot = 0;
        g_tick_wall_us = 0;
        g_vita_wait_us = 0;
        if (Diag()) std::fprintf(stderr, "prof:   %.1f side commands moved before the main image a present; picture every %d ticks (picture takes %.1f ms, %.1f ticks left out to catch up; resolution %.0f%%, GPU tail %.1f ms; performance mode %d; monster shadows %d, tick %.1f ms); mesh draws %.0f with discards, %.0f without; 2D draws joined %.0f, batches %.0f\n", g_hoisted / 300.0, g_cadence, g_frame_ema_us.load() / 1000.0, g_late_skips / 300.0, g_dyn_wanted.load() * 100.0, g_tail_ema_us / 1000.0, g_perf_mode ? 1 : 0, g_shadow_budget, g_late_ema / 1000.0, g_draws_discard / 300.0, g_draws_plain / 300.0, g_batched_draws / 300.0, g_batch_flushes / 300.0);
        g_batched_draws = g_batch_flushes = 0;
        g_draws_discard = g_draws_plain = 0;
        g_hoisted = 0;
        g_late_skips = 0;
        if (Diag()) std::fprintf(stderr, "prof:   mesh draw calls a present by time: <20us %.1f (%.2f ms, %.0f tris), 20-50us %.1f (%.2f ms, %.0f tris), 50-200us %.1f (%.2f ms, %.0f tris), >200us %.1f (%.2f ms, %.0f tris)\n",
                     g_drawcall_n[0] / 300.0, g_drawcall_us[0] / 300e3, g_drawcall_tris[0] / 300.0,
                     g_drawcall_n[1] / 300.0, g_drawcall_us[1] / 300e3, g_drawcall_tris[1] / 300.0,
                     g_drawcall_n[2] / 300.0, g_drawcall_us[2] / 300e3, g_drawcall_tris[2] / 300.0,
                     g_drawcall_n[3] / 300.0, g_drawcall_us[3] / 300e3, g_drawcall_tris[3] / 300.0);
        for (int i = 0; i < 4; i++) g_drawcall_n[i] = g_drawcall_us[i] = g_drawcall_tris[i] = 0;
        {
            std::string names;
            for (const auto &[name, n] : g_snap_names) {
                char part[96];
                std::snprintf(part, sizeof part, " %s %.1f", name.c_str(), n / 300.0);
                names += part;
            }
            if (Diag()) std::fprintf(stderr, "prof:   snapshots a present: %.1f copied, %.1f reused (copied into:%s; again because of 2D over what is read %.1f, 3D or clears %.1f); main depth let go early %.1f\n",
                         g_snap_copied / 300.0, g_snap_reused / 300.0, names.c_str(), g_snap_why_overlap / 300.0,
                         g_snap_why_other / 300.0, g_depth_dropped / 300.0);
            g_snap_copied = g_snap_reused = g_depth_dropped = 0;
            g_snap_why_overlap = g_snap_why_other = 0;
            g_snap_names.clear();
        }

        if (g_exp_mode == 4) {
            for (TextureHandle h : S().canonical) {
                VglTexture *t = Resolve(h);
                if (t != nullptr && t->fbo != 0) {
                    vglSetFramebufferStoreLoadMode(t->fbo, GL_FALSE, GL_FALSE);
                    t->keeps_depth = t->loads_depth = false;
                }
            }
        }
        S().prof_window_start = now;
    }
    if (++S().frames % 300 == 1) {
        std::fprintf(stderr, "gfx: frame %llu, %llu draws since last, %lu textures; skipped: %llu to targets, %llu with "
                     "undrawable textures, %llu other\n",
                     static_cast<unsigned long long>(S().frames), static_cast<unsigned long long>(S().draws_this_frame),
                     static_cast<unsigned long>(S().textures.size()), static_cast<unsigned long long>(S().skipped_target),
                     static_cast<unsigned long long>(S().skipped_texture), static_cast<unsigned long long>(S().skipped_other));
        {
            size_t texture_bytes = 0, target_bytes = 0, targets = 0, meshes_bytes = 0;
            for (const auto &[handle, t] : S().textures) {
                const size_t bytes = static_cast<size_t>(t.info.pixel_width) * t.info.pixel_height * 4;
                if (t.fbo != 0) { target_bytes += bytes * (t.depth != 0 ? 2 : 1); targets++; }
                else if (t.gl != 0) texture_bytes += bytes;
            }
            size_t spare_bytes = 0;
            for (const SpareTarget &spare : g_spare_targets)
                spare_bytes += static_cast<size_t>(spare.w) * spare.h * 4 * (spare.depth != 0 ? 2 : 1);
            for (const auto &[handle, mesh] : S().meshes)
                for (const auto &[key, range] : mesh.ranges) meshes_bytes += static_cast<size_t>(range.color_key) * sizeof(Vertex3D);
            if (Diag()) std::fprintf(stderr, "gfx:   gpu: textures %.1f MB, %u targets %.1f MB, %u spares %.1f MB, mesh buffers ~%.1f MB, "
                         "vram free %.1f MB\n", texture_bytes / 1048576.0, static_cast<unsigned>(targets), target_bytes / 1048576.0,
                         static_cast<unsigned>(g_spare_targets.size()), spare_bytes / 1048576.0, meshes_bytes / 1048576.0,
                         vglMemFree(VGL_MEM_VRAM) / 1048576.0);
        }
        if (Diag()) std::fprintf(stderr, "gfx:   meshes since last: %llu plain, %llu prog0, %llu skinned skipped\n",
                     static_cast<unsigned long long>(S().mesh_draws), static_cast<unsigned long long>(S().prog0_draws),
                     static_cast<unsigned long long>(S().skinned_skipped));
        S().mesh_draws = S().prog0_draws = S().skinned_skipped = 0;
        S().skipped_target = S().skipped_texture = S().skipped_other = 0;
        S().draws_this_frame = 0;
    }
}

bool DrawingToScreen() { return S().target == kMainTarget; }

// The texture behind a handle, with kMainTarget and kPreviousFrame mapped to the canonical images.
VglTexture *Resolve(TextureHandle handle) {
    if (handle == kMainTarget) handle = S().main_override != kNullTexture ? S().main_override : S().canonical[S().current];
    else if (handle == kPreviousFrame) handle = S().canonical[S().current ^ 1];
    auto found = S().textures.find(handle);
    return found == S().textures.end() ? nullptr : &found->second;
}

// Makes the GL texture and framebuffer of a render target.

void CreateTargetGl(VglTexture &texture) {
    const GLsizei w = std::max(1u, texture.info.pixel_width), h = std::max(1u, texture.info.pixel_height);
    {
        const bool want_shared = texture.info.shares_main_depth && S().main_depth != 0 &&
                                 static_cast<uint32_t>(w) == S().main_w && static_cast<uint32_t>(h) == S().main_h;
        for (size_t i = 0; i < g_spare_targets.size(); i++) {
            const SpareTarget &spare = g_spare_targets[i];
            if (spare.w == w && spare.h == h && spare.shared_depth == want_shared) {
                texture.gl = spare.gl;
                texture.fbo = spare.fbo;
                texture.depth = spare.depth;
                texture.attached_depth = spare.attached_depth;
                g_spare_targets.erase(g_spare_targets.begin() + static_cast<long>(i));
                vglSetFramebufferStoreLoadMode(texture.fbo, GL_FALSE, GL_FALSE);
                texture.keeps_depth = false;
                texture.loads_depth = false;
                S().bound_fbo = ~0u;
                glBindFramebuffer(GL_FRAMEBUFFER, texture.fbo);
                glViewport(0, 0, w, h);
                glDisable(GL_SCISSOR_TEST);
                glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                glClearColor(0, 0, 0, 0);
                glClear(GL_COLOR_BUFFER_BIT); // the shared main depth is left alone
                if (!want_shared) {
                    glDepthMask(GL_TRUE);
                    glClearDepth(1.0);
                    glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
                }
                return;
            }
        }
    }
    // Colour and depth need about 8 bytes a pixel; keep a margin for the game's textures.
    const size_t need = static_cast<size_t>(w) * h * 8 + 2 * 1024 * 1024;
    if (vglMemFree(VGL_MEM_VRAM) + vglMemFree(VGL_MEM_RAM) < need) {
        std::fprintf(stderr, "gfx: no memory for a %dx%d render target (vram free %.1f MB, ram %.1f MB, %u spares)\n",
                     w, h, vglMemFree(VGL_MEM_VRAM) / 1048576.0, vglMemFree(VGL_MEM_RAM) / 1048576.0,
                     static_cast<unsigned>(g_spare_targets.size()));
        return;
    }
    while (glGetError() != GL_NO_ERROR) {
    }
    glGenTextures(1, &texture.gl);
    glBindTexture(GL_TEXTURE_2D, texture.gl);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    if (glGetError() != GL_NO_ERROR || vglGetTexDataPointer(GL_TEXTURE_2D) == nullptr) {
        // Out of GPU memory: no target (draws into it are skipped) rather than a framebuffer on nothing.
        std::fprintf(stderr, "gfx: no memory for a %dx%d render target (vram free %.1f MB, ram %.1f MB)\n", w, h,
                     vglMemFree(VGL_MEM_VRAM) / 1048576.0, vglMemFree(VGL_MEM_RAM) / 1048576.0);
        glDeleteTextures(1, &texture.gl);
        texture.gl = 0;
        return;
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &texture.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, texture.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture.gl, 0);
    // The main images share one depth, and so do targets that share the main depth (the depth of
    // field's "beyond" image tests against the scene's depth); attached once, as re-attaching leaks.
    const bool share = texture.info.shares_main_depth && S().main_depth != 0 &&
                       static_cast<uint32_t>(w) == S().main_w && static_cast<uint32_t>(h) == S().main_h;
    if (!share) {
        glGenRenderbuffers(1, &texture.depth);
        glBindRenderbuffer(GL_RENDERBUFFER, texture.depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    }
    texture.attached_depth = share ? S().main_depth : texture.depth;
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, texture.attached_depth);
    // The Vita's GPU renders in tiles and by default drops a framebuffer's depth at the end of each
    // scene, i.e. at every switch to another target. The game switches targets mid-frame (effects,
    // copies) and then goes on drawing the room with the depth it had: keep it across scenes.
    // Only targets that are drawn with depth pay for that (KeepDepth); the others skip the memory traffic.
    vglSetFramebufferStoreLoadMode(texture.fbo, GL_FALSE, GL_FALSE);
    texture.keeps_depth = false;
    texture.loads_depth = false;
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    static int logged = 0;
    if (logged++ < 200) {
        std::fprintf(stderr, "gfx: render target %dx%d (logical %ux%u): fbo %u status %#x, vram free %.1f MB, %u spares\n",
                     w, h, texture.info.width, texture.info.height, texture.fbo, status,
                     vglMemFree(VGL_MEM_VRAM) / 1048576.0, static_cast<unsigned>(g_spare_targets.size()));
    }
    S().bound_fbo = ~0u;
    // A new target starts cleared, as Vulkan's do.
    glBindFramebuffer(GL_FRAMEBUFFER, texture.fbo);
    glViewport(0, 0, w, h);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glClearColor(0, 0, 0, 0);
    glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
}

// Binds a texture's framebuffer and sets the projection so logical units land on its pixels.
// Targets are drawn y up (logical row 0 in texture row 0), so sampling them later needs no flip.
bool BindTarget(VglTexture *texture) {
    if (texture == nullptr || texture->fbo == 0) {
        return false;
    }
    texture->content_dyn = t_dyn; // what is drawn into it from here is at this scale
    const Place place = PlaceOf(*texture);
    S().target_sx = place.sx;
    S().target_sy = place.sy;
    S().target_ox = place.ox;
    S().target_extends = texture->wide && g_wide;
    S().target_left = S().target_extends ? -place.ox / place.sx : 0.0f;
    S().target_right = S().target_extends ? (RegionW(texture->info, texture->wide) - place.ox) / place.sx
                                          : static_cast<float>(texture->info.width);
    if (S().bound_fbo == texture->fbo) {
        return true;
    }
    if (texture->keeps_depth && !texture->loads_depth) {
        // Its depth has been stored since its last scene: from now on each scene starts from it.
        vglSetFramebufferStoreLoadMode(texture->fbo, GL_TRUE, GL_TRUE);
        texture->loads_depth = true;
    }
    if (g_gpuprof_left > 0) GpuProfMark(TargetLabel(texture));
    glBindFramebuffer(GL_FRAMEBUFFER, texture->fbo);
    S().prof_fbo_binds++;
    glViewport(0, 0, texture->info.pixel_width, texture->info.pixel_height);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(-place.ox, texture->info.pixel_width - place.ox, 0, texture->info.pixel_height, 0, -1);
    glMatrixMode(GL_MODELVIEW);
    S().bound_fbo = texture->fbo;
    return true;
}

bool BindCurrentTarget() { return BindTarget(Resolve(S().target)); }

// A target drawn with depth keeps it across scenes from then on: the game switches targets mid-frame
// and goes on drawing with the depth it had.
void KeepDepthNow() {
    VglTexture *texture = Resolve(S().target);
    if (texture == nullptr || texture->fbo == 0 || texture->keeps_depth) return;
    // Store from this scene on; loading waits until a store has happened (BindTarget), as the memory
    // holds nothing yet.
    texture->keeps_depth = true;
    vglSetFramebufferStoreLoadMode(texture->fbo, GL_TRUE, GL_FALSE);
}
void KeepDepth(const DrawState &state) {
    if (state.depth_test == DepthTest::Always && !state.depth_write) return;
    KeepDepthNow();
}

// One textured quad: src (logical texels of the bound texture, size tw x th) onto dst (logical units
// of the bound target), no blending or tests.
void DrawTexturedQuad(float dx, float dy, float dw, float dh, float sx, float sy, float sw, float sh, float tw,
                      float th) {
    const float x0 = dx * S().target_sx, y0 = dy * S().target_sy;
    const float x1 = (dx + dw) * S().target_sx, y1 = (dy + dh) * S().target_sy;
    const float u0 = sx / tw, v0 = sy / th, u1 = (sx + sw) / tw, v1 = (sy + sh) / th;
    const float positions[] = {x0, y0, 0, x1, y0, 0, x1, y1, 0, x0, y0, 0, x1, y1, 0, x0, y1, 0};
    const float uvs[] = {u0, v0, u1, v0, u1, v1, u0, v0, u1, v1, u0, v1};
    static const uint8_t white[24] = {255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
                                      255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255};
    glDisable(GL_BLEND);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glDepthMask(GL_FALSE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_TEXTURE_2D);
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_COLOR_ARRAY);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glVertexPointer(3, GL_FLOAT, 0, positions);
    glColorPointer(4, GL_UNSIGNED_BYTE, 0, white);
    glTexCoordPointer(2, GL_FLOAT, 0, uvs);
    UseFfp();
    glDrawArrays(GL_TRIANGLES, 0, 6);
}

// An image the size of the letterboxed frame, onto the screen.
void DrawImageToScreen(VglTexture *image) {
    if (g_gpuprof_left > 0) GpuProfMark("present (screen copy and swap)");
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    S().bound_fbo = 0;
    glViewport(0, 0, kScreenWidth, kScreenHeight);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, kScreenWidth, kScreenHeight, 0, 0, -1); // y down
    glMatrixMode(GL_MODELVIEW);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (image == nullptr || image->gl == 0) {
        return;
    }
    glBindTexture(GL_TEXTURE_2D, image->gl);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    S().target_sx = S().target_sy = 1.0f;
    const float       h = static_cast<float>(kScreenHeight);
    const SourceScale as_drawn(*image);
    if (image->wide && g_wide) {
        const float part = image->wide ? t_dyn : 1.0f;
        DrawTexturedQuad(0, 0, static_cast<float>(kScreenWidth), h, 0, 0, part, part, 1, 1);
    } else {
        // 4:3: the frame in the middle of the picture.
        const Place place = PlaceOf(*image);
        const float pw = static_cast<float>(std::max(1u, image->info.pixel_width));
        const float u0 = place.ox / pw, u1 = (place.ox + image->info.width * place.sx) / pw;
        const float w = S().config.logical_width * FrameScale();
        DrawTexturedQuad((kScreenWidth - w) / 2.0f, 0, w, h, u0, 0, u1 - u0, image->wide ? t_dyn : 1.0f, 1, 1);
    }
    S().bound_fbo = ~0u;
}

// Converts an Index8 texture with its palette into the GL texture when either changed.
void PrepareIndexed(VglTexture &texture, TextureHandle palette_handle) {
    auto palette = S().textures.find(palette_handle);
    if (palette == S().textures.end() || !palette->second.is_palette) {
        return;
    }
    uint32_t generation = palette->second.palette_generation;
    if (!texture.dirty && texture.converted_palette == palette_handle && texture.converted_generation == generation) {
        return;
    }
    const uint64_t convert_start = sceKernelGetProcessTimeWide();
    uint32_t w = texture.info.pixel_width, h = texture.info.pixel_height;
    auto    &rgba = S().rgba_scratch;
    rgba.resize(static_cast<size_t>(w) * h);
    const auto &colors = palette->second.palette;
    for (size_t i = 0; i < rgba.size() && i < texture.indices.size(); i++) {
        rgba[i] = colors[texture.indices[i]];
    }
    glBindTexture(GL_TEXTURE_2D, texture.gl);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    texture.converted_palette = palette_handle;
    texture.converted_generation = generation;
    texture.dirty = false;
    S().prof_conversions++;
    S().prof_convert_texels += static_cast<uint64_t>(w) * h;
    S().prof_convert_us += sceKernelGetProcessTimeWide() - convert_start;
}

// Binds the texture of a draw; false when it cannot be drawn (unknown, a render target, no palette).
// Where logical u 0 lies in the texture BindTexture bound last (images of the frame: past their sides).
float g_u_offset = 0.0f;

bool BindTexture(const TextureBinding &binding, float &u_scale, float &v_scale) {
    VglTexture *resolved = Resolve(binding.texture);
    if (resolved == nullptr || resolved->gl == 0 || (resolved->is_target && resolved->fbo == S().bound_fbo)) {
        return false; // unknown, not made yet, or the target being drawn into
    }
    VglTexture &texture = *resolved;
    if (texture.indexed) {
        PrepareIndexed(texture, binding.palette);
        if (texture.converted_palette == kNullTexture) {
            return false;
        }
    }
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, texture.gl);
    GLint filter = binding.filter == Filter::Linear ? GL_LINEAR : GL_NEAREST;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, binding.wrap_u == Wrap::Repeat ? GL_REPEAT : GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, binding.wrap_v == Wrap::Repeat ? GL_REPEAT : GL_CLAMP_TO_EDGE);
    if (texture.wide) {
        const SourceScale as_drawn(texture);
        const Place       place = PlaceOf(texture);
        u_scale = place.sx / std::max(1u, texture.info.pixel_width);
        v_scale = place.sy / std::max(1u, texture.info.pixel_height);
        g_u_offset = place.ox / std::max(1u, texture.info.pixel_width);
    } else {
        u_scale = 1.0f / std::max(1u, texture.info.width);
        v_scale = 1.0f / std::max(1u, texture.info.height);
        g_u_offset = 0.0f;
    }
    return true;
}

GLenum BlendFactorC(uint8_t c, bool one_minus) {
    switch (c) {
        case 1: return one_minus ? GL_ONE_MINUS_DST_ALPHA : GL_DST_ALPHA;
        default: return one_minus ? GL_ONE_MINUS_SRC_ALPHA : GL_SRC_ALPHA; // 0 source alpha; 2 FIX, in the vertex alpha
    }
}

// GS ALPHA ((A - B) * C >> 7) + D as GL blending. A, B, D: 0 source, 1 destination, 2 zero.
void ApplyBlend(const DrawState &state) {
    if (!state.blend) {
        glDisable(GL_BLEND);
        return;
    }
    const GsBlend &b = state.alpha;
    const GLenum   C = BlendFactorC(b.c, false), C1 = BlendFactorC(b.c, true);
    GLenum         eq = GL_FUNC_ADD, sf = GL_SRC_ALPHA, df = GL_ONE_MINUS_SRC_ALPHA;
    // A, B, D: 0 Cs, 1 Cd, 2 zero.
    const int key = b.a * 100 + b.b * 10 + b.d;
    switch (key) {
        case 11: sf = C; df = C1; break;                               // (Cs - Cd) C + Cd: mix
        case 21: sf = C; df = GL_ONE; break;                           // Cs C + Cd: add
        case 22: sf = C; df = GL_ZERO; break;                          // Cs C
        case 20: sf = GL_ONE; df = GL_ZERO; break;                     // Cs C + Cs ~ Cs (rare)
        case 100: sf = C1; df = C; break;                              // (Cd - Cs) C + Cs
        case 120: sf = GL_ONE; df = C; break;                          // Cd C + Cs
        case 122: sf = GL_ZERO; df = C; break;                         // Cd C
        case 121: sf = GL_ZERO; df = GL_ONE; break;                    // Cd (1 + C): Cd, near enough
        case 201: eq = GL_FUNC_REVERSE_SUBTRACT; sf = C; df = GL_ONE; break; // Cd - Cs C
        case 211: sf = GL_ZERO; df = C1; break;                        // Cd (1 - C): darken
        case 12: eq = GL_FUNC_SUBTRACT; sf = C; df = C; break;         // (Cs - Cd) C
        case 202: case 212: sf = GL_ZERO; df = GL_ZERO; break;         // negative: black
        case 221: sf = GL_ZERO; df = GL_ONE; break;                    // Cd
        case 220: sf = GL_ONE; df = GL_ZERO; break;                    // Cs
        case 222: sf = GL_ZERO; df = GL_ZERO; break;                   // 0
        case 101: sf = C1; df = C; break;                              // (Cd - Cs) C + Cd ~ approximation
        default: break;
    }
    glEnable(GL_BLEND);
    glBlendEquation(eq);
    glBlendFunc(sf, df);
}

// A rect on the bound target that reaches a side of the logical frame goes on to the picture's edge
// when the picture shows past the frame (Wide): retail's screen edge was the frame's.
void ExtendX(float &x0, float &x1) {
    if (!S().target_extends) return;
    const float width = S().config.logical_width;
    if (x0 <= 0.0f && x1 > 0.0f) x0 = std::min(x0, S().target_left);
    if (x1 >= width && x0 < width) x1 = std::max(x1, S().target_right);
}
// Scissors the bound target to a logical rect (y up, as targets are drawn: logical rows as they are).
void ScissorLogical(const LogicalRect &rect, bool extend) {
    float x0 = rect.x, x1 = rect.x + rect.w;
    if (extend) ExtendX(x0, x1);
    const float sx = S().target_sx, sy = S().target_sy, ox = S().target_ox;
    const int   x = static_cast<int>(std::floor(x0 * sx + ox)), y = static_cast<int>(std::floor(rect.y * sy));
    const int   w = static_cast<int>(std::ceil((x1 - x0) * sx)), h = static_cast<int>(std::ceil(rect.h * sy));
    glEnable(GL_SCISSOR_TEST);
    glScissor(x, y, std::max(0, w), std::max(0, h));
}

void ApplyState(const DrawState &state) {
    ApplyBlend(state);
    if (state.alpha_test && state.alpha_func != AlphaFunc::Always) {
        static constexpr GLenum kFuncs[] = {GL_NEVER, GL_ALWAYS, GL_LESS, GL_LEQUAL, GL_EQUAL, GL_GEQUAL, GL_GREATER, GL_NOTEQUAL};
        glEnable(GL_ALPHA_TEST);
        glAlphaFunc(kFuncs[static_cast<int>(state.alpha_func)], std::min(1.0f, state.alpha_ref / 128.0f));
    } else {
        glDisable(GL_ALPHA_TEST);
    }
    switch (state.depth_test) {
        case DepthTest::Always:
            glDisable(GL_DEPTH_TEST);
            break;
        case DepthTest::Never:
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(GL_NEVER);
            break;
        case DepthTest::GEqual:
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(GL_LEQUAL); // GS z >= buffer, with z stored as 1 - z
            break;
        case DepthTest::Greater:
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(GL_LESS); // GS z > buffer, with z stored as 1 - z
            break;
    }
    glDepthMask(state.depth_write ? GL_TRUE : GL_FALSE);
    if (state.scissor && std::isfinite(state.scissor_rect.w) && std::isfinite(state.scissor_rect.h)) {
        ScissorLogical(state.scissor_rect, state.extend_scissor);
    } else {
        glDisable(GL_SCISSOR_TEST);
    }
    GLboolean all = state.color_write_mask ? GL_TRUE : GL_FALSE;
    glColorMask(all, all, all, all);
    // Faces: the game's front faces are counter-clockwise on a y-down target; our targets hold the
    // same image drawn y up, so GL sees them clockwise.
    const bool volume = state.stencil_test && state.color_write_mask == 0 && state.cull != CullMode::None && g_volume_mode != 0;
    if (state.cull == CullMode::None || volume) {
        glDisable(GL_CULL_FACE);
    } else {
        glEnable(GL_CULL_FACE);
        glFrontFace(g_front_face);
        glCullFace(state.cull == CullMode::Front ? GL_FRONT : GL_BACK);
    }
    if (state.stencil_test) {
        static constexpr GLenum kCompare[] = {GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS};
        static constexpr GLenum kOp[] = {GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP};
        glEnable(GL_STENCIL_TEST);
        glFrontFace(g_front_face);
        StencilFace front = state.stencil_front, back = state.stencil_back;
        if (volume) {
            // The faces culling would drop keep the stencil as it is instead.
            StencilFace keep = front;
            keep.fail = keep.pass = keep.depth_fail = StencilOp::Keep;
            const bool drop_front = (state.cull == CullMode::Front) != (g_volume_mode == 2);
            (drop_front ? front : back) = keep;
        }
        for (const auto &[face, f] : {std::pair{GL_FRONT, front}, std::pair{GL_BACK, back}}) {
            glStencilFuncSeparate(face, kCompare[static_cast<int>(f.compare)], f.reference, f.compare_mask);
            glStencilOpSeparate(face, kOp[static_cast<int>(f.fail)], kOp[static_cast<int>(f.depth_fail)], kOp[static_cast<int>(f.pass)]);
            glStencilMaskSeparate(face, f.write_mask);
        }
    } else {
        glDisable(GL_STENCIL_TEST);
    }
}

// One vertex into the scratch arrays: logical space to screen pixels, GS colours to GL ones.
void PushVertex(const Vertex2D &v, bool textured, float u_scale, float v_scale, const DrawState &state) {
    S().positions.push_back(v.x * S().target_sx);
    S().positions.push_back(v.y * S().target_sy);
    S().positions.push_back(1.0f - v.z); // GS depth 1 near: GL 0 near
    S().uvs.push_back(v.u * u_scale + g_u_offset);
    S().uvs.push_back(v.v * v_scale);
    for (int c = 0; c < 3; c++) {
        int value = textured ? v.color[c] * 2 : v.color[c]; // textured: 0x80 is 1.0
        S().colors.push_back(static_cast<uint8_t>(std::min(value, 255)));
    }
    int alpha = (state.blend && state.alpha.c == 2) ? state.alpha.fix : v.color[3];
    S().colors.push_back(static_cast<uint8_t>(std::min(alpha * 2, 255))); // GS alpha 0x80 is 1.0
}

void DrawArrays(GLenum mode, bool textured, const float *positions, const float *uvs, const uint8_t *colors,
                size_t count) {
    if (count == 0) {
        return;
    }
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_COLOR_ARRAY);
    glVertexPointer(3, GL_FLOAT, 0, positions);
    glColorPointer(4, GL_UNSIGNED_BYTE, 0, colors);
    if (textured) {
        glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        glTexCoordPointer(2, GL_FLOAT, 0, uvs);
    } else {
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        glDisable(GL_TEXTURE_2D);
    }
    UseFfp();
    const uint64_t d2_t0 = ProfNow();
    glDrawArrays(mode, 0, static_cast<GLsizei>(count));
    g_sub_us[6] += ProfNow() - d2_t0;
    g_d2_verts += count;
    S().draws_this_frame++;
}

void DrawScratch(GLenum mode, bool textured) {
    DrawArrays(mode, textured, S().positions.data(), S().uvs.data(), S().colors.data(), S().positions.size() / 3);
}

} // namespace

// --- Lifecycle -------------------------------------------------------------------------------------

std::optional<RenderThreadMode> ParseRenderThreadMode(std::string_view text) {
    std::string lower(text);
    std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower == "off") {
        return RenderThreadMode::Off;
    }
    if (lower == "lockstep") {
        return RenderThreadMode::Lockstep;
    }
    if (lower == "async") {
        return RenderThreadMode::Async;
    }
    return std::nullopt;
}

void RendererInit(SDL_Window *, const RendererConfig &config) {
    S().config = config;
    S().layout = config.layout;
    S().render_scale = config.render_scale > 0.0f ? config.render_scale
                                                  : std::max(1.0f, std::round(kScreenHeight / config.logical_height));
    S().initialised = true;
    struct stat info {};
    if (stat("ur0:data/libshacccg.suprx", &info) != 0) {
        std::fprintf(stderr, "gfx: ur0:data/libshacccg.suprx is missing; install it with ShaRKBR33D. Drawing nothing.\n");
        return;
    }
    GlStartWorker();
    // The per-frame scratch pool for vertex data and uploads: 24 MB rather than vitaGL's 32 (a frame
    // that needs more takes a temporary block).
    vglSetCircularPoolSize(24 * 1024 * 1024);
    // 8 MB of the legacy vertex pool for client-side arrays; textures over 1 MB go to CDRAM.
    // vglInitExtended returns whether it fell back to a smaller resolution, not whether it worked.
    // 12 MB of user memory stays outside vitaGL: the GPU driver takes the memory for each new render
    // target size from it (sceGxmCreateRenderTarget), and with 1 MB entering a dungeon failed to make one.
    if (vglInitExtended(8 * 1024 * 1024, kScreenWidth, kScreenHeight, 12 * 1024 * 1024, SCE_GXM_MULTISAMPLE_NONE)) {
        std::fprintf(stderr, "gfx: vitaGL fell back to a smaller resolution than 960x544\n");
    }
    // No wait for the vertical blank at a swap: the game's clock paces the ticks, and a frame that
    // just misses a blank would otherwise wait a whole extra one (30 fps when 50 were possible).
    vglWaitVblankStart(GL_TRUE); // the GL thread waits for the blank, not the game
    vglSetDisplayCallback(FlipHold);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, kScreenWidth, kScreenHeight, 0, 0, -1); // pixels, y down; window depth = vertex z in [0, 1]
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glDisable(GL_CULL_FACE);
    glClearDepth(1.0);
    S().ready = true;
    // The main image is drawn off screen at the letterboxed size, then copied to the screen at present;
    // two of them so the last frame stays readable as kPreviousFrame.
    // The main images at the render scale (1: the PS2's 640x480; GPU memory is short), stretched to
    // the letterboxed screen at present.
    // As wide as the screen's shape (848 x 480 at scale 1): the frame in the middle, the sides for Wide.
    const uint32_t main_h = static_cast<uint32_t>(std::lround(config.logical_height * S().render_scale));
    const uint32_t main_w = (static_cast<uint32_t>(std::lround(main_h * static_cast<double>(kScreenWidth) / kScreenHeight)) + 1u) & ~1u;
    S().main_w = main_w;
    S().main_h = main_h;
    // Scenes in flight per render target. vitaGL gives each framebuffer's GXM render target one, so
    // every return to a target within a frame waited for the GPU to finish its last scene there:
    // the GL thread stalled ~2 ms at each switch. The main images get many (the frame comes back to
    // them after every effect), the other targets a few; the driver memory each costs comes from the
    // user memory kept outside vitaGL.
    {
        auto rt_mem = [](uint32_t w, uint32_t h, int scenes) {
            SceGxmRenderTargetParams params{};
            params.width = w;
            params.height = h;
            params.scenesPerFrame = scenes;
            params.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
            params.driverMemBlock = -1;
            unsigned int size = 0;
            sceGxmGetRenderTargetMemSize(&params, &size);
            return size;
        };
        const uint32_t mh = static_cast<uint32_t>(std::lround(config.logical_height * S().render_scale));
        const uint32_t mw = (static_cast<uint32_t>(std::lround(mh * static_cast<double>(kScreenWidth) / kScreenHeight)) + 1u) & ~1u;
        std::fprintf(stderr, "gfx: render target driver memory at %ux%u: 1 scene %u KB, 2 %u KB, 4 %u KB, 8 %u KB\n", mw, mh,
                     rt_mem(mw, mh, 1) / 1024, rt_mem(mw, mh, 2) / 1024, rt_mem(mw, mh, 4) / 1024, rt_mem(mw, mh, 8) / 1024);
        g_main_scenes = rt_mem(mw, mh, 8) * 3 <= 3u * 1024 * 1024 ? 8 : 4;
        g_other_scenes = rt_mem(mw, mh, 4) * 24 <= 4u * 1024 * 1024 ? 4 : 2;
        std::fprintf(stderr, "gfx: scenes per frame: main images %d, other targets %d\n", g_main_scenes, g_other_scenes);
        vglSetupRenderTargetScenesNum(1, static_cast<uint8_t>(g_main_scenes));
    }
    glGenRenderbuffers(1, &S().main_depth);
    glBindRenderbuffer(GL_RENDERBUFFER, S().main_depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, main_w, main_h);
    for (TextureHandle &canonical : S().canonical) {
        canonical = AddTexture({static_cast<uint32_t>(config.logical_width), static_cast<uint32_t>(config.logical_height),
                                main_w, main_h, TextureFormat::Rgba8, 1, true, true, true, true});
        S().textures[canonical].is_target = true;
        CreateTargetGl(S().textures[canonical]);
    }
    S().display = AddTexture({static_cast<uint32_t>(config.logical_width), static_cast<uint32_t>(config.logical_height),
                              main_w, main_h, TextureFormat::Rgba8, 1, true, true, false, true});
    S().textures[S().display].is_target = true;
    CreateTargetGl(S().textures[S().display]);
    vglSetupRenderTargetScenesNum(1, static_cast<uint8_t>(g_other_scenes));
    std::fprintf(stderr, "gfx: vitaGL ready, logical %.0fx%.0f at scale %.3f\n", config.logical_width,
                 config.logical_height, FrameScale());
    g_worker_on = true;
    LoadShadowsSetting();
    LoadAspectSetting();
    LoadPerfSetting();
    LoadFpsSetting();
}

RendererFeatures ActiveRendererFeatures() { return {0, true, true, true, true, false, false}; }
bool             HeadlessSurfaceAvailable() { return false; }
void             RendererShutdown() { S().initialised = false; }
RenderThreadMode ActiveRenderThreadMode() { return RenderThreadMode::Off; }
bool             OnRenderThread() { return true; }

RenderLease::RenderLease() = default;
RenderLease::~RenderLease() = default;

void SetRenderIdleHook(RenderIdleHook, void *) {}
void WakeRenderThread() {}
void RendererResize() {}
void RendererSuspend() {}
void RendererResume() {}
void SetPresentMode(PresentMode) {}

void         SetFrameTimingEnabled(bool) {}
bool         FrameTimingEnabled() { return false; }
FrameTimings TakeFrameTimings() { return {}; }

void SetAnisotropy(int) {}

bool BeginFrame() {
    TraceFirst("BeginFrame", g_trace_begin_frame);
    GlDrain();
    GlLock lock(g_gl_mutex);
    S().target = kMainTarget;
    g_api_target = kMainTarget;
    if (S().ready) {
        StartTickImage();
    }
    S().in_frame = true;
    return true;
}

void EndFrame() {
    TraceFirst("EndFrame", g_trace_end_frame);
    GlDrain();
    GlLock lock(g_gl_mutex);
    PresentImage(Resolve(kMainTarget));
    S().in_frame = false;
}
bool InFrame() { return S().in_frame; }

uint32_t ValidationMessageCount() { return 0; }
// The game checks this to know the renderer is up (texture_registry RendererUp) before making textures.
uint32_t PipelineCount() { return S().ready ? 1 : 0; }
double   PipelineCompileSeconds() { return 0.0; }
float    RenderScale() { return S().render_scale; }
void     SetRenderScale(float scale) { S().render_scale = scale > 0.0f ? scale : 1.0f; }

void        SetFrameLayout(const FrameLayout &layout) { S().layout = layout; }
FrameLayout CurrentFrameLayout() { return S().layout; }

// --- Textures --------------------------------------------------------------------------------------

TextureHandle CreateTexture(const TextureDesc &desc) {
    GlLock gl_lock(g_gl_mutex);
    TraceFirst("CreateTexture", g_trace_create_texture);
    uint32_t      lw = desc.logical_width ? desc.logical_width : desc.width;
    uint32_t      lh = desc.logical_height ? desc.logical_height : desc.height;
    TextureHandle handle = AddTexture({lw, lh, desc.width, desc.height, desc.format, desc.mip_levels, desc.has_alpha,
                                       false, false, false});
    VglTexture   &texture = S().textures[handle];
    texture.indexed = desc.format == TextureFormat::Index8;
    if (static_cast<size_t>(desc.width) * desc.height * 4 >= 4u * 1024 * 1024) {
        std::fprintf(stderr, "gfx: big texture %ux%u (%s)\n", desc.width, desc.height, texture.indexed ? "indexed" : "rgba");
    }
    if (texture.indexed) {
        texture.indices.assign(static_cast<size_t>(desc.width) * desc.height, 0);
    }
    if (S().ready) {
        glGenTextures(1, &texture.gl);
        glBindTexture(GL_TEXTURE_2D, texture.gl);
        if (!texture.indexed) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, desc.width, desc.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        }
    }
    g_game_info[handle] = texture.info;
    g_tick_creates++;
    return handle;
}

TextureHandle CreatePalette() {
    GlLock gl_lock(g_gl_mutex);
    TextureHandle handle = AddTexture({256, 1, 256, 1, TextureFormat::Rgba8, 1, true, false, false, false});
    S().textures[handle].is_palette = true;
    g_game_info[handle] = S().textures[handle].info;
    return handle;
}

TextureHandle CreateRenderTarget(uint32_t logical_width, uint32_t logical_height, bool has_alpha,
                                 bool share_main_depth, bool frame_target) {
    GlLock gl_lock(g_gl_mutex);
    // Phase 3: real off-screen targets. Until then draws into one are skipped.
    TextureHandle handle = AddTexture(TargetInfo(logical_width, logical_height, has_alpha, share_main_depth, frame_target));
    VglTexture &texture = S().textures[handle];
    texture.is_target = true;
    if (S().ready) {
        CreateTargetGl(texture);
    }
    g_game_info[handle] = texture.info;
    g_tick_creates++;
    return handle;
}

void DestroyTexture(TextureHandle texture);
TextureHandle NamedRenderTarget(std::string_view name, uint32_t logical_width, uint32_t logical_height,
                                bool has_alpha, bool share_main_depth, bool frame_target) {
    if (auto found = S().named.find(name); found != S().named.end()) {
        // The same name asked for with another size or shape is a new target, as in Kazarov's renderer:
        // the plain depth of field's half-size "dof far" otherwise served the heat haze, which draws
        // and samples it as a full frame (streaks across the far scenery).
        const TextureHandle existing = found->second;
        const auto          known = g_game_info.find(existing);
        if (known == g_game_info.end()) {
            return existing;
        }
        const TextureInfo &info = known->second;
        const bool         same_size = share_main_depth || (info.width == logical_width && info.height == logical_height);
        const bool         same_shape = info.shares_main_depth == share_main_depth &&
                                        (share_main_depth || info.frame_target == frame_target);
        if (same_size && same_shape && info.has_alpha == has_alpha) {
            return existing;
        }
        std::fprintf(stderr, "gfx: target \"%.*s\" made again: %ux%u was %ux%u\n", static_cast<int>(name.size()), name.data(),
                     logical_width, logical_height, info.width, info.height);
        DestroyTexture(existing);
    }
    TextureHandle handle = CreateRenderTarget(logical_width, logical_height, has_alpha, share_main_depth, frame_target);
    S().named.emplace(std::string(name), handle);
    std::fprintf(stderr, "gfx: target \"%.*s\" %ux%u (%u named)\n", static_cast<int>(name.size()), name.data(), logical_width,
                 logical_height, static_cast<unsigned>(S().named.size()));
    return handle;
}

TextureHandle FindNamedRenderTarget(std::string_view name) {
    auto found = S().named.find(name);
    return found == S().named.end() ? kNullTexture : found->second;
}

void DestroyTextureNow(TextureHandle texture);
void DestroyTexture(TextureHandle texture) {
    if (texture != S().canonical[0] && texture != S().canonical[1] && texture != S().display) g_game_info.erase(texture);
    std::erase_if(S().named, [&](const auto &entry) { return entry.second == texture; });
    GlEnqueue([texture] {
        GlLock lock(g_gl_mutex);
        DestroyTextureNow(texture);
    });
}
void DestroyTextureNow(TextureHandle texture) {
    if (texture == S().canonical[0] || texture == S().canonical[1] || texture == S().display) {
        return;
    }
    if (auto found = S().textures.find(texture); found != S().textures.end()) {
        VglTexture &gone = found->second;
        if (gone.fbo != 0) {
            // Kept for the next target of its size (see g_spare_targets).
            if (S().bound_fbo == gone.fbo) S().bound_fbo = ~0u;
            // A few of each size stay for reuse; the rest are deleted after the next present.
            int same = 0;
            for (const SpareTarget &spare : g_spare_targets)
                if (spare.w == static_cast<GLsizei>(std::max(1u, gone.info.pixel_width)) &&
                    spare.h == static_cast<GLsizei>(std::max(1u, gone.info.pixel_height)))
                    same++;
            (same >= 1 ? g_doomed_targets : g_spare_targets).push_back({static_cast<GLsizei>(std::max(1u, gone.info.pixel_width)),
                                       static_cast<GLsizei>(std::max(1u, gone.info.pixel_height)),
                                       gone.attached_depth != gone.depth, gone.gl, gone.fbo, gone.depth,
                                       gone.attached_depth});
        } else if (gone.gl != 0) {
            glDeleteTextures(1, &gone.gl);
        }
    }
    S().textures.erase(texture);
    std::erase_if(S().named, [&](const auto &entry) { return entry.second == texture; });
}

bool UpdateTextureGl(TextureHandle handle, uint32_t mip, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                     const void *pixels, uint32_t row_length);
// The pixels are copied and the upload queued behind the GL thread's work, so the game thread doesn't
// wait for it and the tick being drawn keeps the texture it was recorded with.
bool UpdateTexture(TextureHandle handle, uint32_t mip, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                   const void *pixels, uint32_t row_length) {
    auto info = g_game_info.find(handle);
    if (info == g_game_info.end() || pixels == nullptr || mip != 0) {
        return info != g_game_info.end();
    }
    const uint32_t bpp = info->second.format == TextureFormat::Index8 ? 1 : 4;
    const uint32_t stride = row_length ? row_length : w;
    auto copy = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(w) * h * bpp);
    g_tick_upload_bytes += copy->size();
    for (uint32_t row = 0; row < h; row++) {
        std::memcpy(copy->data() + static_cast<size_t>(row) * w * bpp,
                    static_cast<const uint8_t *>(pixels) + static_cast<size_t>(row) * stride * bpp, static_cast<size_t>(w) * bpp);
    }
    GlEnqueue([=] {
        GlLock lock(g_gl_mutex);
        UpdateTextureGl(handle, 0, x, y, w, h, copy->data(), w);
    });
    return true;
}
bool UpdateTextureGl(TextureHandle handle, uint32_t mip, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                     const void *pixels, uint32_t row_length) {
    auto found = S().textures.find(handle);
    if (found == S().textures.end() || pixels == nullptr || mip != 0) {
        return found != S().textures.end();
    }
    VglTexture &texture = found->second;
    uint32_t    stride = row_length ? row_length : w;
    uint32_t    tw = texture.info.pixel_width;
    // Clamp to the texture: vitaGL's release build does not check.
    if (x >= tw || y >= texture.info.pixel_height) return true;
    w = std::min(w, tw - x);
    h = std::min(h, texture.info.pixel_height - y);
    if (texture.indexed) {
        const auto *src = static_cast<const uint8_t *>(pixels);
        for (uint32_t row = 0; row < h && y + row < texture.info.pixel_height; row++) {
            std::memcpy(&texture.indices[(y + row) * tw + x], src + static_cast<size_t>(row) * stride,
                        std::min(w, tw - x));
        }
        texture.dirty = true;
        return true;
    }
    if (texture.gl == 0) {
        return true;
    }
    const auto *src = static_cast<const uint32_t *>(pixels);
    if (stride != w) {
        auto &packed = S().rgba_scratch;
        packed.resize(static_cast<size_t>(w) * h);
        for (uint32_t row = 0; row < h; row++) {
            std::memcpy(&packed[static_cast<size_t>(row) * w], src + static_cast<size_t>(row) * stride, w * 4);
        }
        src = packed.data();
    }
    glBindTexture(GL_TEXTURE_2D, texture.gl);
    glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, src);
    return true;
}

bool UpdateTextureNow(TextureHandle texture, uint32_t mip, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                      const void *pixels, uint32_t row_length) {
    return UpdateTexture(texture, mip, x, y, w, h, pixels, row_length);
}

bool UpdatePalette(TextureHandle palette, const uint32_t *rgba, uint32_t first, uint32_t count) {
    if (!g_game_info.contains(palette) || rgba == nullptr) {
        return false;
    }
    count = first < 256 ? std::min(count, 256 - first) : 0;
    std::vector<uint32_t> copy(rgba, rgba + count);
    GlEnqueue([palette, first, copy = std::move(copy)] {
        GlLock lock(g_gl_mutex);
        auto found = S().textures.find(palette);
        if (found == S().textures.end()) return;
        for (size_t i = 0; i < copy.size(); i++) found->second.palette[first + i] = copy[i];
        found->second.palette_generation++;
    });
    return true;
}

std::optional<TextureInfo> GetTextureInfo(TextureHandle texture) {
    if (texture == kMainTarget || texture == kPreviousFrame) {
        TextureInfo info = TargetInfo(static_cast<uint32_t>(S().config.logical_width),
                                      static_cast<uint32_t>(S().config.logical_height), true, false, true);
        info.pixel_width = S().main_w;
        info.pixel_height = S().main_h;
        return info;
    }
    auto found = g_game_info.find(texture);
    if (found == g_game_info.end()) {
        return std::nullopt;
    }
    return found->second;
}

// Same as Kazarov's (resources.cpp): the PS2's alpha runs 0 to 128.
void ConvertPs2Alpha(uint32_t *rgba, size_t count) {
    auto *bytes = reinterpret_cast<uint8_t *>(rgba);
    for (size_t i = 0; i < count; i++) {
        uint8_t &alpha = bytes[i * 4 + 3];
        alpha = static_cast<uint8_t>(std::min(alpha * 2, 255));
    }
}

// --- Meshes ----------------------------------------------------------------------------------------

MeshHandle CreateMesh(std::span<const Vertex3D> vertices, std::span<const uint32_t> indices) {
    GlLock gl_lock(g_gl_mutex);
    if (vertices.empty() || indices.empty()) {
        return kNullMesh;
    }
    MeshHandle handle = S().next_mesh++;
    g_game_meshes[handle] = true;
    auto &mesh = S().meshes[handle];
    mesh.vertices.assign(vertices.begin(), vertices.end());
    mesh.indices.assign(indices.begin(), indices.end());
    return handle;
}

bool RecordMeshUpdate(MeshHandle mesh, uint32_t first, std::span<const Vertex3D> vertices);

bool ApplyMeshVertices(MeshHandle mesh, uint32_t first, std::span<const Vertex3D> vertices) {
    auto found = S().meshes.find(mesh);
    if (found == S().meshes.end()) {
        return false;
    }
    for (auto &[key, range] : found->second.ranges) {
        if (range.vbo) glDeleteBuffers(1, &range.vbo);
    }
    found->second.ranges.clear();
    found->second.vertices_dirty = true;
    auto &stored = found->second.vertices;
    for (size_t i = 0; i < vertices.size() && first + i < stored.size(); i++) {
        stored[first + i] = vertices[i];
    }
    return true;
}
// A mesh is rewritten between the draws of a tick (one model drawn as several objects, a skinned
// mesh per character): while recording, the rewrite becomes a command, so each draw sees the
// vertices it was recorded with.
bool UpdateMeshVertices(MeshHandle mesh, uint32_t first, std::span<const Vertex3D> vertices) {
    if (RecordMeshUpdate(mesh, first, vertices)) {
        return g_game_meshes.contains(mesh);
    }
    GlDrain();
    GlLock gl_lock(g_gl_mutex);
    return ApplyMeshVertices(mesh, first, vertices);
}

void DestroyMeshNow(MeshHandle mesh);
void DestroyMesh(MeshHandle mesh) {
    g_game_meshes.erase(mesh);
    GlEnqueue([mesh] {
        GlLock lock(g_gl_mutex);
        DestroyMeshNow(mesh);
    });
}
void DestroyMeshNow(MeshHandle mesh) {
    auto found = S().meshes.find(mesh);
    if (found == S().meshes.end()) return;
    for (auto &[key, range] : found->second.ranges) {
        if (range.vbo) glDeleteBuffers(1, &range.vbo);
    }
    if (found->second.vbo) glDeleteBuffers(1, &found->second.vbo);
    if (found->second.ibo) glDeleteBuffers(1, &found->second.ibo);
    S().meshes.erase(found);
}

MeshTransform IdentityMeshTransform() {
    MeshTransform transform;
    for (float *m : {transform.projection, transform.view, transform.middle, transform.model, transform.local}) {
        std::memcpy(m, kIdentity.data(), sizeof(float) * 16);
    }
    return transform;
}

// The inverse of a matrix whose last row is 0 0 0 1 (column-major, as the game's matrices are).
bool InvertAffineTransform(const float m[16], float inverse[16]) {
    float a = m[0], b = m[4], c = m[8];
    float d = m[1], e = m[5], f = m[9];
    float g = m[2], h = m[6], i = m[10];
    float det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    if (!std::isfinite(det) || std::fabs(det) < 1e-12f) {
        return false;
    }
    float r = 1.0f / det;
    float out[16] = {(e * i - f * h) * r, -(d * i - f * g) * r, (d * h - e * g) * r, 0,
                     -(b * i - c * h) * r, (a * i - c * g) * r, -(a * h - b * g) * r, 0,
                     (b * f - c * e) * r, -(a * f - c * d) * r, (a * e - b * d) * r, 0,
                     0, 0, 0, 1};
    float tx = m[12], ty = m[13], tz = m[14];
    out[12] = -(out[0] * tx + out[4] * ty + out[8] * tz);
    out[13] = -(out[1] * tx + out[5] * ty + out[9] * tz);
    out[14] = -(out[2] * tx + out[6] * ty + out[10] * tz);
    std::memcpy(inverse, out, sizeof(out));
    return true;
}

// --- Drawing (all no-ops) --------------------------------------------------------------------------

// Consecutive 2D draws into the same target with the same texture and state go to the GPU as one
// draw while a list runs (Run): the dungeon's effects and HUD were ~200 tiny draws a frame, each one
// costing vitaGL ~60 us.
struct Batch2D {
    bool           active = false;
    TextureHandle  target = kNullTexture;
    TextureBinding binding{};
    DrawState      state{};
    bool           textured = false;
    float          u_scale = 1.0f, v_scale = 1.0f, u_offset = 0.0f;
};
Batch2D g_batch2d;
bool    g_batching2d = false;

void Flush2D() {
    if (!g_batch2d.active) return;
    g_batch2d.active = false;
    if (!S().positions.empty()) {
        g_batch_flushes++;
        DrawScratch(GL_TRIANGLES, g_batch2d.textured);
    }
    S().positions.clear();
    S().uvs.clear();
    S().colors.clear();
}

void ExecDraw2DCore(Primitive primitive, std::span<const Vertex2D> vertices, const TextureBinding &binding,
                    const DrawState &state) {
    if (!S().ready || vertices.empty()) {
        S().skipped_other++;
        return;
    }
    const bool lines = primitive == Primitive::Lines || primitive == Primitive::LineStrip;
    const bool joins = g_batching2d && !lines && g_batch2d.active && g_batch2d.target == S().target &&
                       g_batch2d.binding == binding && g_batch2d.state == state;
    const uint64_t d2b_t0 = ProfNow();
    float u_scale = 1.0f, v_scale = 1.0f, u_offset = 0.0f;
    bool  textured = false;
    if (joins) {
        textured = g_batch2d.textured;
        u_scale = g_batch2d.u_scale;
        u_offset = g_batch2d.u_offset;
        v_scale = g_batch2d.v_scale;
        g_batched_draws++;
    } else {
        Flush2D();
        OpenFrameIfNeeded();
        if (!BindCurrentTarget()) {
            S().skipped_target++;
            return;
        }
        textured = binding.texture != kNullTexture && BindTexture(binding, u_scale, v_scale);
        u_offset = textured ? g_u_offset : 0.0f;
        if (binding.texture != kNullTexture && !textured) {
            S().skipped_texture++;
            return; // a texture that cannot be shown yet (a render target): skip rather than draw a blank quad
        }
        KeepDepth(state);
        ApplyState(state);
    }
    // Everything but lines goes in as a triangle list, so draws can be joined.
    static thread_local std::vector<uint32_t> order;
    order.clear();
    const size_t count = vertices.size();
    switch (primitive) {
        case Primitive::Triangles:
        case Primitive::Lines:
        case Primitive::LineStrip:
            for (size_t i = 0; i < count; i++) order.push_back(static_cast<uint32_t>(i));
            break;
        case Primitive::Quads:
            for (size_t q = 0; q + 3 < count; q += 4)
                for (uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u}) order.push_back(static_cast<uint32_t>(q) + i);
            break;
        case Primitive::TriangleStrip:
            for (size_t i = 0; i + 2 < count; i++) {
                const uint32_t a = static_cast<uint32_t>(i), b = a + 1, c = a + 2;
                if (i % 2 == 0) { order.push_back(a); order.push_back(b); order.push_back(c); }
                else { order.push_back(b); order.push_back(a); order.push_back(c); }
            }
            break;
        case Primitive::TriangleFan:
            for (size_t i = 1; i + 1 < count; i++) {
                order.push_back(0);
                order.push_back(static_cast<uint32_t>(i));
                order.push_back(static_cast<uint32_t>(i + 1));
            }
            break;
    }
    {
        const size_t n = order.size();
        const size_t base = S().positions.size() / 3;
        S().positions.resize((base + n) * 3);
        S().uvs.resize((base + n) * 2);
        S().colors.resize((base + n) * 4);
        float   *pos = S().positions.data() + base * 3, *uv = S().uvs.data() + base * 2;
        uint8_t *col = S().colors.data() + base * 4;
        const float sx = S().target_sx, sy = S().target_sy;
        const bool  fix_alpha = state.blend && state.alpha.c == 2;
        const int   fix = state.alpha.fix;
        for (size_t k = 0; k < n; k++) {
            const Vertex2D &v = vertices[order[k]];
            pos[0] = v.x * sx;
            pos[1] = v.y * sy;
            pos[2] = 1.0f - v.z; // GS depth 1 near: GL 0 near
            uv[0] = v.u * u_scale + u_offset;
            uv[1] = v.v * v_scale;
            for (int c = 0; c < 3; c++) {
                const int value = textured ? v.color[c] * 2 : v.color[c]; // textured: 0x80 is 1.0
                col[c] = static_cast<uint8_t>(value > 255 ? 255 : value);
            }
            const int alpha = (fix_alpha ? fix : v.color[3]) * 2; // GS alpha 0x80 is 1.0
            col[3] = static_cast<uint8_t>(alpha > 255 ? 255 : alpha);
            pos += 3;
            uv += 2;
            col += 4;
        }
    }
    g_sub_us[5] += ProfNow() - d2b_t0;
    if (lines || !g_batching2d) {
        DrawScratch(primitive == Primitive::Lines ? GL_LINES : primitive == Primitive::LineStrip ? GL_LINE_STRIP : GL_TRIANGLES,
                    textured);
        S().positions.clear();
        S().uvs.clear();
        S().colors.clear();
        return;
    }
    if (!joins) {
        g_batch2d.active = true;
        g_batch2d.target = S().target;
        g_batch2d.binding = binding;
        g_batch2d.state = state;
        g_batch2d.textured = textured;
        g_batch2d.u_scale = u_scale;
        g_batch2d.u_offset = u_offset;
        g_batch2d.v_scale = v_scale;
    }
}
// The sides the current anchor gives a draw: where the centre of its bounds lies (Kazarov's AnchoredSide).
detail::UiSide AnchoredSide(std::span<const Vertex2D> vertices) {
    const UiAnchor &anchor = S().anchor;
    float low_x = INFINITY, low_y = INFINITY, high_x = -INFINITY, high_y = -INFINITY;
    for (const Vertex2D &vertex : vertices) {
        low_x = std::min(low_x, vertex.x);
        low_y = std::min(low_y, vertex.y);
        high_x = std::max(high_x, vertex.x);
        high_y = std::max(high_y, vertex.y);
    }
    const float x = (low_x + high_x) * 0.5f, y = (low_y + high_y) * 0.5f;
    detail::UiSide side;
    side.x = x < anchor.left_until ? -1 : x >= anchor.right_from ? 1 : 0;
    side.y = y < anchor.top_until ? -1 : y >= anchor.bottom_from ? 1 : 0;
    side.scissor = (side.x != 0 || side.y != 0) && anchor.scissor;
    side.max_aspect = anchor.max_aspect;
    return side;
}
// The anchored sides of the 2D draw being run (RunOne, Draw2D).
detail::UiSide g_exec_side{};

// --- Wide: 2D that reaches the frame's sides goes on to the picture's edge (Kazarov's draw.cpp) -------
namespace {

struct Corners {
    float           x[2];
    float           y[2];
    const Vertex2D *at[2][2]; // [right][bottom]
};

// The quad's corners when its four vertices are those of an axis-aligned rectangle.
bool AxisAligned(const Vertex2D *quad, Corners &corners) {
    corners.x[0] = std::min({quad[0].x, quad[1].x, quad[2].x, quad[3].x});
    corners.x[1] = std::max({quad[0].x, quad[1].x, quad[2].x, quad[3].x});
    corners.y[0] = std::min({quad[0].y, quad[1].y, quad[2].y, quad[3].y});
    corners.y[1] = std::max({quad[0].y, quad[1].y, quad[2].y, quad[3].y});
    if (!(corners.x[1] > corners.x[0]) || !(corners.y[1] > corners.y[0])) return false;
    uint32_t seen = 0;
    for (int i = 0; i < 4; i++) {
        const bool on_x = quad[i].x == corners.x[0] || quad[i].x == corners.x[1];
        const bool on_y = quad[i].y == corners.y[0] || quad[i].y == corners.y[1];
        if (!on_x || !on_y) return false;
        const int right = quad[i].x == corners.x[1] ? 1 : 0;
        const int bottom = quad[i].y == corners.y[1] ? 1 : 0;
        corners.at[right][bottom] = &quad[i];
        seen |= 1u << (right + 2 * bottom);
    }
    return seen == 0xF;
}

float Bilerp(float a, float b, float c, float d, float tx, float ty) {
    return (a * (1.0f - tx) + b * tx) * (1.0f - ty) + (c * (1.0f - tx) + d * tx) * ty;
}

// The quad's attributes at (x, y): texture coordinates continue past its edges, colour, fog and depth stop.
Vertex2D Continue(const Corners &q, float x, float y) {
    const float     tx = (x - q.x[0]) / (q.x[1] - q.x[0]);
    const float     ty = (y - q.y[0]) / (q.y[1] - q.y[0]);
    const float     cx = std::clamp(tx, 0.0f, 1.0f), cy = std::clamp(ty, 0.0f, 1.0f);
    const Vertex2D &a = *q.at[0][0], &b = *q.at[1][0], &c = *q.at[0][1], &d = *q.at[1][1];
    Vertex2D        out = {};
    out.x = x;
    out.y = y;
    out.u = Bilerp(a.u, b.u, c.u, d.u, tx, ty);
    out.v = Bilerp(a.v, b.v, c.v, d.v, tx, ty);
    out.z = Bilerp(a.z, b.z, c.z, d.z, cx, cy);
    for (int i = 0; i < 4; i++)
        out.color[i] = static_cast<uint8_t>(std::lround(Bilerp(a.color[i], b.color[i], c.color[i], d.color[i], cx, cy)));
    out.fog = static_cast<uint8_t>(std::lround(Bilerp(a.fog, b.fog, c.fog, d.fog, cx, cy)));
    return out;
}

unsigned long long g_wide_stretched = 0, g_wide_flanked = 0;

} // namespace

void ExecDraw2D(Primitive primitive, std::span<const Vertex2D> vertices, const TextureBinding &binding,
                const DrawState &state) {
    // A HUD piece anchored to a side (UiAnchor) moves out to that side of the wide picture, as far as
    // its anchor's widest aspect allows, and is not stretched or flanked.
    if (g_exec_side.x != 0 && S().ready && g_wide && S().target == kMainTarget) {
        VglTexture *target = Resolve(kMainTarget);
        if (target != nullptr && target->wide) {
            const Place place = PlaceOf(*target);
            const float width = S().config.logical_width;
            float       vis_x = -place.ox / place.sx, vis_w = RegionW(target->info, true) / place.sx;
            if (g_exec_side.max_aspect > 0.0f && S().config.display_aspect > 0.0f) {
                const float widest = width * g_exec_side.max_aspect / S().config.display_aspect;
                if (vis_w > widest) {
                    vis_x += (vis_w - widest) * 0.5f;
                    vis_w = widest;
                }
            }
            float dx = g_exec_side.x < 0 ? vis_x : vis_x + vis_w - width;
            dx = std::round(dx * place.sx) / place.sx;
            static thread_local std::vector<Vertex2D> moved;
            moved.assign(vertices.begin(), vertices.end());
            for (Vertex2D &v : moved) v.x += dx;
            DrawState moved_state = state;
            if (g_exec_side.scissor && moved_state.scissor) moved_state.scissor_rect.x += dx;
            ExecDraw2DCore(primitive, moved, binding, moved_state);
            return;
        }
    }
    const bool quads = primitive == Primitive::Quads || (primitive == Primitive::TriangleStrip && vertices.size() == 4);
    VglTexture *target = (S().ready && g_wide && quads && vertices.size() >= 4) ? Resolve(S().target) : nullptr;
    if (target == nullptr || !target->wide) {
        ExecDraw2DCore(primitive, vertices, binding, state);
        return;
    }
    const Place place = PlaceOf(*target);
    const float left = -place.ox / place.sx, right = (RegionW(target->info, target->wide) - place.ox) / place.sx;
    const float width = static_cast<float>(target->info.width), height = static_cast<float>(target->info.height);
    VglTexture *texture = binding.texture == kNullTexture ? nullptr : Resolve(binding.texture);
    // An image of the frame shows its own sides and untextured spans are solid: both are flanked. A
    // still or backdrop covering the whole frame is stretched to the picture instead. Other frame
    // images (smaller copies that hold only the frame) are left as they are.
    const bool flank = binding.texture == kNullTexture || (texture != nullptr && texture->wide);
    const bool stretch = texture != nullptr && !texture->wide && !texture->info.frame_target;
    static thread_local std::vector<Vertex2D> stretched, flanks;
    stretched.clear();
    flanks.clear();
    bool any_stretched = false;
    for (size_t first = 0; first + 4 <= vertices.size(); first += 4) {
        Corners q;
        if (!AxisAligned(&vertices[first], q)) continue;
        if (stretch && q.x[0] <= 0.0f && q.x[1] >= width && q.y[0] <= 0.0f && q.y[1] >= height) {
            if (!any_stretched) stretched.assign(vertices.begin(), vertices.end());
            any_stretched = true;
            for (int i = 0; i < 4; i++) {
                Vertex2D &v = stretched[first + i];
                v.x = left + (v.x - q.x[0]) / (q.x[1] - q.x[0]) * (right - left);
            }
            continue;
        }
        if (!flank) continue;
        const float xs[4] = {std::min(left, q.x[0]), q.x[0], q.x[1], std::max(right, q.x[1])};
        for (int column : {0, 2}) {
            const bool reaches = column == 0 ? (q.x[0] <= 0.0f && q.x[1] > 0.0f) : (q.x[1] >= width && q.x[0] < width);
            if (!reaches || xs[column] == xs[column + 1]) continue;
            flanks.push_back(Continue(q, xs[column], q.y[0]));
            flanks.push_back(Continue(q, xs[column + 1], q.y[0]));
            flanks.push_back(Continue(q, xs[column + 1], q.y[1]));
            flanks.push_back(Continue(q, xs[column], q.y[1]));
        }
    }
    if (any_stretched) {
        g_wide_stretched++;
        ExecDraw2DCore(primitive, stretched, binding, state);
    } else {
        ExecDraw2DCore(primitive, vertices, binding, state);
    }
    if (!flanks.empty()) {
        g_wide_flanked++;
        // Flanks sample past the frame's edge, where a repeating texture would wrap in its far side.
        TextureBinding clamped = binding;
        clamped.wrap_u = Wrap::Clamp;
        clamped.wrap_v = Wrap::Clamp;
        ExecDraw2DCore(Primitive::Quads, flanks, clamped, state);
    }
}
bool DepthPlanesAvailable() { return false; }
void DrawDepthPlanes2D(const DepthPlanes2D &, std::span<const Vertex2D, 4>, const TextureBinding &, const DrawState &) {}
namespace {

constexpr float kModulate = 255.0f / 128.0f;

// The colour a vertex gets, as Kazarov's mesh.vert / mesh_prog0.vert work it out (fog, clip planes,
// point lights and specular left out), in GS units 0..255 where 128 is 1.0.
void MeshColor(const Vertex3D &v, const MeshConstants &mc, float out[4]) {
    float color[3] = {mc.diffuse[0], mc.diffuse[1], mc.diffuse[2]};
    float alpha = mc.diffuse[3];
    if ((mc.flags & kMeshShadow) == 0) {
        if ((mc.flags & kMeshLit) != 0) {
            const float *m = mc.normal_matrix; // three columns of xyz_
            float n[3];
            for (int r = 0; r < 3; r++) n[r] = m[0 + r] * v.normal[0] + m[4 + r] * v.normal[1] + m[8 + r] * v.normal[2];
            float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
            if (len > 0) for (float &c : n) c /= len;
            float light[3] = {0, 0, 0};
            for (uint32_t i = 0; i < std::min(mc.light_count, 4u); i++) {
                float d = -(n[0] * mc.light_direction[i][0] + n[1] * mc.light_direction[i][1] + n[2] * mc.light_direction[i][2]);
                d = std::max(d, 0.0f);
                for (int c = 0; c < 3; c++) light[c] += d * mc.light_color[i][c];
            }
            for (int c = 0; c < 3; c++) color[c] = mc.ambient[c] * mc.ambient_material[c] + light[c] * mc.diffuse[c];
        }
        if ((mc.flags & kMeshVertexColor) != 0) {
            for (int c = 0; c < 3; c++) color[c] *= v.color[c] * kModulate;
            alpha *= v.color[3] * kModulate;
        }
    }
    // mesh.vert: v_color = clamp(c / kModulate, 0, 1), so in 0..255 units c / kModulate * 255 = c * 128.
    for (int c = 0; c < 3; c++) out[c] = std::clamp(color[c] / kModulate, 0.0f, 1.0f) * 255.0f;
    out[3] = std::clamp(alpha / kModulate, 0.0f, 1.0f) * 255.0f;
}

void Prog0Color(const Vertex3D &v, const Prog0Constants &p0, uint32_t face, float out[4]) {
    const float *D = p0.diffuse;
    float        color[4];
    const bool   unlit = (p0.flags & kProg0Unlit) != 0 || (face & 0x200u) != 0;
    if (unlit) {
        for (int c = 0; c < 4; c++) color[c] = std::min(p0.object_color[c] * D[c], 255.0f);
    } else {
        const float *W = p0.model_world; // columns
        for (int c = 0; c < 4; c++) color[c] = p0.ambient[c] * D[c];
        for (int l = 0; l < 4; l++) {
            float lw[3] = {p0.light_direction[0][l], p0.light_direction[1][l], p0.light_direction[2][l]};
            float L[3];
            for (int k = 0; k < 3; k++) L[k] = lw[0] * W[k * 4 + 0] + lw[1] * W[k * 4 + 1] + lw[2] * W[k * 4 + 2];
            float len = std::sqrt(L[0] * L[0] + L[1] * L[1] + L[2] * L[2]);
            if (len > 0) for (float &c : L) c /= len;
            float s = std::max(0.0f, L[0] * v.normal[0] + L[1] * v.normal[1] + L[2] * v.normal[2]);
            for (int c = 0; c < 4; c++) color[c] += p0.light_color[l][c] * D[c] * s;
        }
        for (float &c : color) c = std::min(c, 255.0f);
    }
    if ((face & 0x100u) != 0) {
        for (int c = 0; c < 4; c++) {
            float vc = v.color[c] / 255.0f * kModulate;
            color[c] = std::min(color[c] * vc, 255.0f);
        }
    }
    for (int c = 0; c < 4; c++) out[c] = std::clamp(color[c], 0.0f, 255.0f);
}

// A mesh draw: the mvp (Vulkan clip space, y down, reverse z) adjusted for GL and the target
// convention used here (targets y up, so Vulkan's y down lands as is; depth stored as 1 - z).
// --- The mesh shader: mesh.vert / mesh_prog0.vert's colour maths on the GPU --------------------------

const char *kMeshVertexCg = R"(
void main(float3 position, float3 normal, float2 texcoord, float4 color,
#if SKINNED
          float4 skin_weight, float4 skin_bone, uniform float4 bones[96],
#endif
          uniform float4 params2, uniform float4 w0, uniform float4 w1, uniform float4 fogp,
          uniform float4 cp0, uniform float4 cp1, uniform float4 params3,
          uniform float4 s0, uniform float4 s1, uniform float4 s2, uniform float4 s3,
          uniform float4 m0, uniform float4 m1, uniform float4 m2, uniform float4 m3,
          uniform float4 n0, uniform float4 n1, uniform float4 n2,
          uniform float4 l0, uniform float4 l1, uniform float4 l2, uniform float4 l3,
          uniform float4 c0, uniform float4 c1, uniform float4 c2, uniform float4 c3,
          uniform float4 base, uniform float4 unlit, uniform float4 params,
          float4 out gl_Position : POSITION, float4 out vcolor : COLOR, float2 out vtex : TEXCOORD0,
          float out vfog : TEXCOORD1, float3 out vclip : TEXCOORD2)
{
#if SKINNED
    float3 P = float3(0.0, 0.0, 0.0);
    float3 N = float3(0.0, 0.0, 0.0);
    for (int i = 0; i < 4; i++) {
        float w = skin_weight[i];
        int b = (int)min(skin_bone[i], 31.0) * 3;
        float4 r0 = bones[b];
        float4 r1 = bones[b + 1];
        float4 r2 = bones[b + 2];
        float4 pw = float4(position * w, w);
        P += float3(dot(r0, pw), dot(r1, pw), dot(r2, pw));
        float3 nw = normal * w;
        float3 k0 = float3(r0.x, r1.x, r2.x);
        float3 k1 = float3(r0.y, r1.y, r2.y);
        float3 k2 = float3(r0.z, r1.z, r2.z);
        N += k0 * nw.x + k1 * nw.y + (i == 3 ? k1 : k2) * nw.z; // retail reads column 1 for influence 3
    }
    position = P;
    normal = N;
#endif
    gl_Position = m0 * position.x + m1 * position.y + m2 * position.z + m3;
    gl_Position.z += params3.w * gl_Position.w; // shadow volumes: pushed back past the ground they end on
    float4 c = unlit;
    if (params.x > 0.5) {
        float3 n = n0.xyz * normal.x + n1.xyz * normal.y + n2.xyz * normal.z;
        float len = length(n);
        if (params2.x > 0.5 && len > 0.0) n = n / len;
        c = base;
        c += c0 * max(dot(n, l0.xyz), 0.0);
        c += c1 * max(dot(n, l1.xyz), 0.0);
        c += c2 * max(dot(n, l2.xyz), 0.0);
        c += c3 * max(dot(n, l3.xyz), 0.0);
        c = min(c, params.w);
    }
    if (params.y > 0.5) {
        c = min(c * color * 1.9921875, params.w);
    }
    vcolor = clamp(c * params.z, 0.0, 1.0);
    // GS fog, as mesh.vert: F = clamp(fog0 + fog1 / w, fog2, fog3), 255 none; params2.z switches it on.
    vfog = 1.0;
    if (params2.z > 0.5) {
        float w = gl_Position.w;
        float f = fogp.y == 0.0 ? min(max(fogp.x, fogp.z), fogp.w)
                                : (w <= 0.0 ? 0.0 : min(max(fogp.x + fogp.y / w, fogp.z), fogp.w));
        vfog = f / 255.0;
    }
    float4 p1 = float4(position, 1.0);
    // kMeshClip0/1: kept where dot(plane, (p, 1)) >= 0, as gl_ClipDistance in mesh.vert.
    vclip = float3(params3.x > 0.5 ? dot(cp0, p1) : 1.0, params3.y > 0.5 ? dot(cp1, p1) : 1.0, 1.0);
    if (params3.z > 0.5) {
        // kProg0Scissor: inside the six planes of clip_or_view's clip space.
        float4 k = s0 * position.x + s1 * position.y + s2 * position.z + s3;
        vclip.z = min(min(min(k.w - k.x, k.w + k.x), min(k.w - k.y, k.w + k.y)), min(k.w - k.z, k.w + k.z));
    }
    if (params2.y > 1.5) {
        vtex = gl_Position.xy / gl_Position.w * 0.5 + 0.5 + texcoord; // kMeshScreenUv
    } else if (params2.y > 0.5) {
        vtex = float2(dot(w0, p1), dot(w1, p1)); // kMeshWorldUv
    } else {
        vtex = texcoord;
    }
}
)";

const char *kMeshFragmentCg = R"(
float4 main(float4 vcolor : COLOR, float2 vtex : TEXCOORD0, float vfog : TEXCOORD1, float3 vclip : TEXCOORD2,
            uniform sampler2D tex,
            uniform float4 fparams, uniform float4 fogcol) : COLOR
{
#if DISCARDS
    if (vclip.x < 0.0 || vclip.y < 0.0 || vclip.z < 0.0) discard;
#endif
    float4 c;
    if (fparams.x > 0.5) {
        float4 t = tex2D(tex, vtex);
        c = float4(t.rgb * vcolor.rgb * 1.9921875, t.a * vcolor.a * 1.9921875);
    } else {
        c = float4(vcolor.rgb, vcolor.a * 1.9921875);
    }
#if DISCARDS
    float f = fparams.y;
    float a = c.a;
    float r = fparams.z;
    if (f > 0.5) {
        bool keep = true;
        if (f < 1.5) keep = false;                  // never
        else if (f < 2.5) keep = true;              // always
        else if (f < 3.5) keep = a < r;
        else if (f < 4.5) keep = a <= r;
        else if (f < 5.5) keep = abs(a - r) < 0.004;
        else if (f < 6.5) keep = a >= r;
        else if (f < 7.5) keep = a > r;
        else keep = abs(a - r) >= 0.004;
        if (!keep) discard;
    }
#endif
    c.rgb = lerp(fogcol.rgb, c.rgb, vfog);
    return c;
}
)";

struct MeshProgram {
    GLuint program = 0;
    GLint  m[4], n[3], l[4], c[4], base, unlit, params, params2, fparams, tex, bones, w0, w1, fogp, fogcol, cp0, cp1, params3, s[4];
    bool   tried = false;
};
// Plain and skinned, each with and without the fragment discards (clip planes, alpha test): a shader
// that can discard stops the GPU from skipping hidden pixels, so draws that need neither use the other.
MeshProgram g_mesh_programs[4]; // [skinned + 2 * no_discards]
const Prog0Palette *g_palette = nullptr; // the palette of the mesh draw being run

bool MeshProgramReady(bool skinned = false, bool discards = true) {
    MeshProgram &p = g_mesh_programs[(skinned ? 1 : 0) + (discards ? 0 : 2)];
    if (p.tried) return p.program != 0;
    p.tried = true;
    auto compile = [](GLenum type, const char *source) -> GLuint {
        GLuint shader = glCreateShader(type);
        glShaderSource(shader, 1, &source, nullptr);
        glCompileShader(shader);
        GLint ok = 0;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[1024] = {};
            glGetShaderInfoLog(shader, sizeof log - 1, nullptr, log);
            std::fprintf(stderr, "gfx: mesh %s shader failed to compile: %s\n", type == GL_CG_VERTEX_SHADER_EXT ? "vertex" : "fragment", log);
            return 0;
        }
        return shader;
    };
    std::string vertex_source = std::string(skinned ? "#define SKINNED 1\n" : "#define SKINNED 0\n") + kMeshVertexCg;
    GLuint vs = compile(GL_CG_VERTEX_SHADER_EXT, vertex_source.c_str());
    std::string fragment_source = std::string(discards ? "#define DISCARDS 1\n" : "#define DISCARDS 0\n") + kMeshFragmentCg;
    GLuint fs = compile(GL_CG_FRAGMENT_SHADER_EXT, fragment_source.c_str());
    if (!vs || !fs) return false;
    p.program = glCreateProgram();
    glAttachShader(p.program, vs);
    glAttachShader(p.program, fs);
    glBindAttribLocation(p.program, 0, "position");
    glBindAttribLocation(p.program, 1, "normal");
    glBindAttribLocation(p.program, 2, "texcoord");
    glBindAttribLocation(p.program, 3, "color");
    if (skinned) {
        glBindAttribLocation(p.program, 4, "skin_weight");
        glBindAttribLocation(p.program, 5, "skin_bone");
    }
    glLinkProgram(p.program);
    char name[8];
    for (int i = 0; i < 4; i++) {
        std::snprintf(name, sizeof name, "m%d", i); p.m[i] = glGetUniformLocation(p.program, name);
        std::snprintf(name, sizeof name, "l%d", i); p.l[i] = glGetUniformLocation(p.program, name);
        std::snprintf(name, sizeof name, "c%d", i); p.c[i] = glGetUniformLocation(p.program, name);
        if (i < 3) { std::snprintf(name, sizeof name, "n%d", i); p.n[i] = glGetUniformLocation(p.program, name); }
    }
    p.base = glGetUniformLocation(p.program, "base");
    p.unlit = glGetUniformLocation(p.program, "unlit");
    p.params = glGetUniformLocation(p.program, "params");
    p.fparams = glGetUniformLocation(p.program, "fparams");
    p.params2 = glGetUniformLocation(p.program, "params2");
    p.w0 = glGetUniformLocation(p.program, "w0");
    p.w1 = glGetUniformLocation(p.program, "w1");
    p.fogp = glGetUniformLocation(p.program, "fogp");
    p.cp0 = glGetUniformLocation(p.program, "cp0");
    p.cp1 = glGetUniformLocation(p.program, "cp1");
    p.params3 = glGetUniformLocation(p.program, "params3");
    for (int i = 0; i < 4; i++) {
        char sname[4] = {'s', static_cast<char>('0' + i), 0, 0};
        p.s[i] = glGetUniformLocation(p.program, sname);
    }
    p.fogcol = glGetUniformLocation(p.program, "fogcol");
    p.bones = skinned ? glGetUniformLocation(p.program, "bones") : -1;
    p.tex = glGetUniformLocation(p.program, "tex");
    std::fprintf(stderr, "gfx: mesh shader%s%s ready (program %u, m0 %d base %d fparams %d)\n", skinned ? " (skinned)" : "",
                 discards ? "" : " (no discards)", p.program, p.m[0], p.base, p.fparams);
    return true;
}

// Draws a mesh with the shader; vertices is the expanded (unindexed) list, or a VBO when vbo != 0.
void DrawMeshGpu(const Vertex3D *vertices, size_t count, GLuint vbo, const float projection[16], const MeshConstants &mc,
                 const Prog0Constants *p0, uint32_t face, bool textured, const DrawState &state, bool skinned = false,
                 GLuint ibo = 0, uint32_t first_index = 0, const uint32_t *client_indices = nullptr) {
    const uint64_t u_t0 = ProfNow();
    const bool clips = (p0 == nullptr && (mc.flags & (kMeshClip0 | kMeshClip1)) != 0) ||
                       (p0 != nullptr && (p0->flags & kProg0Scissor) != 0) || (mc.flags & (kMeshClip0 | kMeshClip1)) != 0;
    const bool alpha_test = state.alpha_test && state.alpha_func != AlphaFunc::Always &&
                            !(state.alpha_func == AlphaFunc::GEqual && state.alpha_ref == 0);
    const bool discards = clips || alpha_test || !MeshProgramReady(skinned, false);
    (discards ? g_draws_discard : g_draws_plain)++;
    MeshProgram &p = g_mesh_programs[(skinned ? 1 : 0) + (discards ? 0 : 2)];
    if (g_cur_program != p.program) { glUseProgram(p.program); g_cur_program = p.program; }
    float params2[4] = {p0 == nullptr ? 1.0f : 0.0f, 0, 0, 0}; // normalise normals (mesh.vert), not prog0's
    if (p0 == nullptr && (mc.flags & kMeshWorldUv) != 0) {
        params2[1] = 1.0f;
        glUniform4fv(p.w0, 1, mc.world_uv[0]);
        glUniform4fv(p.w1, 1, mc.world_uv[1]);
    } else if (p0 == nullptr && (mc.flags & kMeshScreenUv) != 0) {
        params2[1] = 2.0f;
    }
    if (p0 == nullptr && state.fog && (mc.flags & kMeshFog) != 0) {
        params2[2] = 1.0f;
        glUniform4fv(p.fogp, 1, mc.fog);
        float color[4] = {state.fog_color[0] / 255.0f, state.fog_color[1] / 255.0f, state.fog_color[2] / 255.0f, 1};
        glUniform4fv(p.fogcol, 1, color);
    }
    glUniform4fv(p.params2, 1, params2);
    {
        float params3[4] = {(mc.flags & kMeshClip0) ? 1.0f : 0.0f, (mc.flags & kMeshClip1) ? 1.0f : 0.0f,
                            p0 != nullptr && (p0->flags & kProg0Scissor) != 0 ? 1.0f : 0.0f,
                            state.stencil_test && state.color_write_mask == 0 ? kVolumeOffsets[g_volume_offset] : 0.0f};
        if (params3[2] > 0.5f)
            for (int i = 0; i < 4; i++) glUniform4fv(p.s[i], 1, p0->clip_or_view + i * 4);
        glUniform4fv(p.params3, 1, params3);
        if (params3[0] > 0.5f) glUniform4fv(p.cp0, 1, mc.clip_plane[0]);
        if (params3[1] > 0.5f) glUniform4fv(p.cp1, 1, mc.clip_plane[1]);
    }
    if (skinned) {
        static Prog0Palette identity = [] {
            Prog0Palette palette = {};
            for (auto &bone : palette.bones)
                for (int row = 0; row < 3; row++) bone[row][row] = 1.0f;
            return palette;
        }();
        const Prog0Palette *palette = g_palette != nullptr ? g_palette : &identity;
        glUniform4fv(p.bones, kProg0Bones * 3, &palette->bones[0][0][0]);
    }
    for (int i = 0; i < 4; i++) glUniform4fv(p.m[i], 1, projection + i * 4);
    float zero[4] = {0, 0, 0, 0};
    float params[4] = {0, 0, 0, 0}; // lit, vertex colour, output scale, cap
    if (p0 == nullptr) {
        for (int i = 0; i < 3; i++) {
            float column[4] = {mc.normal_matrix[i * 4], mc.normal_matrix[i * 4 + 1], mc.normal_matrix[i * 4 + 2], 0};
            glUniform4fv(p.n[i], 1, column);
        }
        const bool shadow = (mc.flags & kMeshShadow) != 0;
        const bool lit = !shadow && (mc.flags & kMeshLit) != 0;
        for (int i = 0; i < 4; i++) {
            const bool on = lit && static_cast<uint32_t>(i) < mc.light_count;
            float dir[4] = {-mc.light_direction[i][0], -mc.light_direction[i][1], -mc.light_direction[i][2], 0};
            float col[4] = {mc.light_color[i][0] * mc.diffuse[0], mc.light_color[i][1] * mc.diffuse[1],
                            mc.light_color[i][2] * mc.diffuse[2], 0};
            glUniform4fv(p.l[i], 1, dir);
            glUniform4fv(p.c[i], 1, on ? col : zero);
        }
        float base[4] = {mc.ambient[0] * mc.ambient_material[0], mc.ambient[1] * mc.ambient_material[1],
                         mc.ambient[2] * mc.ambient_material[2], mc.diffuse[3]};
        glUniform4fv(p.base, 1, base);
        glUniform4fv(p.unlit, 1, mc.diffuse);
        params[0] = lit ? 1.0f : 0.0f;
        params[1] = !shadow && (mc.flags & kMeshVertexColor) != 0 ? 1.0f : 0.0f;
        params[2] = 1.0f / kModulate;
        params[3] = 1.0e30f;
    } else {
        // prog0: lights into model space here, once per draw; normals are used as they are.
        static const float identity[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
        for (int i = 0; i < 3; i++) glUniform4fv(p.n[i], 1, identity[i]);
        const float *W = p0->model_world;
        const float *D = p0->diffuse;
        const bool   unlit = (p0->flags & kProg0Unlit) != 0 || (face & 0x200u) != 0;
        for (int l = 0; l < 4; l++) {
            float lw[3] = {p0->light_direction[0][l], p0->light_direction[1][l], p0->light_direction[2][l]};
            float L[4] = {0, 0, 0, 0};
            for (int k = 0; k < 3; k++) L[k] = lw[0] * W[k * 4 + 0] + lw[1] * W[k * 4 + 1] + lw[2] * W[k * 4 + 2];
            float len = std::sqrt(L[0] * L[0] + L[1] * L[1] + L[2] * L[2]);
            if (len > 0) for (int k = 0; k < 3; k++) L[k] /= len;
            float col[4];
            for (int c = 0; c < 4; c++) col[c] = p0->light_color[l][c] * D[c];
            glUniform4fv(p.l[l], 1, L);
            glUniform4fv(p.c[l], 1, col);
        }
        float base[4], flat[4];
        for (int c = 0; c < 4; c++) {
            base[c] = p0->ambient[c] * D[c];
            flat[c] = std::min(p0->object_color[c] * D[c], 255.0f);
        }
        glUniform4fv(p.base, 1, base);
        glUniform4fv(p.unlit, 1, flat);
        params[0] = unlit ? 0.0f : 1.0f;
        params[1] = (face & 0x100u) != 0 ? 1.0f : 0.0f;
        params[2] = 1.0f / 255.0f;
        params[3] = 255.0f;
    }
    glUniform4fv(p.params, 1, params);
    static constexpr float kFuncCode[] = {1, 2, 3, 4, 5, 6, 7, 8}; // AlphaFunc order, as kFuncs
    float fparams[4] = {textured ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f};
    if (state.alpha_test && state.alpha_func != AlphaFunc::Always) {
        fparams[1] = kFuncCode[static_cast<int>(state.alpha_func)];
        fparams[2] = state.alpha_ref / 128.0f;
    }
    glUniform4fv(p.fparams, 1, fparams);
    glDisable(GL_ALPHA_TEST);
    const auto *base_pointer = reinterpret_cast<const uint8_t *>(vbo ? nullptr : vertices);
    const GLsizei stride = static_cast<GLsizei>(sizeof(Vertex3D) * (skinned ? 2 : 1));
    if (vbo) glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, base_pointer + offsetof(Vertex3D, position));
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, base_pointer + offsetof(Vertex3D, normal));
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, stride, base_pointer + offsetof(Vertex3D, uv));
    glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, base_pointer + offsetof(Vertex3D, color));
    if (skinned) {
        glEnableVertexAttribArray(4);
        glEnableVertexAttribArray(5);
        glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, stride, base_pointer + sizeof(Vertex3D) + offsetof(Prog0Skin, weight));
        glVertexAttribPointer(5, 4, GL_UNSIGNED_BYTE, GL_FALSE, stride, base_pointer + sizeof(Vertex3D) + offsetof(Prog0Skin, bone));
    }
    const uint64_t dr_t0 = ProfNow();
    g_sub_us[2] += dr_t0 - u_t0;
    if (ibo != 0) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
        glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(count), GL_UNSIGNED_INT,
                       reinterpret_cast<const void *>(static_cast<uintptr_t>(first_index) * 4));
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    } else if (client_indices != nullptr) {
        glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(count), GL_UNSIGNED_INT, client_indices);
    } else {
        glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(count));
    }
    const uint64_t tl_t0 = ProfNow();
    g_sub_us[3] += tl_t0 - dr_t0;
    {
        // How the draw calls' time is spread: a steady cost each, or a few calls that wait (the GPU
        // behind, its command buffers full).
        const uint64_t took = tl_t0 - dr_t0;
        const int      bucket = took < 20 ? 0 : took < 50 ? 1 : took < 200 ? 2 : 3;
        g_drawcall_n[bucket]++;
        g_drawcall_us[bucket] += took;
        g_drawcall_tris[bucket] += count / 3;
    }
    if (skinned) {
        glDisableVertexAttribArray(4);
        glDisableVertexAttribArray(5);
    }
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glDisableVertexAttribArray(2);
    glDisableVertexAttribArray(3);
    if (vbo) glBindBuffer(GL_ARRAY_BUFFER, 0);
    g_sub_us[4] += ProfNow() - tl_t0;
    S().draws_this_frame++;
}

uint64_t HashBytes(uint64_t h, const void *data, size_t size) {
    const auto *bytes = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < size; i++) h = (h ^ bytes[i]) * 1099511628211ull;
    return h;
}

// What a mesh draw's colours depend on (not the mvp, which moves with the camera).
uint64_t ColorKey(const MeshConstants &mc, const Prog0Constants *p0, uint32_t face, bool textured) {
    uint64_t h = 1469598103934665603ull;
    h = HashBytes(h, mc.normal_matrix, sizeof mc.normal_matrix);
    h = HashBytes(h, mc.light_direction, sizeof mc.light_direction + sizeof mc.light_color + sizeof mc.ambient +
                                             sizeof mc.diffuse + sizeof mc.ambient_material);
    h = HashBytes(h, &mc.flags, sizeof mc.flags + sizeof mc.light_count);
    if (p0 != nullptr) {
        h = HashBytes(h, p0->model_world, sizeof p0->model_world);
        h = HashBytes(h, p0->light_direction, sizeof p0->light_direction + sizeof p0->light_color + sizeof p0->ambient +
                                                  sizeof p0->object_color);
        h = HashBytes(h, p0->diffuse, sizeof p0->diffuse);
        h = HashBytes(h, &p0->flags, sizeof p0->flags);
        h = HashBytes(h, &face, sizeof face);
    }
    h = HashBytes(h, &textured, sizeof textured);
    return h | 1;
}

// A mesh handle's GPU buffers for the draw being run (ExecMeshHandle), or none.
struct ElementSource {
    GLuint vbo, ibo;
};
const ElementSource *g_elements = nullptr;

void ExecMesh(const Vertex3D *vertices, size_t vertex_count, const uint32_t *indices, uint32_t first, uint32_t count,
              const MeshConstants &mc, const Prog0Constants *p0, const TextureBinding &binding, const DrawState &state,
              VglState::MeshRange *range = nullptr) {
    if (!S().ready || count == 0 || !BindCurrentTarget()) {
        return;
    }
    const bool skinned = p0 != nullptr && (p0->flags & kProg0Skinned) != 0;
    if (skinned && !MeshProgramReady(true)) {
        S().skinned_skipped++;
        return;
    }
    KeepDepth(state);
    float u_scale = 1.0f, v_scale = 1.0f;
    const uint64_t bt_t0 = ProfNow();
    bool  textured = binding.texture != kNullTexture && BindTexture(binding, u_scale, v_scale);
    const uint64_t as_t0 = ProfNow();
    g_sub_us[0] += as_t0 - bt_t0;
    if (binding.texture != kNullTexture && !textured) {
        S().skipped_texture++;
        return;
    }
    ApplyState(state);
    g_sub_us[1] += ProfNow() - as_t0;
    float projection[16];
    std::memcpy(projection, mc.mvp, sizeof projection);
    for (int c = 0; c < 4; c++) projection[c * 4 + 2] = mc.mvp[c * 4 + 3] - 2.0f * mc.mvp[c * 4 + 2];
    if (g_elements != nullptr && (skinned || MeshProgramReady())) {
        DrawMeshGpu(nullptr, count, g_elements->vbo, projection, mc, p0, state.prog0_face, textured, state, skinned,
                    g_elements->ibo, first);
        if (p0 != nullptr) S().prog0_draws++; else S().mesh_draws++;
        return;
    }
    if (range == nullptr && indices != nullptr && (skinned || MeshProgramReady())) {
        // One-off mesh data: let the GPU index it straight from the arrays.
        uint32_t limit = static_cast<uint32_t>(skinned ? vertex_count / 2 : vertex_count);
        bool ok = limit > 0;
        const uint64_t chk = ProfNow();
        for (uint32_t i = first; ok && i < first + count; i++) ok = indices[i] < limit;
        S().prof_mesh_cpu_us += ProfNow() - chk;
        if (ok) {
            // count indices (not the vertex count: that dropped part of every one-off mesh, v54-v85).
            DrawMeshGpu(vertices, count, 0, projection, mc, p0, state.prog0_face, textured, state, skinned, 0, 0,
                        indices + first);
            if (p0 != nullptr) S().prog0_draws++; else S().mesh_draws++;
            return;
        }
    }
    if (skinned || MeshProgramReady()) {
        const uint64_t gpu_start = sceKernelGetProcessTimeWide();
        GLuint vbo = 0;
        const Vertex3D *expanded = nullptr;
        size_t expanded_count = 0;
        static std::vector<Vertex3D> scratch;
        std::vector<Vertex3D> *list = range != nullptr ? &range->expanded : &scratch;
        if (range == nullptr || (list->empty() && range->vbo == 0)) {
            list->clear();
            list->reserve(count);
            for (uint32_t i = first; i < first + count; i++) {
                const uint32_t index = indices != nullptr ? indices[i] : i;
                if (skinned) {
                    // Pairs: the vertex, then its skin.
                    if (index * 2 + 1 < vertex_count) {
                        list->push_back(vertices[index * 2]);
                        list->push_back(vertices[index * 2 + 1]);
                    }
                } else if (index < vertex_count) {
                    list->push_back(vertices[index]);
                }
            }
            S().prof_mesh_vertices += count;
        }
        if (range != nullptr) {
            if (range->vbo == 0 && !list->empty()) {
                glGenBuffers(1, &range->vbo);
                glBindBuffer(GL_ARRAY_BUFFER, range->vbo);
                glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizei>(list->size() * sizeof(Vertex3D)), list->data(),
                             GL_STATIC_DRAW);
                glBindBuffer(GL_ARRAY_BUFFER, 0);
                range->color_key = list->size() / (skinned ? 2 : 1); // vertex count, kept for drawing
                list->clear();
                list->shrink_to_fit();
            }
            vbo = range->vbo;
            expanded_count = static_cast<size_t>(range->color_key);
        } else {
            expanded = list->data();
            expanded_count = list->size() / (skinned ? 2 : 1);
        }
        S().prof_mesh_cpu_us += sceKernelGetProcessTimeWide() - gpu_start;
        DrawMeshGpu(expanded, expanded_count, vbo, projection, mc, p0, state.prog0_face, textured, state, skinned);
        if (p0 != nullptr) S().prog0_draws++; else S().mesh_draws++;
        return;
    }
    const uint64_t cpu_start = sceKernelGetProcessTimeWide();
    std::vector<float>   *positions = &S().positions, *uvs = &S().uvs;
    std::vector<uint8_t> *colors = &S().colors;
    bool build_geometry = true, build_colors = true;
    uint64_t key = 0;
    if (range != nullptr) {
        positions = &range->positions;
        uvs = &range->uvs;
        colors = &range->colors;
        build_geometry = positions->empty();
        key = ColorKey(mc, p0, state.prog0_face, textured);
        build_colors = build_geometry || range->color_key != key;
        if (build_colors) S().prof_color_misses++; else S().prof_color_hits++;
    }
    if (build_geometry) {
        positions->clear();
        uvs->clear();
        positions->reserve(count * 3);
        uvs->reserve(count * 2);
    }
    if (build_colors) {
        colors->clear();
        colors->reserve(count * 4);
        S().prof_mesh_vertices += count;
    }
    if (build_geometry || build_colors) {
        for (uint32_t i = first; i < first + count; i++) {
            const uint32_t index = indices != nullptr ? indices[i] : i;
            if (index >= vertex_count) continue;
            const Vertex3D &v = vertices[index];
            if (build_geometry) {
                positions->insert(positions->end(), {v.position[0], v.position[1], v.position[2]});
                uvs->insert(uvs->end(), {v.uv[0], v.uv[1]});
            }
            if (build_colors) {
                float color[4];
                if (p0 != nullptr) Prog0Color(v, *p0, state.prog0_face, color);
                else MeshColor(v, mc, color);
                for (int c = 0; c < 4; c++) {
                    // Textured: the GS modulates by colour / 128.
                    float value = textured || c == 3 ? color[c] * 2.0f : color[c];
                    colors->push_back(static_cast<uint8_t>(std::min(value, 255.0f)));
                }
            }
        }
    }
    if (range != nullptr) range->color_key = key;
    S().prof_mesh_cpu_us += sceKernelGetProcessTimeWide() - cpu_start;
    glMatrixMode(GL_PROJECTION);
    glPushMatrix();
    glLoadMatrixf(projection);
    glMatrixMode(GL_MODELVIEW);
    DrawArrays(GL_TRIANGLES, textured, positions->data(), uvs->data(), colors->data(), positions->size() / 3);
    glMatrixMode(GL_PROJECTION);
    glPopMatrix();
    glMatrixMode(GL_MODELVIEW);
    if (p0 != nullptr) S().prog0_draws++; else S().mesh_draws++;
}

void ExecMeshHandle(MeshHandle mesh, uint32_t first, uint32_t count, const MeshConstants &mc, const Prog0Constants *p0,
                    const TextureBinding &binding, const DrawState &state) {
    auto found = S().meshes.find(mesh);
    if (found == S().meshes.end()) {
        return;
    }
    auto &data = found->second;
    if (first + count > data.indices.size()) {
        count = data.indices.size() > first ? static_cast<uint32_t>(data.indices.size() - first) : 0;
    }
    const bool skinned = p0 != nullptr && (p0->flags & kProg0Skinned) != 0;
    if (count > 0 && MeshProgramReady(skinned)) {
        // The whole mesh goes to the GPU once (again when its vertices change); draws are index ranges.
        const GLsizei vertex_bytes = static_cast<GLsizei>(data.vertices.size() * sizeof(Vertex3D));
        if (data.vbo == 0) {
            g_new_vbo_n++;
            glGenBuffers(1, &data.vbo);
            glBindBuffer(GL_ARRAY_BUFFER, data.vbo);
            glBufferData(GL_ARRAY_BUFFER, vertex_bytes, data.vertices.data(), GL_DYNAMIC_DRAW);
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            glGenBuffers(1, &data.ibo);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, data.ibo);
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizei>(data.indices.size() * 4), data.indices.data(),
                         GL_STATIC_DRAW);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
            data.vertices_dirty = false;
        } else if (data.vertices_dirty) {
            glBindBuffer(GL_ARRAY_BUFFER, data.vbo);
            glBufferSubData(GL_ARRAY_BUFFER, 0, vertex_bytes, data.vertices.data());
            g_upload_bytes += vertex_bytes; g_upload_n++;
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            data.vertices_dirty = false;
        }
        const ElementSource source{data.vbo, data.ibo};
        g_elements = &source;
        ExecMesh(data.vertices.data(), data.vertices.size(), data.indices.data(), first, count, mc, p0, binding, state);
        g_elements = nullptr;
        return;
    }
    auto &range = found->second.ranges[static_cast<uint64_t>(first) << 32 | count];
    ExecMesh(data.vertices.data(), data.vertices.size(), data.indices.data(), first, count, mc, p0, binding, state,
             &range);
}

} // namespace

// --- Targets and spaces ----------------------------------------------------------------------------

float LogicalWidth() { return S().config.logical_width; }
float LogicalHeight() { return S().config.logical_height; }
LogicalRect LogicalFrame() { return {0.0f, 0.0f, S().config.logical_width, S().config.logical_height}; }
LogicalRect LogicalFrame(TextureHandle) { return LogicalFrame(); }

// Whether this tick needs its shadow volumes: shadows on, and its picture drawn.
bool          VitaTickShown() { return g_shadows_on && (!g_worker_on || g_tick_shown); }
// Whether this tick's picture will be drawn at all (its recording is dropped otherwise).
bool          VitaTickDrawn() { return !g_worker_on || g_tick_shown; }
bool          VitaPerfMode() { return g_perf_mode; }
// Whether this tick's draws are thrown away (its picture is not drawn): callers can skip preparing them.
bool          VitaDropDraws() { return g_drop_recording; }
int           VitaShadowBudget() { return g_shadow_budget; }
void          SetRenderTarget(TextureHandle target) { g_api_target = target; }
TextureHandle CurrentRenderTarget() { return g_api_target; }

// The target's own pixels: an image of the frame holds the frame in the middle of a wider picture.
LogicalMapping GetLogicalMapping(TextureHandle target) {
    auto info = GetTextureInfo(target);
    if (!info) {
        float scale = S().render_scale;
        return {scale, scale, 0.0f, 0.0f, 0u, 0u};
    }
    const Place place = PlaceOf(*info, WideInfo(*info));
    return {place.sx, place.sy, place.ox, 0.0f, info->pixel_width, info->pixel_height};
}

bool CanCopyMainDepth(TextureHandle) { return false; }
bool CopyMainDepthToTarget(const LogicalRect &) { return false; }
LogicalMapping GetUiMapping(TextureHandle target) { return GetLogicalMapping(target); }
void     SetUiAnchor(const UiAnchor &anchor) { S().anchor = anchor; }
UiAnchor CurrentUiAnchor() { return S().anchor; }
// Wide: an image of the frame shows all its picture; 4:3 and everything else, the logical frame.
LogicalRect VisibleLogicalRect(TextureHandle target) {
    if (!g_wide) return LogicalFrame();
    auto info = GetTextureInfo(target);
    if (!info || !WideInfo(*info)) return LogicalFrame();
    const Place place = PlaceOf(*info, true);
    return {-place.ox / place.sx, 0.0f, RegionW(*info, true) / place.sx, S().config.logical_height};
}

void ExecClear(bool clear_color, const uint8_t color[4], bool clear_depth, float depth, const LogicalRect *rect) {
    if (!S().ready) {
        return;
    }
    OpenFrameIfNeeded();
    if (!BindCurrentTarget()) {
        return;
    }
    if (rect != nullptr && std::isfinite(rect->w) && std::isfinite(rect->h)) {
        ScissorLogical(*rect, true);
    } else {
        glDisable(GL_SCISSOR_TEST);
    }
    GLbitfield bits = 0;
    if (clear_color && color != nullptr) {
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(color[0] / 255.0f, color[1] / 255.0f, color[2] / 255.0f, 1.0f);
        bits |= GL_COLOR_BUFFER_BIT;
    }
    if (clear_depth) {
        KeepDepthNow();
        glDepthMask(GL_TRUE);
        glClearDepth(1.0 - depth); // GS depth 1 near: GL 0 near
        bits |= GL_DEPTH_BUFFER_BIT;
    }
    if (bits) {
        glClear(bits);
    }
    glDisable(GL_SCISSOR_TEST);
}
void ExecClearStencil(uint8_t value, const LogicalRect *rect) {
    if (!S().ready) return;
    OpenFrameIfNeeded();
    if (!BindCurrentTarget()) return;
    KeepDepthNow();
    if (rect != nullptr && std::isfinite(rect->w) && std::isfinite(rect->h)) {
        ScissorLogical(*rect, true);
    } else {
        glDisable(GL_SCISSOR_TEST);
    }
    glStencilMask(0xFF);
    glClearStencil(value);
    glClear(GL_STENCIL_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
}
bool ExecBlit(TextureHandle src, Rect src_rect, TextureHandle dst, Rect dst_rect, Filter filter) {
    if (!S().ready) {
        return false;
    }
    VglTexture *from = Resolve(src), *to = Resolve(dst);
    if (from == nullptr || to == nullptr || from == to || from->gl == 0 || to->fbo == 0) {
        return false;
    }
    if (src == kMainTarget || dst == kMainTarget) {
        OpenFrameIfNeeded();
    }
    if (from->indexed) {
        return false;
    }
    BindTarget(to);
    glBindTexture(GL_TEXTURE_2D, from->gl);
    GLint gl_filter = filter == Filter::Linear ? GL_LINEAR : GL_NEAREST;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, gl_filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, gl_filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    // In pixels: logical rects through each image's place; a copy that covers both images' frames
    // runs edge to edge when both show past their frames, so the sides come along.
    Place pf;
    float from_region;
    {
        const SourceScale as_drawn(*from);
        pf = PlaceOf(*from);
        from_region = RegionW(from->info, true);
    }
    const Place pt = PlaceOf(*to);
    const float fw = static_cast<float>(std::max(1u, from->info.pixel_width)), fh = static_cast<float>(std::max(1u, from->info.pixel_height));
    float sx0 = src_rect.x * pf.sx + pf.ox, sx1 = (src_rect.x + src_rect.w) * pf.sx + pf.ox;
    float dx0 = dst_rect.x * pt.sx + pt.ox, dx1 = (dst_rect.x + dst_rect.w) * pt.sx + pt.ox;
    const float sy0 = src_rect.y * pf.sy, sy1 = (src_rect.y + src_rect.h) * pf.sy;
    const float dy0 = dst_rect.y * pt.sy, dy1 = (dst_rect.y + dst_rect.h) * pt.sy;
    auto covers = [](int32_t start, int32_t length, uint32_t frame) {
        return std::min(start, start + length) <= 0 && std::max(start, start + length) >= static_cast<int32_t>(frame);
    };
    if (from->wide && to->wide && covers(src_rect.x, src_rect.w, from->info.width) &&
        covers(dst_rect.x, dst_rect.w, to->info.width)) {
        (src_rect.w < 0 ? sx1 : sx0) = 0.0f;
        (src_rect.w < 0 ? sx0 : sx1) = from_region;
        (dst_rect.w < 0 ? dx1 : dx0) = 0.0f;
        (dst_rect.w < 0 ? dx0 : dx1) = RegionW(to->info, true);
    }
    const float save_sx = S().target_sx, save_sy = S().target_sy;
    glMatrixMode(GL_PROJECTION);
    glPushMatrix();
    glLoadIdentity();
    glOrtho(0, to->info.pixel_width, 0, to->info.pixel_height, 0, -1);
    glMatrixMode(GL_MODELVIEW);
    S().target_sx = S().target_sy = 1.0f;
    DrawTexturedQuad(dx0, dy0, dx1 - dx0, dy1 - dy0, sx0 / fw, sy0 / fh, (sx1 - sx0) / fw, (sy1 - sy0) / fh, 1, 1);
    S().target_sx = save_sx;
    S().target_sy = save_sy;
    glMatrixMode(GL_PROJECTION);
    glPopMatrix();
    glMatrixMode(GL_MODELVIEW);
    return true;
}
// Snapshot targets whose copy still matches the main image (only while running a list).
std::vector<TextureHandle> g_snap_fresh;
bool                       g_snap_tracking = false;
bool                       g_snap_skip_next = false; // Run's plan: the next snapshot's copy would be the same


bool ExecSnapshot(TextureHandle dst) {
    VglTexture *to = Resolve(dst);
    if (to == nullptr) {
        return false;
    }
    if (g_snap_tracking) {
        if (g_snap_skip_next) {
            g_snap_skip_next = false;
            g_snap_reused++;
            return true;
        }
        g_snap_copied++;
        std::string name = "?";
        for (const auto &[n, h] : S().named) if (h == dst) { name = n; break; }
        g_snap_names[name]++;
    }
    const int32_t w = static_cast<int32_t>(S().config.logical_width), h = static_cast<int32_t>(S().config.logical_height);
    return ExecBlit(kMainTarget, {0, 0, w, h}, dst,
                    {0, 0, static_cast<int32_t>(to->info.width), static_cast<int32_t>(to->info.height)}, Filter::Linear);
}

// --- Recording -------------------------------------------------------------------------------------
// The game records a tick as a display list, renders it once as the tick's image (canonical) and
// then presents display renders of it, which can add overlay lists (the host's menus) that are
// recorded once and drawn on many frames. So calls made while recording are stored, and run when
// a list is rendered.

namespace {

struct Command {
    enum class Kind { Draw, Clear, Blit, Snapshot, Mesh, MeshUpdate } kind;
    TextureHandle              target = kMainTarget;
    Primitive                  primitive = Primitive::Triangles;
    std::vector<Vertex2D>      vertices;
    TextureBinding             binding{};
    DrawState                  state{};
    bool                       clear_color = false, clear_depth = false, has_rect = false, clear_stencil = false;
    uint8_t                    stencil = 0;
    uint8_t                    color[4] = {};
    float                      depth = 0.0f;
    LogicalRect                rect{};
    TextureHandle              src = kNullTexture, dst = kNullTexture;
    Rect                       src_rect{}, dst_rect{};
    Filter                     filter = Filter::Nearest;
    MeshHandle                 mesh = kNullMesh; // or immediate vertices / indices
    uint32_t                   first = 0, count = 0;
    std::vector<Vertex3D>      mesh_vertices;
    std::vector<uint32_t>      mesh_indices;
    std::shared_ptr<MeshConstants>  mc;
    std::shared_ptr<Prog0Constants> p0;
    std::shared_ptr<Prog0Palette>   palette;
    detail::UiSide             side{}; // a HUD piece's anchored sides (SetUiAnchor), for Wide
};

using Commands = std::vector<Command>;
std::unordered_map<const DisplayList *, std::shared_ptr<Commands>> g_lists;
std::shared_ptr<Commands>                                         g_recording;

void DescribeCommand(const Command &c, int index) {
    static const char *kinds[] = {"draw", "clear", "blit", "snapshot", "mesh", "meshupdate"};
    std::fprintf(stderr, "cmd %3d %-8s target %lu", index, kinds[static_cast<int>(c.kind)],
                 static_cast<unsigned long>(c.target));
    if (c.kind == Command::Kind::Draw || c.kind == Command::Kind::Mesh) {
        const VglTexture *t = c.binding.texture != kNullTexture ? Resolve(c.binding.texture) : nullptr;
        std::fprintf(stderr, " tex %lu", static_cast<unsigned long>(c.binding.texture));
        if (t) std::fprintf(stderr, "(%ux%u%s%s)", t->info.width, t->info.height, t->indexed ? " i8" : "", t->is_target ? " rt" : "");
        std::fprintf(stderr, " blend %d(%d%d%d%d fix %d) atest %d depth %d/%d cmask %d", c.state.blend, c.state.alpha.a,
                     c.state.alpha.b, c.state.alpha.c, c.state.alpha.d, c.state.alpha.fix, c.state.alpha_test,
                     static_cast<int>(c.state.depth_test), c.state.depth_write, c.state.color_write_mask);
    }
    if (c.kind == Command::Kind::Draw && !c.vertices.empty()) {
        const Vertex2D &v = c.vertices[0];
        std::fprintf(stderr, " n %u prim %d v0 (%.1f %.1f %.3f) uv (%.1f %.1f) rgba %d %d %d %d", (unsigned)c.vertices.size(),
                     static_cast<int>(c.primitive), v.x, v.y, v.z, v.u, v.v, v.color[0], v.color[1], v.color[2], v.color[3]);
    }
    if (c.kind == Command::Kind::Mesh) {
        const Vertex3D *v = nullptr;
        if (c.mesh != kNullMesh) {
            auto found = S().meshes.find(c.mesh);
            if (found != S().meshes.end() && !found->second.indices.empty() && c.first < found->second.indices.size())
                v = &found->second.vertices[found->second.indices[c.first]];
        } else if (!c.mesh_vertices.empty()) {
            v = &c.mesh_vertices[0];
        }
        std::fprintf(stderr, " mesh %lu n %u flags %#x", static_cast<unsigned long>(c.mesh), c.count, c.mc->flags);
        if (v) {
            const float *m = c.mc->mvp;
            float clip[4];
            for (int r = 0; r < 4; r++) clip[r] = m[r] * v->position[0] + m[4 + r] * v->position[1] + m[8 + r] * v->position[2] + m[12 + r];
            float col[4];
            MeshColor(*v, *c.mc, col);
            std::fprintf(stderr, " clip (%.2f %.2f %.3f %.2f) uv (%.2f %.2f) vc %d %d %d %d -> col %.0f %.0f %.0f %.0f diff %.0f %.0f %.0f %.0f",
                         clip[0], clip[1], clip[2], clip[3], v->uv[0], v->uv[1], v->color[0], v->color[1], v->color[2],
                         v->color[3], col[0], col[1], col[2], col[3], c.mc->diffuse[0], c.mc->diffuse[1], c.mc->diffuse[2],
                         c.mc->diffuse[3]);
        }
    }
    if (c.kind == Command::Kind::Clear) {
        std::fprintf(stderr, " color %d (%d %d %d %d) depth %d %.3f rect %d", c.clear_color, c.color[0], c.color[1],
                     c.color[2], c.color[3], c.clear_depth, c.depth, c.has_rect);
    }
    if (c.kind == Command::Kind::Blit || c.kind == Command::Kind::Snapshot) {
        std::fprintf(stderr, " src %lu (%d %d %d %d) dst %lu (%d %d %d %d)", static_cast<unsigned long>(c.src), c.src_rect.x,
                     c.src_rect.y, c.src_rect.w, c.src_rect.h, static_cast<unsigned long>(c.dst), c.dst_rect.x, c.dst_rect.y,
                     c.dst_rect.w, c.dst_rect.h);
    }
    std::fprintf(stderr, "\n");
}

int g_canonical_renders = 0;

// Side work that doesn't depend on the main image this frame (texture animation copies, the
// compass's own image) runs before the main image's draws, so the main image isn't split into more
// GPU scenes than its own reads (water copy, depth of field) need.
std::vector<uint8_t> PlanHoist(const Commands &commands) {
    std::vector<uint8_t> hoist(commands.size(), 0);
    std::vector<TextureHandle> tainted, read_late;
    auto has = [](const std::vector<TextureHandle> &v, TextureHandle h) { return std::find(v.begin(), v.end(), h) != v.end(); };
    for (size_t i = 0; i < commands.size(); i++) {
        const Command &c = commands[i];
        TextureHandle write = kNullTexture, read = kNullTexture;
        switch (c.kind) {
            case Command::Kind::Draw: case Command::Kind::Mesh: write = c.target; read = c.binding.texture; break;
            case Command::Kind::Clear: write = c.target; break;
            case Command::Kind::Blit: write = c.dst; read = c.src; break;
            case Command::Kind::Snapshot: write = c.dst; read = kMainTarget; break;
            case Command::Kind::MeshUpdate: break;
        }
        bool ok = c.kind != Command::Kind::MeshUpdate && write != kNullTexture && write != kMainTarget &&
                  write != kPreviousFrame && read != kMainTarget && read != kPreviousFrame &&
                  (read == kNullTexture || !has(tainted, read)) && !has(tainted, write) &&
                  (c.kind == Command::Kind::Blit || !has(read_late, write)); // a texture animation may land a frame early
        if (ok) {
            hoist[i] = 1;
        } else {
            if (write != kNullTexture && write != kMainTarget) tainted.push_back(write);
            if (read != kNullTexture) read_late.push_back(read);
        }
    }
    return hoist;
}

void NoteMainWrite(const Command &c) {
    return;
    if (!g_snap_tracking || g_snap_fresh.empty()) return;
    bool writes_main = false;
    switch (c.kind) {
        case Command::Kind::Draw:
        case Command::Kind::Mesh:
        case Command::Kind::Clear: writes_main = c.target == kMainTarget; break;
        case Command::Kind::Blit: writes_main = c.dst == kMainTarget; break;
        default: break;
    }
    if (!writes_main) return;
    if (c.kind == Command::Kind::Draw &&
        std::find(g_snap_fresh.begin(), g_snap_fresh.end(), c.binding.texture) != g_snap_fresh.end()) return;
    g_snap_fresh.clear();
}

// Whether a command needs the main depth (and stencil): one drawn into the main image or a target
// sharing its depth that tests or writes depth or stencil.
bool NeedsMainDepth(const Command &c) {
    if (c.kind != Command::Kind::Mesh && c.kind != Command::Kind::Draw) return false;
    if (c.target != kMainTarget) {
        auto found = S().textures.find(c.target);
        if (found == S().textures.end() || !found->second.info.shares_main_depth) return false;
    }
    if (c.kind == Command::Kind::Mesh) return true;
    return c.state.depth_test != DepthTest::Always || c.state.depth_write || c.state.stencil_test;
}

// Past the main depth's last user the main image stops storing and loading it at each target switch.
void LetGoOfMainDepth() {
    VglTexture *main = Resolve(kMainTarget);
    if (main == nullptr || main->fbo == 0 || !main->keeps_depth) return;
    vglSetFramebufferStoreLoadMode(main->fbo, GL_FALSE, GL_FALSE);
    main->keeps_depth = main->loads_depth = false;
    g_depth_dropped++;
}

void RunOne(const Command &c) {
        if (c.kind != Command::Kind::Draw) Flush2D();
        NoteMainWrite(c);
        S().target = c.target;
        const uint64_t kind_t0 = sceKernelGetProcessTimeWide();
        switch (c.kind) {
            case Command::Kind::Draw:
                g_exec_side = c.side;
                ExecDraw2D(c.primitive, c.vertices, c.binding, c.state);
                g_exec_side = {};
                break;
            case Command::Kind::Clear:
                if (c.clear_stencil) ExecClearStencil(c.stencil, c.has_rect ? &c.rect : nullptr);
                else ExecClear(c.clear_color, c.color, c.clear_depth, c.depth, c.has_rect ? &c.rect : nullptr);
                break;
            case Command::Kind::Blit: ExecBlit(c.src, c.src_rect, c.dst, c.dst_rect, c.filter); break;
            case Command::Kind::Snapshot: ExecSnapshot(c.dst); break;
            case Command::Kind::MeshUpdate: ApplyMeshVertices(c.mesh, c.first, c.mesh_vertices); break;
            case Command::Kind::Mesh:
                g_palette = c.palette.get();
                if (c.mesh != kNullMesh) ExecMeshHandle(c.mesh, c.first, c.count, *c.mc, c.p0.get(), c.binding, c.state);
                else ExecMesh(c.mesh_vertices.data(), c.mesh_vertices.size(), c.mesh_indices.data(), 0,
                              static_cast<uint32_t>(c.mesh_indices.size()), *c.mc, c.p0.get(), c.binding, c.state);
                g_palette = nullptr;
                break;
        }
        const int kind = static_cast<int>(c.kind);
        if (kind >= 0 && kind < 6) { g_kind_us[kind] += sceKernelGetProcessTimeWide() - kind_t0; g_kind_n[kind]++; }
}

// --- Experiments (L + R + Up cycles): leave out one costly part of the picture to see what it costs ------
std::atomic<int> g_experiment{0};
constexpr int    kExperiments = 5;
const char *const kExperimentNames[kExperiments] = {"everything drawn", "no water reflections", "no depth of field",
                                                    "no alpha-tested meshes (trees, fences, grass)",
                                                    "no water reflections and no depth of field"};
std::unordered_map<TextureHandle, int> g_experiment_class; // 1 water, 2 depth of field

void ClassifyExperimentTargets() {
    g_experiment_class.clear();
    for (const auto &[name, handle] : S().named) {
        if (name.rfind("water", 0) == 0) g_experiment_class[handle] = 1;
        else if (name.rfind("dof", 0) == 0) g_experiment_class[handle] = 2;
    }
}
int ExperimentClass(TextureHandle handle) {
    auto found = g_experiment_class.find(handle);
    return found == g_experiment_class.end() ? 0 : found->second;
}
bool ExperimentSkips(const Command &c) {
    const int e = g_experiment;
    if (e == 0) return false;
    if (e == 3) {
        const DrawState &st = c.state;
        return c.kind == Command::Kind::Mesh && st.alpha_test && st.alpha_func != AlphaFunc::Always &&
               !(st.alpha_func == AlphaFunc::GEqual && st.alpha_ref == 0);
    }
    auto hit = [&](TextureHandle h) {
        const int k = ExperimentClass(h);
        return k != 0 && (e == 4 || k == e);
    };
    switch (c.kind) {
        case Command::Kind::Draw:
        case Command::Kind::Mesh: return hit(c.target) || hit(c.binding.texture);
        case Command::Kind::Clear: return hit(c.target);
        case Command::Kind::Blit: return hit(c.src) || hit(c.dst);
        case Command::Kind::Snapshot: return hit(c.dst);
        default: return false;
    }
}

// Which snapshots of the main image can keep the copy taken earlier into the same target: since it,
// only 2D was drawn into the main image, and none of it where the draws sampling the new copy read.
// Each copy costs the GPU a whole break in the main image's drawing (store, copy, load again).
struct Box {
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    void  Add(float x, float y) { x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y); }
    bool  Empty() const { return x1 < x0; }
    bool  Meets(const Box &o) const { return !Empty() && !o.Empty() && x0 <= o.x1 && o.x0 <= x1 && y0 <= o.y1 && o.y0 <= y1; }
};
std::vector<uint8_t> PlanSnapshots(const Commands &commands) {
    const size_t         n = commands.size();
    std::vector<uint8_t> skip(n, 0);
    const float          width = S().config.logical_width;
    struct Fresh {
        TextureHandle    dst;
        std::vector<Box> written;
    };
    std::vector<Fresh> fresh;
    for (size_t i = 0; i < n; i++) {
        const Command &c = commands[i];
        if (c.kind == Command::Kind::Snapshot) {
            auto it = std::find_if(fresh.begin(), fresh.end(), [&](const Fresh &f) { return f.dst == c.dst; });
            if (it != fresh.end()) {
                // What the draws up to the next snapshot into it read from the copy.
                Box  read;
                bool everything = false;
                for (size_t k = i + 1; k < n; k++) {
                    const Command &r = commands[k];
                    if (r.kind == Command::Kind::Snapshot && r.dst == c.dst) break;
                    if (r.binding.texture != c.dst) continue;
                    if (r.kind != Command::Kind::Draw) { everything = true; break; }
                    for (const Vertex2D &v : r.vertices) read.Add(v.u, v.v);
                }
                if (!read.Empty()) { read.x0 -= 2; read.y0 -= 2; read.x1 += 2; read.y1 += 2; }
                bool meets = everything;
                for (const Box &w : it->written) meets = meets || w.Meets(read);
                if (!meets) {
                    skip[i] = 1;
                    continue;
                }
                g_snap_why_overlap++;
                it->written.clear();
            } else {
                fresh.push_back({c.dst, {}});
            }
            continue;
        }
        const bool writes_main = ((c.kind == Command::Kind::Draw || c.kind == Command::Kind::Mesh || c.kind == Command::Kind::Clear) &&
                                  c.target == kMainTarget) ||
                                 (c.kind == Command::Kind::Blit && c.dst == kMainTarget);
        if (!writes_main) continue;
        if (c.kind != Command::Kind::Draw) {
            if (!fresh.empty()) g_snap_why_other++;
            fresh.clear();
            continue;
        }
        Box box;
        for (const Vertex2D &v : c.vertices) box.Add(v.x, v.y);
        if (box.x0 <= 0.0f) box.x0 = -1e30f; // reaches the side: goes on past it
        if (box.x1 >= width) box.x1 = 1e30f;
        box.x0 -= 1; box.y0 -= 1; box.x1 += 1; box.y1 += 1;
        for (Fresh &f : fresh) f.written.push_back(box);
    }
    return skip;
}

void Run(const Commands &commands, bool draws_on_main_only) {
    TextureHandle saved;
    if (g_experiment != 0) {
        GlLock lock(g_gl_mutex);
        ClassifyExperimentTargets();
    }
    {
        GlLock lock(g_gl_mutex);
        saved = S().target;
    }
    const bool hoisting = !draws_on_main_only;
    const bool skip_main_reads = false;
    std::vector<uint8_t> hoist;
    struct BatchScope {
        bool was;
        BatchScope() : was(g_batching2d) { g_batching2d = true; }
        ~BatchScope() { GlLock lock(g_gl_mutex); Flush2D(); g_batching2d = was; }
    } batch_scope;
    if (hoisting) {
        hoist = PlanHoist(commands);
        for (size_t i = 0; i < commands.size(); i++) {
            if (hoist[i] && !(g_experiment != 0 && ExperimentSkips(commands[i]))) { GlLock lock(g_gl_mutex); RunOne(commands[i]); g_hoisted++; }
        }
        GlLock lock(g_gl_mutex);
        Flush2D();
    }
    size_t last_depth = commands.size();
    if (!draws_on_main_only) {
        GlLock lock(g_gl_mutex);
        for (size_t i = commands.size(); i-- > 0;) {
            if (NeedsMainDepth(commands[i])) { last_depth = i; break; }
        }
        g_snap_fresh.clear();
        g_snap_tracking = true;
    }
    std::vector<uint8_t> snap_skip;
    if (!draws_on_main_only) snap_skip = PlanSnapshots(commands);
    for (size_t i = 0; i < commands.size(); i++) {
        const Command &c = commands[i];
        if (!draws_on_main_only && last_depth < commands.size() && i == last_depth + 1) {
            GlLock lock(g_gl_mutex);
            Flush2D();
            LetGoOfMainDepth();
        }
        if (hoisting && hoist[i]) continue;
        if (draws_on_main_only && (c.kind != Command::Kind::Draw && c.kind != Command::Kind::Clear)) continue;
        if (draws_on_main_only && c.target != kMainTarget) continue;
        if (g_experiment != 0 && ExperimentSkips(c)) continue;
        if (skip_main_reads && (c.kind == Command::Kind::Snapshot ||
                                (c.kind == Command::Kind::Blit && (c.src == kMainTarget || c.src == kPreviousFrame)))) continue;
        GlLock lock(g_gl_mutex);
        g_snap_skip_next = !snap_skip.empty() && snap_skip[i] != 0;
        RunOne(c);
        g_snap_skip_next = false;
    }
    GlLock lock(g_gl_mutex);
    g_snap_tracking = false;
    g_snap_fresh.clear();
    S().target = saved;
}

} // namespace

void Draw2D(Primitive primitive, std::span<const Vertex2D> vertices, const TextureBinding &binding,
            const DrawState &state, const Presentation2D *) {
    TraceFirst("Draw2D", g_trace_draw2d, DrawingToScreen() ? "(main)" : "(render target)");
    if (g_recording) {
        if (g_drop_recording) return;
        const uint64_t rec_t0 = ProfNow();
        struct Done { uint64_t t; ~Done() { g_logic_us[8] += ProfNow() - t; } } done{rec_t0};
        Command &c = g_recording->emplace_back(Command{Command::Kind::Draw});
        c.target = g_api_target;
        c.primitive = primitive;
        c.vertices.assign(vertices.begin(), vertices.end());
        c.binding = binding;
        c.state = state;
        c.side = AnchoredSide(vertices);
        return;
    }
    GlDrain();
    GlLock lock(g_gl_mutex);
    S().target = g_api_target;
    g_exec_side = AnchoredSide(vertices);
    ExecDraw2D(primitive, vertices, binding, state);
    g_exec_side = {};
}

void Clear(bool clear_color, const uint8_t color[4], bool clear_depth, float depth, const LogicalRect *rect,
           const LogicalRect *) {
    TraceFirst("Clear", g_trace_clear);
    if (g_recording) {
        if (g_drop_recording) return;
        Command &c = g_recording->emplace_back(Command{Command::Kind::Clear});
        c.target = g_api_target;
        c.clear_color = clear_color && color != nullptr;
        if (c.clear_color) std::memcpy(c.color, color, 4);
        c.clear_depth = clear_depth;
        c.depth = depth;
        c.has_rect = rect != nullptr;
        if (rect) c.rect = *rect;
        return;
    }
    GlDrain();
    GlLock lock(g_gl_mutex);
    S().target = g_api_target;
    ExecClear(clear_color, color, clear_depth, depth, rect);
}

void ClearStencil(uint8_t value, const LogicalRect *rect) {
    if (g_recording) {
        if (g_drop_recording) return;
        Command &c = g_recording->emplace_back(Command{Command::Kind::Clear});
        c.target = g_api_target;
        c.clear_stencil = true;
        c.stencil = value;
        c.has_rect = rect != nullptr;
        if (rect) c.rect = *rect;
        return;
    }
    GlDrain();
    GlLock lock(g_gl_mutex);
    S().target = g_api_target;
    ExecClearStencil(value, rect);
}

bool BlitTexture(TextureHandle src, Rect src_rect, TextureHandle dst, Rect dst_rect, Filter filter) {
    if (g_recording) {
        if (g_drop_recording) return true;
        Command &c = g_recording->emplace_back(Command{Command::Kind::Blit});
        c.target = g_api_target;
        c.src = src;
        c.dst = dst;
        c.src_rect = src_rect;
        c.dst_rect = dst_rect;
        c.filter = filter;
        return true;
    }
    GlDrain();
    GlLock lock(g_gl_mutex);
    S().target = g_api_target;
    return ExecBlit(src, src_rect, dst, dst_rect, filter);
}

bool CopyTexture(TextureHandle src, Rect src_rect, TextureHandle dst, int32_t dst_x, int32_t dst_y) {
    return BlitTexture(src, src_rect, dst, {dst_x, dst_y, src_rect.w, src_rect.h}, Filter::Nearest);
}

bool RecordMeshUpdate(MeshHandle mesh, uint32_t first, std::span<const Vertex3D> vertices) {
    if (!g_recording) return false;
    if (g_drop_recording) return true;
    const uint64_t rec_t0 = ProfNow();
    struct Done { uint64_t t; ~Done() { g_logic_us[8] += ProfNow() - t; } } done{rec_t0};
    Command &c = g_recording->emplace_back(Command{Command::Kind::MeshUpdate});
    c.mesh = mesh;
    c.first = first;
    c.mesh_vertices.assign(vertices.begin(), vertices.end());
    return true;
}

void RecordOrRunMesh(MeshHandle mesh, uint32_t first, uint32_t count, std::span<const Vertex3D> vertices,
                     std::span<const uint32_t> indices, const MeshConstants &mc, const Prog0Constants *p0,
                     const TextureBinding &binding, const DrawState &state, const Prog0Palette *palette = nullptr) {
    if (!g_recording) {
        GlDrain();
        GlLock lock(g_gl_mutex);
        S().target = g_api_target;
        g_palette = palette;
        if (mesh != kNullMesh) ExecMeshHandle(mesh, first, count, mc, p0, binding, state);
        else ExecMesh(vertices.data(), vertices.size(), indices.data(), 0, static_cast<uint32_t>(indices.size()), mc, p0,
                      binding, state);
        return;
    }
    if (g_drop_recording) return;
    const uint64_t rec_t0 = ProfNow();
    struct Done { uint64_t t; ~Done() { g_logic_us[8] += ProfNow() - t; } } done{rec_t0};
    Command &c = g_recording->emplace_back(Command{Command::Kind::Mesh});
    c.target = g_api_target;
    c.mesh = mesh;
    c.first = first;
    c.count = count;
    if (mesh == kNullMesh) {
        c.mesh_vertices.assign(vertices.begin(), vertices.end());
        c.mesh_indices.assign(indices.begin(), indices.end());
    }
    c.mc = std::make_shared<MeshConstants>(mc);
    if (p0 != nullptr) c.p0 = std::make_shared<Prog0Constants>(*p0);
    if (palette != nullptr) c.palette = std::make_shared<Prog0Palette>(*palette);
    c.binding = binding;
    c.state = state;
}

void DrawMesh(MeshHandle mesh, uint32_t first, uint32_t count, const MeshConstants &mc, const TextureBinding &binding,
              const DrawState &state, const MeshTransform *) {
    RecordOrRunMesh(mesh, first, count, {}, {}, mc, nullptr, binding, state);
}
void DrawMeshImmediate(std::span<const Vertex3D> vertices, std::span<const uint32_t> indices, const MeshConstants &mc,
                       const TextureBinding &binding, const DrawState &state, const MeshTransform *) {
    RecordOrRunMesh(kNullMesh, 0, 0, vertices, indices, mc, nullptr, binding, state);
}
void DrawMeshProg0(MeshHandle mesh, uint32_t first, uint32_t count, const MeshConstants &mc, const Prog0Constants &p0,
                   const TextureBinding &binding, const DrawState &state, const MeshTransform *, const Prog0Palette *palette) {
    RecordOrRunMesh(mesh, first, count, {}, {}, mc, &p0, binding, state, palette);
}
void DrawMeshImmediateProg0(std::span<const Vertex3D> vertices, std::span<const uint32_t> indices,
                            const MeshConstants &mc, const Prog0Constants &p0, const TextureBinding &binding,
                            const DrawState &state, const MeshTransform *, const Prog0Palette *palette) {
    RecordOrRunMesh(kNullMesh, 0, 0, vertices, indices, mc, &p0, binding, state, palette);
}

bool SnapshotFrame(TextureHandle dst) {
    if (g_recording) {
        if (g_drop_recording) return true;
        Command &c = g_recording->emplace_back(Command{Command::Kind::Snapshot});
        c.target = g_api_target;
        c.dst = dst;
        return true;
    }
    GlDrain();
    GlLock lock(g_gl_mutex);
    S().target = g_api_target;
    return ExecSnapshot(dst);
}
void ReadDepth(uint32_t, float, float, float, float) {}
std::optional<float> DepthResult(uint32_t) { return std::nullopt; }
bool ReadbackFrame(std::vector<uint8_t> &, uint32_t &, uint32_t &) { return false; }
bool ReadbackTexture(TextureHandle, std::vector<uint8_t> &, uint32_t &, uint32_t &) { return false; }
bool WritePng(const std::filesystem::path &, const uint8_t *, uint32_t, uint32_t) { return false; }

// --- Display lists and interpolation ---------------------------------------------------------------

// Nothing is recorded, so a list's containers keep the default memory resource.
DisplayList::DisplayList() = default;
DisplayList::~DisplayList() = default;

void SetInterpKey(InterpKey key, bool no_interpolation, float, bool) {
    S().interp_key = key;
    S().no_interpolation = no_interpolation;
}
InterpKey CurrentInterpKey() { return S().interp_key; }
bool      CurrentNoInterpolation() { return S().no_interpolation; }
void      SetInterp2D(Interp2D interpolation) { S().interp_2d = interpolation; }
Interp2D  CurrentInterp2D() { return S().interp_2d; }

void BeginRecording(RecordingKind kind) {
    TraceFirst("BeginRecording", g_trace_begin_recording);
    if (kind == RecordingKind::Game) {
        S().prof_record_start = sceKernelGetProcessTimeWide();
        if (g_last_begin_us != 0) g_tick_wall_us += S().prof_record_start - g_last_begin_us;
        static unsigned long long last_logic[12] = {};
        const uint64_t gap = g_last_begin_us != 0 ? S().prof_record_start - g_last_begin_us : 0;
        if (gap > 45000) {
            if (Diag()) std::fprintf(stderr, "hitch: a game tick took %.1f ms (town loop %.1f, town draw %.1f, move %.1f, recording %.1f; waited for the GL thread %.1f ms; %llu KB uploaded, %llu textures/targets made)\n",
                         gap / 1000.0, (g_logic_us[0] >= last_logic[0] ? g_logic_us[0] - last_logic[0] : g_logic_us[0]) / 1000.0, (g_logic_us[5] >= last_logic[5] ? g_logic_us[5] - last_logic[5] : g_logic_us[5]) / 1000.0,
                         (g_logic_us[1] >= last_logic[1] ? g_logic_us[1] - last_logic[1] : g_logic_us[1]) / 1000.0, (g_logic_us[8] >= last_logic[8] ? g_logic_us[8] - last_logic[8] : g_logic_us[8]) / 1000.0, g_tick_drain_us / 1000.0,
                         g_tick_upload_bytes / 1024, g_tick_creates);
        }
        for (int i = 0; i < 12; i++) last_logic[i] = g_logic_us[i];
        g_tick_drain_us = g_tick_upload_bytes = g_tick_creates = 0;
        g_last_begin_us = S().prof_record_start;
    }
    S().recording = true;
    g_api_target = kMainTarget;
    if (kind == RecordingKind::Game) t_dyn = g_dyn_wanted.load();
    if (kind == RecordingKind::Game && g_worker_on) {
        // Whether this tick's picture will be drawn, decided now so the game can leave out work only a
        // drawn picture needs (shadow volumes): due by the pacing, and the GL thread free.
        {
            // A load (a new area): it starts at 30 and may try 60 after two seconds of room, whatever
            // the last area made of the wait.
            static uint64_t last_begin = 0;
            const uint64_t  begin_now = sceKernelGetProcessTimeWide();
            if (last_begin != 0 && begin_now - last_begin > 500000) {
                if (g_cadence == 1) {
                    g_cadence = 2;
                    g_ticks_at_cadence = 0;
                }
                g_promote_wait = 120;
                g_promote_ok = 0;
            }
            last_begin = begin_now;
        }
        g_ticks_at_cadence++;
        g_tick_vcount = sceDisplayGetVcount();
        const bool struggling = g_flip_struggling.exchange(false);
        if (g_cadence == 1) {
            if (!g_allow_60 || struggling ||
                (g_ticks_at_cadence >= 30 && __builtin_popcountll(g_miss_hist & ((1ull << 60) - 1)) > 8)) {
                if (g_allow_60) g_promote_wait = g_ticks_at_cadence < 300 ? std::min(g_promote_wait * 2, 3600) : 120;
                g_cadence = 2;
                g_ticks_at_cadence = 0;
                g_promote_ok = 0;
                g_demotions++;
            }
        } else {
            // Between 30 and 20 by how long a picture takes the GL thread, the swap's wait included.
            const double ticks = g_frame_ema_us.load() / 16683.0;
            if (g_cadence == 2 && ticks > 2.30) {
                g_cadence = 3;
                g_cadence_low = 0;
            } else if (g_cadence == 3 && ticks < 1.85) {
                if (++g_cadence_low >= 120) {
                    g_cadence = 2;
                    g_cadence_low = 0;
                }
            } else {
                g_cadence_low = 0;
            }
            const bool fits = g_allow_60 && g_shown_ema_us < 14000.0 && g_work_ema_us.load() < 14000 &&
                              g_gpu_ema_us.load() < (g_perf_mode ? 15000u : 13500u) && // performance mode: the resolution gives way
                              g_dyn_wanted.load() > 0.999f; // judged at full resolution, or 60 and the resolution chase each other
            g_promote_ok = fits ? g_promote_ok + 1 : 0;
            if (g_cadence == 2 && g_promote_ok >= g_promote_wait) {
                g_cadence = 1;
                g_ticks_at_cadence = 0;
                g_promote_ok = 0;
                g_miss_hist = 0;
                g_promotions++;
            }
        }
        g_cadence_now = g_cadence;
        // The GL thread may still be on the last picture: this one queues behind it if it will be
        // done by the time this tick's recording ends, so drawing and logic overlap.
        const uint64_t now = sceKernelGetProcessTimeWide();
        const int      inflight = g_canonical_inflight.load();
        bool           gl_free = inflight == 0;
        if (inflight == 1) {
            const uint64_t started = g_frame_start_us.load();
            gl_free = started != 0 && started + g_frame_ema_us.load() <= now + static_cast<uint64_t>(g_rec_ema_us) + 2000;
        }
        g_tick_shown = g_ticks_since_render + 1 >= g_cadence && gl_free;
        if (g_ticks_since_render + 1 < g_cadence) g_why_cadence++;
        else if (!gl_free) g_why_gl++;
        // Behind the game's schedule (the last tick ended late): leave this tick's picture out, and
        // with it the work only a drawn picture needs (shadow volumes), so the logic catches up
        // instead of the game running in slow motion. Never two in a row.
        if (g_vita_tick_late && !g_skipped_last) {
            g_tick_shown = false;
            g_late_skips++;
        }
        g_miss_hist = (g_miss_hist << 1) | (g_tick_shown ? 0u : 1u);
        g_rec_begin_us = now;
        // Monster shadow budget: when ticks keep ending late (the game falling behind), fewer
        // monsters cast shadow volumes; back up again once it keeps time.
        // The game keeps time when its ticks average 1/60 s apart; past that it runs slow.
        static uint64_t last_tick_begin = 0;
        if (last_tick_begin != 0 && now - last_tick_begin < 100000) {
            g_late_ema += (static_cast<double>(now - last_tick_begin) - g_late_ema) * 0.02;
        }
        last_tick_begin = now;
        if (g_shadow_hold > 0) {
            g_shadow_hold--;
        } else if (g_late_ema > 17500.0 && g_shadow_budget > -1) { // -1: not even the player's
            g_shadow_budget--;
            g_shadow_hold = 90;
        } else if (g_late_ema < 16900.0 && g_shadow_budget < 4) {
            g_shadow_budget++;
            g_shadow_hold = 180;
        }
    }
    g_drop_recording = kind == RecordingKind::Game && g_worker_on && !g_tick_shown;
    g_recording = std::make_shared<Commands>();
}

DisplayListRef EndRecording() {
    TraceFirst("EndRecording", g_trace_end_recording);
    S().recording = false;
    if (g_rec_begin_us != 0) {
        const double took = static_cast<double>(sceKernelGetProcessTimeWide() - g_rec_begin_us);
        if (took < 100000) {
            g_rec_ema_us += (took - g_rec_ema_us) * 0.05;
            const auto us = static_cast<unsigned long long>(took);
            if (g_tick_shown) {
                g_shown_ema_us += (took - g_shown_ema_us) * 0.05;
                g_shown_n++;
                g_shown_us += us;
                g_shown_max = std::max(g_shown_max, us);
                if (us > 16667) g_shown_over++;
            } else {
                g_unshown_n++;
                g_unshown_us += us;
            }
        }
        g_rec_begin_us = 0;
    }
    if (S().prof_record_start != 0) {
        S().prof_record_us += sceKernelGetProcessTimeWide() - S().prof_record_start;
        S().prof_commands += g_recording ? g_recording->size() : 0;
        S().prof_ticks++;
        S().prof_record_start = 0;
    }
    auto *list = new DisplayList();
    g_lists[list] = std::move(g_recording);
    g_recording.reset();
    return DisplayListRef(list, [](const DisplayList *gone) {
        g_lists.erase(gone);
        delete gone;
    });
}

bool Recording() { return S().recording; }
void CutInterpolation() {}
void CutCameraInterpolation() {}

// Frame skipping: the game's logic runs a fixed step per tick (60 a second); a tick that came in
// late does its logic but neither renders nor presents, so the game keeps its speed when the Vita
// can't draw every tick. Never two skipped ticks in a row.
uint64_t g_last_present_us = 0;
bool     g_skipping_tick = false;

bool RenderList(const DisplayList &list, float, const RenderOptions &options) {
    TraceFirst("RenderList", g_trace_render_list,
               options.canonical ? "(canonical)" : options.present ? "(display, present)" : "(display)");
    if (!S().ready || S().in_frame) {
        return false;
    }
    auto found = g_lists.find(&list);
    if (found == g_lists.end()) {
        return false;
    }
    if (options.canonical) {
        // Skip this tick's picture while the GL thread is still on the last one (or, without the
        // thread, when the tick came in late).
        if (g_worker_on) {
            g_ticks_since_render++;
            g_skipping_tick = !g_tick_shown || g_canonical_inflight.load() > 1;
            if (!g_skipping_tick) g_ticks_since_render = 0;
        } else {
            g_skipping_tick = g_vita_tick_late && !g_skipped_last;
        }
        if (g_skipping_tick && g_worker_on) g_busy_skips++;
        g_skipped_last = g_skipping_tick;
        if (g_skipping_tick) {
            g_skipped_ticks_window++;
            return true;
        }
        std::shared_ptr<Commands> commands = found->second;
        g_canonical_inflight++;
        const float dyn = t_dyn;
        const int   flip_target = g_tick_vcount != 0 ? g_tick_vcount + g_flip_latency.load() : 0;
        GlEnqueue([commands, dyn, flip_target] {
            struct Done { ~Done() { g_canonical_inflight--; } } done;
            t_dyn = dyn;
            g_gl_flip_target = flip_target;
            const uint64_t canonical_start = sceKernelGetProcessTimeWide();
            g_frame_start_us.store(canonical_start);
            {
                GlLock lock(g_gl_mutex);
                StartTickImage();
            }
            Run(*commands, false);
            GlLock lock(g_gl_mutex);
            g_frame_render_us.store(static_cast<uint32_t>(sceKernelGetProcessTimeWide() - canonical_start));
            if ((g_canonical_renders & 63) == 63) {
                const uint64_t wait_start = sceKernelGetProcessTimeWide();
                glFinish();
                const double waited = static_cast<double>(sceKernelGetProcessTimeWide() - wait_start);
                const double ema = g_gpu_wait_ema_us.load();
                g_gpu_wait_ema_us.store(static_cast<uint32_t>(ema == 0 ? waited : ema + (waited - ema) * 0.3));
            }
            S().prof_canonical_us += sceKernelGetProcessTimeWide() - canonical_start;
            ++g_canonical_renders;
            // Pictures of the tick image for checking on hardware: L + R + Select saves shot_1, shot_2, ...;
            // shot_latest is refreshed every ~30 s.
            static bool combo_was_down = false;
            static int  shots_taken = 0;
            SceCtrlData pad{};
            sceCtrlPeekBufferPositive(0, &pad, 1);
            const unsigned combo = SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_SELECT;
            const bool combo_down = (pad.buttons & combo) == combo;
            if (combo_down && !combo_was_down) {
                char shot[32];
                std::snprintf(shot, sizeof shot, "shot_%d", ++shots_taken);
                DumpTarget(Resolve(kMainTarget), shot);
                std::fprintf(stderr, "gfx: %s: tick %d, %u commands:\n", shot, g_canonical_renders,
                             static_cast<unsigned>(commands->size()));
                int index = 0;
                for (const Command &c : *commands) {
                    if (index < 600) DescribeCommand(c, index);
                    index++;
                }
                BindTarget(Resolve(kMainTarget));
                ShowToast("SCREENSHOT SAVED");
            }
            combo_was_down = combo_down;
            static bool winding_was_down = false;
            const unsigned winding = SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_LEFT;
            const bool winding_down = (pad.buttons & winding) == winding;
            if (winding_down && !winding_was_down) {
                g_shadows_on = !g_shadows_on;
                SaveShadowsSetting();
                std::fprintf(stderr, "gfx: shadows now %s (tick %d)\n", g_shadows_on ? "on" : "off", g_canonical_renders);
                ShowToast(g_shadows_on ? "SHADOWS: ON" : "SHADOWS: OFF");
            }
            winding_was_down = winding_down;
            static bool aspect_was_down = false;
            const unsigned aspect = SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_RIGHT;
            const bool aspect_down = (pad.buttons & aspect) == aspect;
            if (aspect_down && !aspect_was_down) {
                g_wide = !g_wide;
                SaveAspectSetting();
                S().bound_fbo = ~0u;
                std::fprintf(stderr, "gfx: picture now %s (tick %d)\n", g_wide ? "wide" : "4:3", g_canonical_renders);
                ShowToast(g_wide ? "PICTURE: WIDE" : "PICTURE: 4:3");
            }
            aspect_was_down = aspect_down;
            static bool fps_was_down = false;
            const unsigned fps_combo = SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_DOWN;
            const bool fps_down = (pad.buttons & fps_combo) == fps_combo;
            if (fps_down && !fps_was_down) {
                g_allow_60 = !g_allow_60;
                SaveFpsSetting();
                std::fprintf(stderr, "gfx: frame rate now %s (tick %d)\n", g_allow_60 ? "60 where possible" : "30", g_canonical_renders);
                ShowToast(g_allow_60 ? "FRAME RATE: 60 WHERE POSSIBLE" : "FRAME RATE: 30");
            }
            fps_was_down = fps_down;
            // Experiments: L + R + Up cycles; every 2 s the pictures a second under the one running.
            static bool exp_was_down = false;
            static unsigned long long exp_window = 0;
            static int exp_pictures = 0;
            const unsigned exp_combo = SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER | SCE_CTRL_UP;
            const bool exp_down = (pad.buttons & exp_combo) == exp_combo;
            const unsigned long long exp_now = sceKernelGetProcessTimeWide();
            if (exp_down && !exp_was_down) {
                g_perf_mode = !g_perf_mode;
                SavePerfSetting();
                std::fprintf(stderr, "gfx: performance mode now %s (tick %d)\n", g_perf_mode ? "on" : "off", g_canonical_renders);
                ShowToast(g_perf_mode ? "PERFORMANCE MODE: ON" : "PERFORMANCE MODE: OFF");
                exp_window = exp_now;
                exp_pictures = 0;
            }
            exp_was_down = exp_down;
            exp_pictures++;
            if (exp_window == 0) exp_window = exp_now;
            if (exp_now - exp_window >= 2000000) {
                if (false) std::fprintf(stderr, "experiment %d (%s): %.1f pictures a second\n", g_experiment.load(),
                             kExperimentNames[g_experiment], exp_pictures * 1e6 / (exp_now - exp_window));
                exp_window = exp_now;
                exp_pictures = 0;
            }
            if (false && g_canonical_renders % 900 == 0) { // was a hitch every ~30 s: L + R + Select instead
                DumpTarget(Resolve(kMainTarget), "shot_latest");
                BindTarget(Resolve(kMainTarget));
            }
            if (g_canonical_renders == -1) {
                std::fprintf(stderr, "gfx: tick %d, %u commands:\n", g_canonical_renders,
                             static_cast<unsigned>(commands->size()));
                int index = 0;
                for (const Command &c : *commands) {
                    if (index < 400) DescribeCommand(c, index);
                    index++;
                }
                char name[32];
                std::snprintf(name, sizeof name, "shot%d_main", g_canonical_renders);
                DumpTarget(Resolve(kMainTarget), name);
                for (const auto &[target_name, handle] : S().named) {
                    std::snprintf(name, sizeof name, "shot%d_rt%lu", g_canonical_renders, static_cast<unsigned long>(handle));
                    std::fprintf(stderr, "gfx: target %lu is \"%s\"\n", static_cast<unsigned long>(handle), target_name.c_str());
                    DumpTarget(Resolve(handle), name);
                }
            }
        });
        return true;
    }
    if (g_skipping_tick && options.present) {
        return true; // this tick isn't shown (see the frame skipping above)
    }
    // A display render: the tick image, with a host list or overlay drawn over it on a copy.
    std::shared_ptr<Commands> over;
    if (options.host) {
        over = found->second;
    } else if (options.overlay != nullptr) {
        if (auto overlay = g_lists.find(options.overlay); overlay != g_lists.end()) over = overlay->second;
    }
    const bool present = options.present && !g_skipping_tick;
    GlEnqueue([over, present] {
    GlLock lock(g_gl_mutex);
    VglTexture *image = Resolve(kMainTarget);
    if (over != nullptr && !over->empty()) {
        const int32_t w = static_cast<int32_t>(S().config.logical_width), h = static_cast<int32_t>(S().config.logical_height);
        ExecBlit(kMainTarget, {0, 0, w, h}, S().display, {0, 0, w, h}, Filter::Nearest);
        S().main_override = S().display;
        Run(*over, true);
        S().main_override = kNullTexture;
        image = Resolve(S().display);
    }
    if (present) {
        PresentImage(image);
        g_last_present_us = sceKernelGetProcessTimeWide();
        NoteFramePresented();
    }
    });
    return true;
}

bool PresentCanonical() {
    TraceFirst("PresentCanonical", g_trace_present_canonical);
    if (g_skipping_tick) return true;
    GlEnqueue([] {
        GlLock lock(g_gl_mutex);
        PresentImage(Resolve(kMainTarget));
        g_last_present_us = sceKernelGetProcessTimeWide();
        NoteFramePresented();
    });
    return true;
}
DisplayListStats ListStats(const DisplayList &) { return {}; }

} // namespace gfx
