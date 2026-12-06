"""Prepare the reference game runtime (renderer, audio, input) for Captain Toad's generated code.

The reference runtime names the Wind Waker HD executable and calls Wind Waker HD guest functions
from its game-specific features. This script points the loader at PRJ_031.rpx and writes weak stubs
for those guest symbols, following nsmbu-recomp tools/recomp/guest_stubs.py (MPL-2.0). A stub that
runs stops through ppc_unimplemented instead of executing unrelated Captain Toad code.
"""
from pathlib import Path
import argparse
import re
import subprocess
import sys

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('upstream', type=Path)
parser.add_argument('--gen', type=Path, default=Path('build/gen'), help='generated Captain Toad code')
args = parser.parse_args()
runtime = args.upstream / 'runtime'

# The reference's own extensions (tools/setup_reference.sh): a checkout reset since then would otherwise
# build without strict HLE and recompile without the profile's hooks. Both are idempotent.
for _tool in ('patch_reference.py', 'patch_diagnostic.py'):
    subprocess.run([sys.executable, str(Path(__file__).resolve().parent / _tool), str(args.upstream)], check=True)

# Exact-text changes, one module per area (tools/runtime_patches). Each reference file belongs to one
# area, so its changes apply in the order written there.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from runtime_patches import android, core, graphics, ui  # noqa: E402
REPLACEMENTS = {}
for _area in (core, graphics, ui, android):
    _shared = REPLACEMENTS.keys() & _area.REPLACEMENTS.keys()
    if _shared:
        raise SystemExit(f'{_area.__name__} changes files another area changes: {", ".join(sorted(_shared))}')
    REPLACEMENTS.update(_area.REPLACEMENTS)

# Exports that read state private to a reference source file are appended to that file.
APPENDS = {
    'src/threads.cpp': '''
// ---- Captain Toad additions (StarFoxGuardRecomp tools/patch_runtime.py): OSCoroutine
// A coroutine is a saved set of registers; OSSwitchCoroutine(from, to) saves the running context into
// `from` and continues wherever `to` was saved (or at the entry OSInitCoroutine gave it). PlatinumGames'
// job system runs every job as one. Translated code keeps its state on the host stack, so each guest
// context here is a host stack: a host thread that runs only while it holds the baton. A switch hands
// the baton to the target's host thread (started on first use) and waits for its own turn. The thread
// that runs a context always acts as the guest thread that switched to it (its OSThread, its core).
// A context re-initialised while parked starts over at its new entry (its old host frames are unwound).
namespace sfg_co {
constexpr uint32_t kRestart = 0x5FC0C0DEu;  // GuestExit value that unwinds a parked context
struct Ctx {
    std::mutex m;
    std::condition_variable cv;
    bool go = false;           // this context holds the baton
    bool coroutine = false;    // a host thread of ours (else a guest thread's own stack)
    bool restart = false;      // start over at entry/stack when next resumed
    uint32_t entry = 0, stack = 0;
    HostThread* ht = nullptr;  // the guest thread to act as when it runs
    Cpu* cpu = nullptr;        // this context's registers
    // save states: whether this context's host thread is running guest code now (a guest thread's own
    // stack: it is at home; a coroutine: it holds the baton) and whether a coroutine's entry returned
    std::atomic<bool> active{false};
    std::atomic<bool> done{false};
    uint32_t id = 0;  // a coroutine: the OSCoroutine it was made for (its identity in save states)
};
static std::mutex g_m;
static std::vector<Ctx*> g_all;  // every context ever made (under g_m)
static std::unordered_map<uint32_t, Ctx*> g_saved;                          // OSCoroutine -> context saved in it
static std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> g_init;  // OSCoroutine -> entry, stack
static thread_local Ctx* t_ctx = nullptr;
static std::atomic<int> g_threads{0};

static void adopt(Ctx* x) {  // on x's host thread, before it runs guest code
    t_self = x->ht;
    t_cpu = x->cpu;
    x->cpu->thread = x->ht;
    if (x->ht) x->cpu->core = x->ht->holds_core ? x->ht->held_core : x->ht->core;
}
static void wait_turn(Ctx* x) {
    std::unique_lock<std::mutex> lk(x->m);
    x->cv.wait(lk, [&] { return x->go; });
}
static void give_turn(Ctx* x, HostThread* who) {
    {
        std::lock_guard<std::mutex> lk(x->m);
        x->ht = who;
        x->go = true;
    }
    x->cv.notify_one();
}
static void run(Ctx* x) {
    host::set_thread_name("coroutine");
    for (;;) {
        wait_turn(x);
        adopt(x);
        x->cpu->r[1] = x->stack;
        x->restart = false;
        x->done = false;
        x->active = true;
        try {
            guest_call(x->cpu, x->entry);
            LOG("[sfg-co] coroutine entry %08X returned; context parked", x->entry);
        } catch (const GuestExit& e) {
            if (e.value != kRestart) throw;
        }
        // parked for good unless re-initialised: wait for a restart request
        if (!x->restart) {
            x->done = true;
            x->active = false;
            std::unique_lock<std::mutex> lk(x->m);
            x->go = false;
            x->cv.wait(lk, [&] { return x->go && x->restart; });
        }
    }
}
#ifdef _WIN32
static DWORD WINAPI run_win(void* p) { run((Ctx*)p); return 0; }
#else
static void* run_posix(void* p) { run((Ctx*)p); return nullptr; }
#endif
static void start(Ctx* x) {
    const int n = ++g_threads;
    if (n <= 8 || (n & (n - 1)) == 0) LOG("[sfg-co] coroutine host thread %d (entry %08X)", n, x->entry);
#ifdef _WIN32
    HANDLE h = CreateThread(nullptr, 64 << 20, run_win, x, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!h) fatal("cannot create a coroutine host thread (error=%lu)", GetLastError());
    CloseHandle(h);
#else
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64 << 20);
    pthread_t pt;
    pthread_create(&pt, &attr, run_posix, x);
    pthread_attr_destroy(&attr);
    pthread_detach(pt);
#endif
}
}  // namespace sfg_co

// (coroutine, entry, stack top)
HLE(coreinit, OSInitCoroutine) {
    using namespace sfg_co;
    std::lock_guard<std::mutex> lk(g_m);
    g_init[arg(c, 0)] = {arg(c, 1), arg(c, 2)};
    auto it = g_saved.find(arg(c, 0));
    if (it != g_saved.end() && !it->second->coroutine) g_saved.erase(it);  // a guest thread's own stack cannot start over
}
// (current, next)
HLE(coreinit, OSSwitchCoroutine) {
    using namespace sfg_co;
    const uint32_t from = arg(c, 0), to = arg(c, 1);
    if (!t_ctx) {
        t_ctx = new Ctx();
        t_ctx->cpu = c;
        t_ctx->active = true;
        std::lock_guard<std::mutex> lk(g_m);
        g_all.push_back(t_ctx);
    }
    Ctx* me = t_ctx;
    HostThread* who = t_self;
    Ctx* target = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_m);
        if (from) g_saved[from] = me;
        auto in = g_init.find(to);
        auto it = g_saved.find(to);
        if (it != g_saved.end()) target = it->second;
        if (in != g_init.end()) {  // initialised since it was last saved (or never saved): start at the entry
            if (!target || !target->coroutine) {
                target = new Ctx();
                target->coroutine = true;
                target->id = to;
                target->cpu = new Cpu(*c);  // r2, r13, GQRs and FPSCR as the caller has them
                target->entry = in->second.first;
                target->stack = in->second.second;
                g_saved[to] = target;
                g_all.push_back(target);
                g_init.erase(in);
                me->go = false;
                me->active = false;
                start(target);
                give_turn(target, who);
                goto wait;
            }
            target->entry = in->second.first;
            target->stack = in->second.second;
            target->restart = true;
            *target->cpu = *c;
            g_init.erase(in);
        }
    }
    if (!target) {
        LOG("[sfg-co] OSSwitchCoroutine(%08X, %08X): nothing saved in the target; returning", from, to);
        return;
    }
    if (target == me) return;
    me->go = false;
    me->active = false;
    give_turn(target, who);
wait:
    wait_turn(me);
    adopt(me);
    me->active = true;
    if (me->restart) throw GuestExit{kRestart};
}

// Save states (StarFoxGuardRecomp, runtime/sfg_frame.cpp sfg_ss_*). A coroutine's host stack cannot be
// saved, so a state is made only at the frame start with every guest thread on its own stack and every
// coroutine suspended in OSSwitchCoroutine (or finished). Each suspended coroutine's registers are
// saved; loading into the running game needs the same coroutine suspended at the same place (stack
// pointer, return address and guest back chain, as threads.cpp same_chain demands of parked threads),
// so its host frames are the saved ones and only its registers and guest memory change.
namespace sfg_co {
struct CoRec { uint32_t id, entry, stack; uint8_t done, active, pad[2]; Cpu cpu; };
static const char* kWaitKinds[] = {"-", "mutex", "event", "msg-send", "msg-recv", "sleepq", "join", "rdv", "sleep", "service", "entry"};
// a running coroutine is safe to save when the guest thread it runs as is parked in an HLE wait
// (MainUpdate rests inside a task, waiting for the main thread's event, at every frame start)
static bool parked(Ctx* x) { return x->ht && x->ht->wst.load() == kParked && x->ht->wait_kind != W_ENTRY; }
}
bool sfg_co_ss_ready(std::string& why) {
    using namespace sfg_co;
    std::lock_guard<std::mutex> lk(g_m);
    for (Ctx* x : g_all) {
        if (!x->coroutine || !x->active.load() || parked(x)) continue;
        HostThread* t = x->ht;
        char buf[300];
        snprintf(buf, sizeof buf, "game task %08X (entry %08X) lr %08X sp %08X as thread %s is running", x->id, x->entry, x->cpu->lr,
                 x->cpu->r[1], t ? threads::thread_name(t).c_str() : "?");
        why = buf;
        static int logged = 0;
        if (logged++ < 3) {
            LOG("[sfg-ss] save refused: %s", buf);
            for (Ctx* y : g_all)
                if (y->coroutine)
                    LOG("[sfg-ss]   task %08X entry %08X active %d done %d lr %08X sp %08X thread %s %s", y->id, y->entry, (int)y->active.load(),
                        (int)y->done.load(), y->cpu->lr, y->cpu->r[1], y->ht ? threads::thread_name(y->ht).c_str() : "-",
                        y->ht && parked(y) ? kWaitKinds[y->ht->wait_kind < 11 ? y->ht->wait_kind : 0] : "");
        }
        return false;
    }
    return true;
}
void sfg_co_ss_save(ss::Writer& w) {
    using namespace sfg_co;
    std::lock_guard<std::mutex> lk(g_m);
    std::vector<CoRec> recs;
    for (Ctx* x : g_all) {
        if (!x->coroutine) continue;
        CoRec r{};
        r.id = x->id, r.entry = x->entry, r.stack = x->stack, r.done = x->done ? 1 : 0, r.active = x->active ? 1 : 0;
        r.cpu = *x->cpu;
        r.cpu.thread = nullptr;
        recs.push_back(r);
    }
    std::sort(recs.begin(), recs.end(), [](auto& a, auto& b) { return a.id < b.id; });
    w.u32((uint32_t)recs.size());
    for (auto& r : recs) w.pod(r);
    // which coroutine is saved in which OSCoroutine (guest threads' own stacks left out: they are stale)
    std::vector<std::pair<uint32_t, uint32_t>> map;
    for (auto& [key, x] : g_saved) if (x->coroutine) map.push_back({key, x->id});
    std::sort(map.begin(), map.end());
    w.u32((uint32_t)map.size());
    for (auto& [k, id] : map) { w.u32(k); w.u32(id); }
    std::vector<std::pair<uint32_t, std::pair<uint32_t, uint32_t>>> init(g_init.begin(), g_init.end());
    std::sort(init.begin(), init.end());
    w.u32((uint32_t)init.size());
    for (auto& [k, v] : init) { w.u32(k); w.u32(v.first); w.u32(v.second); }
    LOG("[sfg-ss] saved %zu tasks", recs.size());
}
static sfg_co::Ctx* sfg_co_by_id(uint32_t id) {
    for (sfg_co::Ctx* x : sfg_co::g_all) if (x->coroutine && x->id == id) return x;
    return nullptr;
}
// all threads parked, the snapshot's memory readable through ss::snap_ld32 (same_chain)
bool sfg_co_ss_check(ss::Reader& r, std::string& why) {
    using namespace sfg_co;
    const uint32_t n = r.u32();
    if (!r.ok || n > 4096) { why = "corrupt task section"; return false; }
    std::vector<CoRec> recs(n);
    for (auto& x : recs) r.bytes(&x, sizeof x);
    const uint32_t nm = r.u32();
    if (!r.ok || nm > 65536 || !r.bytes(nullptr, size_t(nm) * 8)) { why = "corrupt task section"; return false; }
    const uint32_t ni = r.u32();
    if (!r.ok || ni > 65536 || !r.bytes(nullptr, size_t(ni) * 12)) { why = "corrupt task section"; return false; }
    std::lock_guard<std::mutex> lk(g_m);
    char buf[240];
    for (auto& s : recs) {
        if (s.done) continue;  // finished in the save: the game initialises it again before using it
        Ctx* x = sfg_co_by_id(s.id);
        if (!x || x->done || x->active.load() != (bool)s.active) {
            snprintf(buf, sizeof buf, "game task %08X: %s in the save, %s here", s.id, s.active ? "waiting inside" : "paused",
                     !x ? "missing" : x->done ? "finished" : x->active ? "waiting inside" : "paused");
            why = buf;
            return false;
        }
        if (!same_chain(*x->cpu, s.cpu)) {
            snprintf(buf, sizeof buf, "game task %08X is at a different place (lr %08X sp %08X, saved lr %08X sp %08X)", s.id, x->cpu->lr,
                     x->cpu->r[1], s.cpu.lr, s.cpu.r[1]);
            why = buf;
            return false;
        }
    }
    return true;
}
void sfg_co_ss_load(ss::Reader& r) {
    using namespace sfg_co;
    const uint32_t n = r.u32();
    std::vector<CoRec> recs(n);
    for (auto& x : recs) r.bytes(&x, sizeof x);
    std::lock_guard<std::mutex> lk(g_m);
    const uint32_t nm = r.u32();
    std::vector<std::pair<uint32_t, uint32_t>> map(nm);
    for (auto& [k, id] : map) { k = r.u32(); id = r.u32(); }
    const uint32_t ni = r.u32();
    g_init.clear();
    for (uint32_t i = 0; i < ni && r.ok; i++) {
        const uint32_t k = r.u32(), e = r.u32(), st = r.u32();
        g_init[k] = {e, st};
    }
    for (auto& s : recs) {
        if (s.done) continue;
        Ctx* x = sfg_co_by_id(s.id);  // checked: the same task, waiting or paused at the same place
        Cpu keep = *x->cpu;
        *x->cpu = s.cpu;
        x->cpu->thread = keep.thread;  // the guest thread it acts as stays (adopt() sets it again on resume)
        x->cpu->core = keep.core;
        x->entry = s.entry, x->stack = s.stack;
    }
    // the saved OSCoroutine -> task map (coroutines that exist here; guest threads' own stacks stay)
    for (auto it = g_saved.begin(); it != g_saved.end();) it = it->second->coroutine ? g_saved.erase(it) : std::next(it);
    for (auto& [k, id] : map)
        if (Ctx* x = sfg_co_by_id(id)) g_saved[k] = x;
    LOG("[sfg-ss] restored %u tasks", n);
}

// OSCondition (StarFoxGuardRecomp). OSWaitCond(cond, mutex): release the mutex (all levels), sleep until
// the next OSSignalCond, take the mutex back at the same depth. OSSignalCond wakes every waiter, as on
// Cafe OS. A signal sent between the release and the sleep is not lost: the waiter takes a ticket first.
struct HCond {
    std::mutex m;
    std::condition_variable cv;
    uint64_t seq = 0;
};
static ObjTable<HCond> g_conds;
HLE(coreinit, OSInitCond) {
    HCond* k = g_conds.get(arg(c, 0));
    { std::lock_guard<std::mutex> lk(k->m); k->seq++; }
    k->cv.notify_all();
}
HLE(coreinit, OSSignalCond) {
    HCond* k = g_conds.get(arg(c, 0));
    { std::lock_guard<std::mutex> lk(k->m); k->seq++; }
    k->cv.notify_all();
}
HLE(coreinit, OSWaitCond) {
    const uint32_t cond = arg(c, 0), m = arg(c, 1);
    HCond* k = g_conds.get(cond);
    uint64_t ticket;
    { std::lock_guard<std::mutex> lk(k->m); ticket = k->seq; }
    HMutex* mx = g_mutexes.get(m);
    int depth;
    {
        std::lock_guard<std::mutex> lk(mx->m);
        depth = mx->count > 0 ? mx->count : 1;
        mx->count = 1;  // mutex_unlock below then releases it completely
    }
    st32(m + 0x20, 0);
    st32(m + 0x1C, 0);
    mutex_unlock(m);
    {
        std::unique_lock<std::mutex> lk(k->m);
        park_wait(lk, k->cv, [&] { return k->seq != ticket; }, W_EVENT, cond);
    }
    mutex_lock(m);
    { std::lock_guard<std::mutex> lk(mx->m); mx->count = depth; }
    st32(m + 0x20, depth);
    st32(m + 0x1C, threads::current_thread());
}
// (thread, priority 0..31): returns TRUE. The scheduler picks it up at the thread's next turn.
HLE(coreinit, OSSetThreadPriority) {
    st32(arg(c, 0) + osthread::kBasePrio, arg(c, 1));
    if (HostThread* ht = host_thread(arg(c, 0))) ht->prio = (int)arg(c, 1);
    ret(c, 1);
}
''',
    'src/hle/ax.cpp': '''
// ---- Captain Toad additions (CaptainToadRecomp tools/patch_runtime.py), following Cemu ax_aux.cpp
HLE(snd_core, AXGetAuxCallback) {
    // (device, deviceIndex, auxBus, funcOut, userOut): TV index 0 and GamePad indices 0-1 are valid
    uint32_t dev = arg(c, 0), idx = arg(c, 1), bus = arg(c, 2), func = 0, user = 0;
    if ((dev == 0 && idx != 0) || (dev == 1 && idx > 1) || dev > 1) { ret(c, (uint32_t)-1); return; }
    if (bus >= kAuxBuses) { ret(c, (uint32_t)-5); return; }
    if (dev == 0) { func = g_aux_cb[bus]; user = g_aux_user[bus]; }
    else if (idx == 0) { std::lock_guard<std::mutex> lk(g_ax_mutex); func = g_drc.aux_cb[bus]; user = g_drc.aux_user[bus]; }
    if (arg(c, 3)) st32(arg(c, 3), func);
    if (arg(c, 4)) st32(arg(c, 4), user);
    ret(c, 0);
}

// ---- Star Fox Guard (StarFoxGuardRecomp)
HLE(snd_core, AXIsInit) { ret(c, g_running ? 1 : 0); }
// The older single frame callback (Wwise's sink uses it): runs every audio frame like an application
// frame callback; registering returns the one it replaces.
HLE(snd_core, AXRegisterFrameCallback) {
    static uint32_t current = 0;
    std::lock_guard<std::mutex> lk(g_ax_mutex);
    const uint32_t previous = current;
    for (uint32_t& cb : g_app_frame_cb)
        if (previous && cb == previous) { cb = 0; break; }
    current = arg(c, 0);
    if (current)
        for (uint32_t& cb : g_app_frame_cb)
            if (!cb) { cb = current; break; }
    ret(c, previous);
}
// StarFoxGuardRecomp (2026-12-06): voice calls the game reaches at the end of a mission (028F5D78).
// AXCheckVoiceOffsets(AXPBOFFSET*): on the console it refuses sample data that crosses a 512 MiB line;
// guest memory here has no such line, so every set of offsets is valid.
HLE(snd_core, AXCheckVoiceOffsets) { ret(c, 1); }
// Diagnostic: voices taken through AXAcquireVoice (CRI's sound output, e.g. a movie's soundtrack) are
// logged once a second for 20 s: started or not, sample format, position against loop and end.
static void sfg_watch_voice(uint32_t vpb, uint32_t lr) {
    static std::mutex m;
    static std::vector<uint32_t> watched;
    static bool running = false;
    std::lock_guard<std::mutex> lk(m);
    watched.push_back(vpb);
    LOG("[sfg-ax] AXAcquireVoice -> voice %08X (lr %08X)", vpb, lr);
    if (running) return;
    running = true;
    std::thread([] {
        for (int t = 1; t <= 20; t++) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            std::vector<uint32_t> list;
            { std::lock_guard<std::mutex> l2(m); list = watched; }
            std::lock_guard<std::mutex> ax(g_ax_mutex);
            for (uint32_t a : list)
                if (Voice* v = voice(a))
                    LOG("[sfg-ax] t=%ds voice %08X acquired %d state %u type %u format %02X loop %u samples %08X cur %08X loop %08X end %08X",
                        t, a, (int)v->acquired, (unsigned)v->state, (unsigned)v->type, (unsigned)v->format, (unsigned)v->loop, v->samples,
                        v->cur_abs, v->loop_abs, v->end_abs);
        }
    }).detach();
}
// AXAcquireVoice(priority, callback, userParam): the older form of AXAcquireVoiceEx with a plain callback
HLE(snd_core, AXAcquireVoice) {
    static const PpcFunc ex = hle_find("snd_core", "AXAcquireVoiceEx");
    const uint32_t callback = arg(c, 1);
    c->r[4] = 0;
    ex(c);
    if (const uint32_t vpb = c->r[3]) {
        st32(vpb + kVpbCallback, callback);
        sfg_watch_voice(vpb, c->lr);
    }
}
// AXVoiceBegin/AXVoiceEnd(voice): keep the voice's settings together while the game changes several;
// every voice call here takes g_ax_mutex already, so there is nothing to hold
HLE(snd_core, AXVoiceBegin) {}
HLE(snd_core, AXVoiceEnd) {}
// AXGetDeviceFinalOutput(device, buffer, bufferSize, info): the final mix as the console sends it out;
// not kept here: silence, and nothing written but the buffer
HLE(snd_core, AXGetDeviceFinalOutput) {
    static int logged = 0;
    if (logged++ < 3) LOG("[sfg-ax] AXGetDeviceFinalOutput(%u, %08X, %u, %08X) lr %08X: silence", arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3), c->lr);
    if (arg(c, 1) && arg(c, 2) && arg(c, 2) < 0x100000) memset(mem::ptr(arg(c, 1)), 0, arg(c, 2));
    ret(c, 0);
}
''',
    'src/gx2/gx2_core.cpp': '''
// ---- Captain Toad additions (CaptainToadRecomp tools/patch_runtime.py)
HLE(gx2, GX2GetDisplayListWriteStatus) { ret(c, recording() != nullptr); }  // this thread records a display list
HLE(gx2, GX2SetDefaultState) { set_default_state(); }                 // the state GX2Init establishes

// ---- Star Fox Guard (StarFoxGuardRecomp)
// GX2R resources are allocated by the runtime itself, so the game's allocator pair is never called.
HLE(gx2, GX2RSetAllocator) { LOG("[sfg-gx2] GX2RSetAllocator(%08X, %08X): the runtime allocates GX2R resources itself", arg(c, 0), arg(c, 1)); }
HLE(gx2, GX2RSetDebugOptions) {}
HLE(gx2, GX2GetSwapInterval) { ret(c, g_swap_interval); }
''',
    'src/gx2/gx2_state.cpp': '''
// ---- Captain Toad additions (CaptainToadRecomp tools/patch_runtime.py), following Cemu GX2_State.cpp
HLE(gx2, GX2SetPolygonOffset) {
    // (frontOffset, frontScale, backOffset, backScale, clampOffset): the scales count 1/16 units
    set_reg(REGADDR::PA_SU_POLY_OFFSET_FRONT_SCALE, gx2::fbits(fa(c, 1) * 16.0f));
    set_reg(REGADDR::PA_SU_POLY_OFFSET_FRONT_SCALE + 1, gx2::fbits(fa(c, 0)));
    set_reg(REGADDR::PA_SU_POLY_OFFSET_FRONT_SCALE + 2, gx2::fbits(fa(c, 3) * 16.0f));
    set_reg(REGADDR::PA_SU_POLY_OFFSET_FRONT_SCALE + 3, gx2::fbits(fa(c, 2)));
    set_reg(REGADDR::PA_SU_POLY_OFFSET_CLAMP, gx2::fbits(fa(c, 4)));
}
HLE(gx2, GX2SetCullOnlyControl) {
    // (frontFace, cullFront, cullBack): polygon modes and offsets off
    LATTE_PA_SU_SC_MODE_CNTL v;
    v.set_FRONT_FACE((LATTE_PA_SU_SC_MODE_CNTL::E_FRONTFACE)arg(c, 0));
    v.set_CULL_FRONT((arg(c, 1) & 1) != 0);
    v.set_CULL_BACK((arg(c, 2) & 1) != 0);
    set_reg(REGADDR::PA_SU_SC_MODE_CNTL, v.getRawValue());
}
HLE(gx2, GX2SetDepthOnlyControl) {
    // (depthTest, depthWrite, depthFunc): also disables the stencil test
    LATTE_DB_DEPTH_CONTROL r;
    r.set_Z_ENABLE(arg(c, 0) != 0).set_Z_WRITE_ENABLE(arg(c, 1) != 0).set_Z_FUNC((LATTE_DB_DEPTH_CONTROL::E_ZFUNC)arg(c, 2));
    set_reg(REGADDR::DB_DEPTH_CONTROL, r.getRawValue());
}
HLE(gx2, GX2SetPointLimits) {
    uint32 lo = std::min<uint32>((uint32)(std::max(fa(c, 0), 0.0f) * 8.0f), 0xFFFF);
    uint32 hi = std::min<uint32>((uint32)(std::max(fa(c, 1), 0.0f) * 8.0f), 0xFFFF);
    set_reg(REGADDR::PA_SU_POINT_MINMAX, LATTE_PA_SU_POINT_MINMAX().set_MIN_SIZE(lo).set_MAX_SIZE(hi).getRawValue());
}
HLE(gx2, GX2SetPrimitiveRestartIndex) { set_reg(REGADDR::VGT_MULTI_PRIM_IB_RESET_INDX, arg(c, 0)); }
HLE(gx2, GX2SetStreamOutEnable) { set_reg(mmVGT_STRMOUT_EN, arg(c, 0) & 1); }
HLE(gx2, GX2SetStreamOutBuffer) {
    // (index, GX2StreamOutBuffer*): +0 size, +4 data, +0xC GX2RBuffer (elementSize +0x10, elementCount
    // +0x14, data +0x18) used when data is null. BASE holds the full address (this renderer's convention).
    uint32 i = arg(c, 0) & 3, b = arg(c, 1);
    uint32 data = ld32(b + 4), size = ld32(b);
    if (!data) { data = ld32(b + 0x18); size = ld32(b + 0x10) * ld32(b + 0x14); }
    set_reg(mmVGT_STRMOUT_BUFFER_SIZE_0 + i * 4, size >> 2);
    set_reg(mmVGT_STRMOUT_BUFFER_BASE_0 + i * 4, data);
}
// (index, GX2StreamOutBuffer*, reset): reset starts at offset 0, otherwise the offset its context saved
HLE(gx2, GX2SetStreamOutContext) {
    gx2::emit(gx2::OP_STREAMOUT_UPDATE, {arg(c, 0) & 3, arg(c, 2) ? 0u : 2u, ld32(arg(c, 1) + 0x1C)});
}
HLE(gx2, GX2SaveStreamOutContext) { gx2::emit(gx2::OP_STREAMOUT_UPDATE, {arg(c, 0) & 3, 3u, ld32(arg(c, 1) + 0x1C)}); }
// Cemu exports no tessellation calls; draws never select tessellated primitives here, so the mode
// changes nothing and the level registers only record the values.
HLE(gx2, GX2SetTessellation) {}
HLE(gx2, GX2SetMaxTessellationLevel) { set_reg(mmVGT_HOS_MAX_TESS_LEVEL, gx2::fbits(fa(c, 0))); }
HLE(gx2, GX2SetMinTessellationLevel) { set_reg(mmVGT_HOS_MIN_TESS_LEVEL, gx2::fbits(fa(c, 0))); }

// ---- Star Fox Guard (StarFoxGuardRecomp): the GX2Init...Reg family builds a register value in game memory
// for a later GX2Set...Reg; PlatinumGames' engine prepares all its render states this way. Packing as in
// the GX2Set... functions above; layouts as their ...Reg readers expect.
static uint32 sfg_stack_arg(Cpu* c, int i) { return ld32(c->r[1] + 8 + 4 * i); }  // i-th argument past r10
HLE(gx2, GX2InitAlphaTestReg) {  // (reg, enable, func, ref)
    LATTE_SX_ALPHA_TEST_CONTROL ctrl;
    ctrl.set_ALPHA_FUNC((LATTE_SX_ALPHA_TEST_CONTROL::E_ALPHA_FUNC)arg(c, 2));
    ctrl.set_ALPHA_TEST_ENABLE(arg(c, 1) != 0);
    LATTE_SX_ALPHA_REF ref;
    ref.set_ALPHA_TEST_REF(fa(c, 0));
    st32(arg(c, 0), ctrl.getRawValue());
    st32(arg(c, 0) + 4, ref.getRawValue());
}
HLE(gx2, GX2InitColorControlReg) {  // (reg, logicOp, blendMask, multiWrite, colorWrite)
    LATTE_CB_COLOR_CONTROL r;
    r.set_MULTIWRITE_ENABLE(arg(c, 3) != 0);
    r.set_SPECIAL_OP(arg(c, 4) == 0 ? LATTE_CB_COLOR_CONTROL::E_SPECIALOP::DISABLE : LATTE_CB_COLOR_CONTROL::E_SPECIALOP::NORMAL);
    r.set_BLEND_MASK(arg(c, 2));
    r.set_ROP((LATTE_CB_COLOR_CONTROL::E_LOGICOP)arg(c, 1));
    st32(arg(c, 0), r.getRawValue());
}
HLE(gx2, GX2InitBlendControlReg) {  // (reg, target, colorSrc, colorDst, colorFunc, separateAlpha, alphaSrc, alphaDst, alphaFunc)
    LATTE_CB_BLENDN_CONTROL r;
    using BF = LATTE_CB_BLENDN_CONTROL::E_BLENDFACTOR;
    using CF = LATTE_CB_BLENDN_CONTROL::E_COMBINEFUNC;
    r.set_COLOR_SRCBLEND((BF)arg(c, 2));
    r.set_COLOR_DSTBLEND((BF)arg(c, 3));
    r.set_COLOR_COMB_FCN((CF)arg(c, 4));
    r.set_SEPARATE_ALPHA_BLEND(arg(c, 5) != 0);
    r.set_ALPHA_SRCBLEND((BF)arg(c, 6));
    r.set_ALPHA_DSTBLEND((BF)arg(c, 7));
    r.set_ALPHA_COMB_FCN((CF)sfg_stack_arg(c, 0));
    st32(arg(c, 0), arg(c, 1));
    st32(arg(c, 0) + 4, r.getRawValue());
}
HLE(gx2, GX2InitTargetChannelMasksReg) {  // (reg, mask of target 0 .. 7)
    uint32 m = 0;
    for (int i = 0; i < 7; i++) m |= (arg(c, 1 + i) & 0xF) << (4 * i);
    m |= (sfg_stack_arg(c, 0) & 0xF) << 28;
    st32(arg(c, 0), m);
}
HLE(gx2, GX2SetTargetChannelMasksReg) { set_reg(REGADDR::CB_TARGET_MASK, ld32(arg(c, 0))); }
HLE(gx2, GX2InitDepthStencilControlReg) {
    // (reg, depthTest, depthWrite, depthFunc, stencilTest, backStencilTest, frontFunc, frontZPass | frontZFail,
    //  frontFail, backFunc, backZPass, backZFail, backFail): the last six are on the stack
    uint32 a[13];
    for (int i = 0; i < 7; i++) a[i] = arg(c, 1 + i);
    for (int i = 7; i < 13; i++) a[i] = sfg_stack_arg(c, i - 7);
    using SF = LATTE_DB_DEPTH_CONTROL::E_STENCILFUNC;
    using SA = LATTE_DB_DEPTH_CONTROL::E_STENCILACTION;
    LATTE_DB_DEPTH_CONTROL r;
    r.set_Z_ENABLE(a[0] != 0).set_Z_WRITE_ENABLE(a[1] != 0).set_Z_FUNC((LATTE_DB_DEPTH_CONTROL::E_ZFUNC)a[2]);
    r.set_STENCIL_ENABLE(a[3] != 0).set_BACK_STENCIL_ENABLE(a[4] != 0);
    r.set_STENCIL_FUNC_F((SF)a[5]).set_STENCIL_ZPASS_F((SA)a[6]).set_STENCIL_ZFAIL_F((SA)a[7]).set_STENCIL_FAIL_F((SA)a[8]);
    r.set_STENCIL_FUNC_B((SF)a[9]).set_STENCIL_ZPASS_B((SA)a[10]).set_STENCIL_ZFAIL_B((SA)a[11]).set_STENCIL_FAIL_B((SA)a[12]);
    st32(arg(c, 0), r.getRawValue());
}
HLE(gx2, GX2InitStencilMaskReg) {  // (reg, frontMask, frontWriteMask, frontRef, backMask, backWriteMask, backRef)
    LATTE_DB_STENCILREFMASK f;
    f.set_STENCILREF_F(arg(c, 3) & 0xFF).set_STENCILMASK_F(arg(c, 1) & 0xFF).set_STENCILWRITEMASK_F(arg(c, 2) & 0xFF);
    LATTE_DB_STENCILREFMASK_BF b;
    b.set_STENCILREF_B(arg(c, 6) & 0xFF).set_STENCILMASK_B(arg(c, 4) & 0xFF).set_STENCILWRITEMASK_B(arg(c, 5) & 0xFF);
    st32(arg(c, 0), f.getRawValue());
    st32(arg(c, 0) + 4, b.getRawValue());
}
HLE(gx2, GX2SetStencilMaskReg) {
    set_reg(REGADDR::DB_STENCILREFMASK, ld32(arg(c, 0)));
    set_reg(REGADDR::DB_STENCILREFMASK_BF, ld32(arg(c, 0) + 4));
}
HLE(gx2, GX2InitPolygonControlReg) {
    // (reg, frontFace, cullFront, cullBack, polygonMode, frontMode, backMode, offsetFront | offsetBack, offsetPointsLines)
    LATTE_PA_SU_SC_MODE_CNTL v;
    v.set_FRONT_FACE((LATTE_PA_SU_SC_MODE_CNTL::E_FRONTFACE)arg(c, 1));
    v.set_CULL_FRONT((arg(c, 2) & 1) != 0);
    v.set_CULL_BACK((arg(c, 3) & 1) != 0);
    v.set_POLYGON_MODE((LATTE_PA_SU_SC_MODE_CNTL::E_POLYGONMODE)arg(c, 4));
    v.set_FRONT_POLY_MODE((LATTE_PA_SU_SC_MODE_CNTL::E_PTYPE)arg(c, 5));
    v.set_BACK_POLY_MODE((LATTE_PA_SU_SC_MODE_CNTL::E_PTYPE)arg(c, 6));
    v.set_OFFSET_FRONT_ENABLED((arg(c, 7) & 1) != 0);
    v.set_OFFSET_BACK_ENABLED((sfg_stack_arg(c, 0) & 1) != 0);
    v.set_OFFSET_PARA_ENABLED((sfg_stack_arg(c, 1) & 1) != 0);
    st32(arg(c, 0), v.getRawValue());
}
HLE(gx2, GX2InitPolygonOffsetReg) {  // (reg, frontOffset, frontScale, backOffset, backScale, clamp): scales count 1/16 units
    const uint32 r = arg(c, 0);
    st32(r, gx2::fbits(fa(c, 1) * 16.0f));
    st32(r + 4, gx2::fbits(fa(c, 0)));
    st32(r + 8, gx2::fbits(fa(c, 3) * 16.0f));
    st32(r + 12, gx2::fbits(fa(c, 2)));
    st32(r + 16, gx2::fbits(fa(c, 4)));
}
HLE(gx2, GX2SetRasterizerClipControlEx) {  // (rasterizer, zClip, halfZ): halfZ = depth 0..1 clip space
    LATTE_PA_CL_CLIP_CNTL r;
    const bool raster = arg(c, 0) & 1, zclip = arg(c, 1) & 1;
    r.set_ZCLIP_NEAR_DISABLE(!zclip).set_ZCLIP_FAR_DISABLE(!zclip);
    r.set_DX_RASTERIZATION_KILL(!raster);
    r.set_DX_CLIP_SPACE_DEF((arg(c, 2) & 1) != 0);
    r.set_DX_LINEAR_ATTR_CLIP_ENA(true);
    set_reg(REGADDR::PA_CL_CLIP_CNTL, r.getRawValue());
}
''',
    'src/savestate.cpp': '''
// ---- Captain Toad additions (CaptainToadRecomp tools/patch_runtime.py)
namespace ss {
// Captain Toad's frame start (runtime/sfg_frame.cpp): the full save and load requests of service(); the
// rest of it follows Wind Waker HD's scenes, events, portable states and automatic states.
void ct_service(Cpu* c) {
    (void)c;
    // test aids (TV frames), as in service(): WWHD_STATE_SAVE_AT=frame:slot,... / WWHD_STATE_LOAD_AT
    static const std::vector<Timed> save_at = parse_timed("WWHD_STATE_SAVE_AT"), load_at = parse_timed("WWHD_STATE_LOAD_AT");
    if (!save_at.empty() || !load_at.empty()) {
        static uint64_t last = 0;
        const uint64_t f = render::frame_count();
        for (auto& t : save_at)
            if (t.frame > last && t.frame <= f) request_save_full(t.slot);
        for (auto& t : load_at)
            if (t.frame > last && t.frame <= f) request_load(t.slot);
        last = f;
    }
    if (int slot = g_save_req.load()) {
        if (do_save(slot)) {
            g_save_req = 0;
            g_attempts = 0;
        }
        return;
    }
    std::shared_ptr<Snapshot> s;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        s = g_load_ready;
    }
    if (s && do_load(s)) {
        if (s->load_applied) {
            g_last_load_frame = render::frame_count();
            g_last_load_step = interp::logic_steps();
        }
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_load_ready.reset();
        }
        g_loading = false;
        g_attempts = 0;
    }
}
}  // namespace ss
''',
}
# Captain Toad files that replace or join reference files
for source, relative in (('cheats.cpp', 'src/mods/cheats.cpp'), ('ct_save.h', 'src/mods/ct_save.h'),
                         ('ct_touch_menu.cpp', 'src/ct_touch_menu.cpp'), ('ct_touch_menu.h', 'src/ct_touch_menu.h')):
    text = (Path(__file__).resolve().parent.parent / 'runtime' / source).read_text(encoding='utf-8')
    (runtime / relative).write_text(text, encoding='utf-8', newline='\n')

MARKER = '\n// ---- Captain Toad additions'
for relative, text in APPENDS.items():
    path = runtime / relative
    source = path.read_text(encoding='utf-8')
    if text not in source:
        # The additions block always ends the file: replace an older version of it.
        if source.count(MARKER) > 1:
            raise SystemExit(f'{relative} has several Captain Toad addition blocks; review it')
        source = source.split(MARKER)[0]
        path.write_text(source.rstrip('\n') + '\n' + text, encoding='utf-8', newline='\n')

for relative, pairs in REPLACEMENTS.items():
    path = runtime / relative
    source = path.read_text(encoding='utf-8')
    for old, new in pairs:
        if new in source:
            continue
        if source.count(old) != 1:
            raise SystemExit(f'reference changed: {relative} needs review')
        source = source.replace(old, new)
    path.write_text(source, encoding='utf-8', newline='\n')

# Names the player sees (window titles, menus, dialogs, overlay, logs, crash reports) and the per-user
# folders outside portable mode name Captain Toad. Only string literals change: comments keep naming
# the reference code they describe, and the vendored third-party code is left alone.
BRANDING = [
    ('The Legend of Zelda: The Wind Waker HD', 'Star Fox Guard'),
    ('Wind Waker HD', 'Star Fox Guard'),
    # a reference checkout branded by an earlier version of this script (the CaptainToadRecomp names)
    ('Captain Toad: Treasure Tracker', 'Star Fox Guard'),
    ('Captain Toad', 'Star Fox Guard'),
    ('captures/wwhd', 'captures/star-fox-guard'),
    ('./build/cmake/wwhd', 'star-fox-guard'),
    ('Application Support/wwhd', 'Application Support/Star Fox Guard'),
    ('Application Support/WWHD', 'Application Support/Star Fox Guard'),
    ('Library/Caches/wwhd', 'Library/Caches/org.sfgrecomp.starfoxguard'),
    ('Library/Caches/org.ctrecomp.captaintoad', 'Library/Caches/org.sfgrecomp.starfoxguard'),
    ('/.config/wwhd', '/.config/star-fox-guard'),
]
literal = re.compile(r'"(?:[^"\\\n]|\\.)*"')
def rebrand(match):
    text = match.group(0)
    if text == '"/wwhd"':  # $XDG_CONFIG_HOME/wwhd (platform/host.h)
        return '"/star-fox-guard"'
    if text in ('"/WWHD"', '"/Captain Toad"'):  # %APPDATA%/WWHD (platform/host.h); its own folder, not Captain Toad's
        return '"/Star Fox Guard"'
    for old, new in BRANDING:
        text = text.replace(old, new)
    return text
for path in sorted((runtime / 'src').rglob('*')):
    if path.suffix not in {'.c', '.cpp', '.h', '.mm'} or 'third_party' in path.parts:
        continue
    source = path.read_text(encoding='utf-8')
    branded = literal.sub(rebrand, source)
    if branded != source:
        path.write_text(branded, encoding='utf-8', newline='\n')

# The Android app's own text and save checks: its texts in every language, the save export/import
# (Captain Toad's save is user/GameData.bin) and the setup notification. Java comments are left alone.
ANDROID_BRANDING = [
    ('The Wind Waker HD', 'Captain Toad: Treasure Tracker'),
    ('Wind Waker HD', 'Captain Toad'),
    ('code/cking.rpx', 'code/PRJ_031.rpx'),
    ('user/cking.sav', 'user/GameData.bin'),
]
android_main = runtime.parent / 'android/app/src/main'
android_files = sorted(android_main.glob('res/values*/strings.xml')) + [
    android_main / 'java/org/wwhdrecomp/wwhd' / name for name in ('SaveFiles.java', 'SetupService.java')]
for path in android_files:
    source = path.read_text(encoding='utf-8')
    if path.suffix == '.java':
        def android_rebrand(match):
            text = match.group(0)
            for old, new in ANDROID_BRANDING:
                text = text.replace(old, new)
            return text
        branded = literal.sub(android_rebrand, source)
    else:
        branded = source
        for old, new in ANDROID_BRANDING:
            branded = branded.replace(old, new)
    if branded != source:
        path.write_text(branded, encoding='utf-8', newline='\n')

STUBS = runtime / 'src/ct_guest_stubs.c'
symbol = re.compile(r'\bf_([0-9A-F]{8})(_orig)?\b')
fence = re.compile(r'\bT60_FENCE_(?:LINK|ANY)\(([0-9A-F]{8})')  # pastes f_<address>_orig
names = set()
for path in sorted((runtime / 'src').rglob('*')):  # sources built into the game executable
    if path.suffix in {'.c', '.cpp', '.h', '.mm'} and path != STUBS:
        text = path.read_text(encoding='utf-8', errors='replace')
        names.update(f'f_{address}{suffix}' for address, suffix in symbol.findall(text))
        names.update(f'f_{address}_orig' for address in fence.findall(text))

table = args.gen / 'table.c'
if not table.is_file():
    raise SystemExit(f'{table} is missing; run tools/recomp.py first')
generated = set(re.findall(r'\bf_[0-9A-F]{8}\b', table.read_text(encoding='utf-8')))
collisions = sorted(name for name in names if name in generated)
if collisions:
    # The strong game function would silently replace the stub and run with Wind Waker HD semantics.
    # Generation without hooks emits no *_orig symbols, so only plain names can collide.
    raise SystemExit('Wind Waker HD guest symbols match Captain Toad functions: ' + ', '.join(collisions))

lines = ['// Generated by tools/patch_runtime.py: Wind Waker HD guest symbols named by the reference runtime.',
         '#include "ppc.h"', '']
for name in sorted(names):
    lines.append(f'__attribute__((weak)) void {name}(Cpu* __restrict c) {{ ppc_unimplemented(c, 0x{name[2:10]}u, 0); }}')
STUBS.write_text('\n'.join(lines) + '\n', encoding='utf-8', newline='\n')
print(f'runtime targets PRJ_031.rpx; {len(names)} weak Wind Waker HD guest stubs, no collisions')
