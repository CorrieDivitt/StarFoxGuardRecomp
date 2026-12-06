// Star Fox Guard: the game-specific side of the runtime (built through CT_EXTRA_SOURCES).
// The patch scripts in tools/runtime_patches come from CaptainToadRecomp and call a few functions that
// project implemented in its ct_frame.cpp and ct_prompts.cpp. The ct_ names are kept so the inherited
// patch text applies unchanged; game hooks (hook_<address>, listed in profiles/star-fox-guard-usa-v0.json)
// go in this file.
#include <cstdint>
#include <string>
#include <cstdlib>
#include "runtime.h"
#include "savestate.h"

namespace ss { void ct_service(Cpu* c); }  // savestate.cpp, Captain Toad additions (tools/patch_runtime.py)

// ---------------------------------------------------------------- frame start and save states
// USA v0 0x0236BC94 is the first thing the main loop (thread "MainLoop", 0236CB68) calls in every frame,
// from 0x0236CBA4: it waits for the frame and presents the previous one (0236BD8C -> 026AC380, which
// swaps the TV and GamePad buffers); the frame's jobs come after it, and the previous frame's jobs have
// all been waited for (02545C1C) before it. Its entry is where save states are made and loaded
// (savestate.cpp ss::ct_service): the main thread is there every frame with the same call chain and the
// other threads can be parked. The init checklist (0236B634) calls it once as well: that call is left
// alone (another call chain).
extern "C" __attribute__((weak)) void f_0236BC94_orig(Cpu* c);
// PARKED 2026-12-06: saving works, but a load needs every paused game task (a coroutine = a native host
// stack) to be paused at the same place as in the save, which a restarted game never is and the running
// game rarely is (HANDOFF 2u). Off until tasks can resume from saved data; SFG_SAVE_STATES=1 turns it on.
extern "C" bool ct_save_states_available() { return f_0236BC94_orig != nullptr && std::getenv("SFG_SAVE_STATES") != nullptr; }
extern "C" void hook_0236BC94(Cpu* c) {
    static const bool enabled = ct_save_states_available();  // hotkeys and automatic saves too, not only the Saves tab
    if (enabled && c->lr == 0x0236CBA8u) ss::ct_service(c);  // the main loop's call (from 0236CBA4)
    f_0236BC94_orig(c);
}

// Star Fox Guard's host-side state for save states (section 'SFGH' in savestate.cpp): the game's task
// coroutines (threads.cpp, tools/patch_runtime.py), the locked cache and the tiling apertures
// (sfg_hle.cpp). A save waits (the reference retries it on the next frames) until no task runs and no
// aperture is open.
bool sfg_co_ss_ready(std::string& why);
void sfg_co_ss_save(ss::Writer& w);
bool sfg_co_ss_check(ss::Reader& r, std::string& why);
void sfg_co_ss_load(ss::Reader& r);
void sfg_lc_ss_save(ss::Writer& w);
bool sfg_lc_ss_check(ss::Reader& r, std::string& why);
void sfg_lc_ss_load(ss::Reader& r);
bool sfg_ap_ss_ready(std::string& why);
constexpr uint32_t kSfgStateVersion = 1;
bool sfg_ss_ready(std::string& why) { return sfg_co_ss_ready(why) && sfg_ap_ss_ready(why); }
void sfg_ss_save(ss::Writer& w) {
    w.u32(kSfgStateVersion);
    sfg_co_ss_save(w);
    sfg_lc_ss_save(w);
}
bool sfg_ss_check(ss::Reader r, std::string& why) {
    if (r.at_end()) { why = "made by an older build (no Star Fox Guard task data)"; return false; }
    if (r.u32() != kSfgStateVersion) { why = "made by another build (Star Fox Guard task data version)"; return false; }
    return sfg_co_ss_check(r, why) && sfg_lc_ss_check(r, why);
}
void sfg_ss_load(ss::Reader r) {
    r.u32();
    sfg_co_ss_load(r);
    sfg_lc_ss_load(r);
    LOG("[sfg-ss] tasks, locked cache and apertures restored");
}

// No camera or aspect hook yet: the picture keeps the game's own 16:9 shape.
extern "C" bool ct_camera_hook_available() { return false; }

// Save-state thread matching: no return addresses are known to be equivalent in this game.
extern "C" uint32_t ct_equivalent_return(uint32_t lr) { return lr; }

// Button-prompt font replacement (Captain Toad's font archive): nothing to replace in this game.
namespace ct_prompts {
std::string font_for(const std::string&, const std::string&) { return {}; }
}

// Diagnostic: with WWHD_TRACE_FUNCS=1 the reference keeps the last function entries of every thread
// and writes them on a crash (and, by our core.py entry, when the game quits). A game that hangs does
// neither, so the list is also written every 5 seconds to captures/trace_dump.txt: after closing a
// stuck game the file shows where each thread was.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
void trace_dump(FILE* f, unsigned last);  // reference: trace.cpp
namespace {
const bool g_sfg_trace_writer = [] {
    if (!std::getenv("WWHD_TRACE_FUNCS")) return false;
    std::thread([] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            if (FILE* f = std::fopen("captures/trace_dump.tmp", "w")) {
                trace_dump(f, 400);
                std::fclose(f);
                std::remove("captures/trace_dump.txt");
                std::rename("captures/trace_dump.tmp", "captures/trace_dump.txt");
            }
        }
    }).detach();
    return true;
}();
}

// Diagnostic (SFG_SCENE_LOG=1), every 2 s: archive reads (FSReadFileWithPos, sfg_hle.cpp) in that time,
// the loading script's loader state (10351B58: 1 = waiting for the camera, 4 = done), the camera selector
// (10322A70: 1 = the special camera at 1030CF90) and index (103C1BB0), and the active camera's state
// (+0x3F0; the loader moves on at 5). USA v0 addresses (02367E9C, 02317ED8).
#include <atomic>
#include "runtime.h"
extern std::atomic<uint64_t> g_sfg_read_bytes, g_sfg_read_calls;
namespace gfxvk { void sfg_r8_report(void (*cb)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint64_t)); }  // surfaces.cpp
#include <map>
#include <algorithm>
namespace {
const bool g_sfg_scene_log = [] {
    if (!std::getenv("SFG_SCENE_LOG")) return false;
    std::thread([] {
        uint64_t bytes = 0, calls = 0;
        for (int t = 2; t <= 1200; t += 2) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            const uint64_t b = g_sfg_read_bytes.load(), n = g_sfg_read_calls.load();
            const uint32_t sel = ld32(0x10322A70u), idx = ld32(0x103C1BB0u);
            const uint32_t cam = sel ? 0x1030CF90u : 0x1030DCB0u + idx * 0xD20u;
            LOG("[sfg-load] t=%4ds read %6.2f MB in %5llu calls | loader %u | camera %s %u state %u", t, (b - bytes) / 1048576.0,
                (unsigned long long)(n - calls), ld32(0x10351B58u), sel ? "special" : "slot", sel ? 11u : idx, ld32(cam + 0x3F0));
            bytes = b, calls = n;
            {  // R8 textures drawn (movie frame planes?): uses in these 2 s and a fingerprint of their memory
                static std::map<uint32_t, uint64_t> last;
                gfxvk::sfg_r8_report([](uint32_t a, uint32_t w, uint32_t h, uint32_t pitch, uint32_t tile, uint64_t uses) {
                    uint32_t fp = 2166136261u;
                    const uint32_t bytes = std::min<uint32_t>(pitch * h, 4u << 20);
                    for (uint32_t i = 0; i < bytes; i += 61) fp = (fp ^ ld8(a + i)) * 16777619u;
                    LOG("[sfg-r8] %08X %ux%u pitch %u tile %u: %llu uses (+%llu), memory fingerprint %08X", a, w, h, pitch, tile,
                        (unsigned long long)uses, (unsigned long long)(uses - last[a]), fp);
                    last[a] = uses;
                });
            }
            if (t == 10 || t == 30) {  // the special camera object as Cemu's memory view shows it (16 bytes a row)
                for (uint32_t a = 0x1030CF60u; a < 0x1030D3C0u; a += 16)
                    LOG("[sfg-cam] %08X: %08X %08X %08X %08X", a, ld32(a), ld32(a + 4), ld32(a + 8), ld32(a + 12));
            }
        }
    }).detach();
    return true;
}();
}
