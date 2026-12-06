// Star Fox Guard: the game-specific side of the runtime (built through CT_EXTRA_SOURCES).
// The patch scripts in tools/runtime_patches come from CaptainToadRecomp and call a few functions that
// project implemented in its ct_frame.cpp and ct_prompts.cpp. Star Fox Guard has no hooks yet, so each
// of them answers "not available" here. The ct_ names are kept so the inherited patch text applies
// unchanged; game hooks (hook_<address>, listed in profiles/star-fox-guard-usa-v0.json) go in this file.
#include <cstdint>
#include <string>

// Save states need a per-frame hook in the game (none identified yet): the Saves tab says so.
extern "C" bool ct_save_states_available() { return false; }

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

// Diagnostic (SFG_SCRATCH_LOG=1, default on): the engine's per-core scratch allocator. A block is
// freed only by the core that allocated it (the free ignores addresses outside the caller's block),
// so a job that allocates on one core and frees on another leaks. Each allocation is remembered with
// its core, thread and caller; a free from another core is logged, and when an allocation fails the
// blocks still held are listed.
#include <algorithm>
#include <map>
#include <string>
#include <mutex>
#include "runtime.h"
extern "C" __attribute__((weak)) void f_02197DB4_orig(Cpu* c);
extern "C" __attribute__((weak)) void f_02197FF8_orig(Cpu* c);
namespace {
struct ScratchRec { uint32_t size, lr, thread, core; };
std::mutex g_scratch_m;
std::map<uint32_t, ScratchRec> g_scratch;
int g_scratch_lines = 0;
}
extern "C" void hook_02197DB4(Cpu* c) {
    const uint32_t size = c->r[3], lr = c->lr, core = c->core, thread = threads::current_thread();
    f_02197DB4_orig(c);
    const uint32_t r = c->r[3];
    std::lock_guard<std::mutex> lk(g_scratch_m);
    if (r) {
        static bool first[4];
        if (!first[core & 3]) { first[core & 3] = true; LOG("[sfg-scratch] core %u: first block %08X (%X bytes, thread %08X, lr %08X)", core, r, size, thread, lr); }
        g_scratch[r] = {size, lr, thread, core};
        return;
    }
    // the same refusal again (a retry loop): count it, log every 1000th
    static uint32_t last_core = ~0u, last_size = 0, last_lr = 0, repeats = 0;
    if (core == last_core && size == last_size && lr == last_lr) {
        if (++repeats % 1000 == 0) LOG("[sfg-scratch] core %u: the same refusal %u times", core, repeats);
        return;
    }
    last_core = core, last_size = size, last_lr = lr, repeats = 0;
    if (g_scratch_lines > 60) return;
    g_scratch_lines++;
    {  // the core's control block: 6 bitmap words, +0x18 base, +0x1C, +0x20 capacity
        const uint32_t cb = core < 3 ? ld32(0x10120000u - 0x1088u + 4 * core) : 0;
        std::string name = mem::read_cstr(ld32(thread + 0x5C0));
        if (cb)
            LOG("[sfg-scratch] core %u block %08X: bits %08X %08X %08X %08X %08X %08X base %08X +1C %08X cap %08X; thread name '%s'",
                core, cb, ld32(cb), ld32(cb + 4), ld32(cb + 8), ld32(cb + 12), ld32(cb + 16), ld32(cb + 20), ld32(cb + 0x18), ld32(cb + 0x1C),
                ld32(cb + 0x20), name.c_str());
        else LOG("[sfg-scratch] core %u has no control block", core);
    }
    uint32_t held = 0;
    for (auto& [a, s] : g_scratch) if (s.core == core) held += s.size;
    LOG("[sfg-scratch] core %u: %X bytes refused (thread %08X, lr %08X); this core holds %X bytes in %zu blocks:", core, size, thread, lr, held,
        (size_t)std::count_if(g_scratch.begin(), g_scratch.end(), [&](auto& e) { return e.second.core == core; }));
    for (auto& [a, s] : g_scratch)
        if (s.core == core && g_scratch_lines++ < 60)
            LOG("[sfg-scratch]   %08X  %5X bytes  thread %08X  lr %08X", a, s.size, s.thread, s.lr);
}
extern "C" void hook_02197FF8(Cpu* c) {
    const uint32_t a = c->r[3], core = c->core, lr = c->lr;
    f_02197FF8_orig(c);
    std::lock_guard<std::mutex> lk(g_scratch_m);
    auto it = g_scratch.find(a);
    if (it == g_scratch.end()) return;
    if (it->second.core != core) {
        if (g_scratch_lines++ < 60)
            LOG("[sfg-scratch] %08X (%X bytes) allocated on core %u by thread %08X (lr %08X), freed on core %u by thread %08X (lr %08X): leaked",
                a, it->second.size, it->second.core, it->second.thread, it->second.lr, core, threads::current_thread(), lr);
        return;  // the game ignored it too: it stays held
    }
    g_scratch.erase(it);
}
