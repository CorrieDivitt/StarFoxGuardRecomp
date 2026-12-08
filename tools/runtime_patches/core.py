"""Captain Toad's exact-text changes to the reference runtime (tools/patch_runtime.py).

Loader, guest threads, HLE, audio, save states, mods, aspect and the build.
"""
from .common import _ct_keep

REPLACEMENTS = {}
REPLACEMENTS['src/main.cpp'] = [
    ('std::string rpx = config::game_dir + "/code/cking.rpx";',
     'std::string rpx = config::game_dir + "/code/PRJ_031.rpx";'),
    ('mem::write_cstr(arg0, "cking.rpx", 16);', 'mem::write_cstr(arg0, "PRJ_031.rpx", 16);'),
    # Windows crash reports also name the guest arguments and walk the guest stack back chain.
    ('    if(Cpu* c=threads::current()){n=snprintf(buf,sizeof buf,"guest lr=%08X ctr=%08X\\n",c->lr,c->ctr); win_crash_out(fd,buf,n);}\n',
     '    if(Cpu* c=threads::current()){n=snprintf(buf,sizeof buf,"guest lr=%08X ctr=%08X\\n",c->lr,c->ctr); win_crash_out(fd,buf,n);}\n'
     '    if(Cpu* c=threads::current()){\n'
     '        n=snprintf(buf,sizeof buf,"guest r1=%08X r3=%08X r4=%08X r5=%08X r31=%08X\\n",c->r[1],c->r[3],c->r[4],c->r[5],c->r[31]); win_crash_out(fd,buf,n);\n'
     '        uint32_t sp=c->r[1];\n'
     '        for(int i=0;i<24&&sp>=0x10000&&sp<0xF0000000u;i++){uint32_t next=ld32(sp);if(next<0x10000||next>=0xF0000000u)break;\n'
     '            n=snprintf(buf,sizeof buf,"  guest frame %08X lr %08X\\n",next,ld32(next+4)); win_crash_out(fd,buf,n); sp=next;}\n'
     '    }\n'),
]
# valid, even when it falls inside Captain Toad's ranges: features that check validity switch
# themselves off, and direct uses resolve into the protected guest null page and fault.
REPLACEMENTS['include/guest_addr.h'] = [
    ('static inline int guest_code_valid(uint32_t a) {\n',
     'static inline int guest_code_valid(uint32_t a) {\n#ifdef CT_FOREIGN_GUEST\n    (void)a;\n    return 0;\n#endif\n'),
    ('static inline int guest_data_valid(uint32_t a) {\n',
     'static inline int guest_data_valid(uint32_t a) {\n#ifdef CT_FOREIGN_GUEST\n    (void)a;\n    return 0;\n#endif\n'),
    ('static inline uint32_t guest_code(uint32_t canon) {\n',
     'static inline uint32_t guest_code(uint32_t canon) {\n#ifdef CT_FOREIGN_GUEST\n    (void)canon;\n    return 0x00001000u;\n#endif\n'),
    ('static inline uint32_t guest_data(uint32_t canon) {\n',
     'static inline uint32_t guest_data(uint32_t canon) {\n#ifdef CT_FOREIGN_GUEST\n    (void)canon;\n    return 0x00001000u;\n#endif\n'),
]
REPLACEMENTS['src/hle/ax.cpp'] = [
    ('    uint32_t mgr = ld32(GD(0x1018EC64));\n',
     '    if (!guest_data_valid(0x1018EC64)) return false;\n    uint32_t mgr = ld32(GD(0x1018EC64));\n'),
]
# Counting arrivals let Captain Toad's main thread (core 1, mask 1) pass before its audio launch
# thread (core 0) had initialized the sound system. `arrived` now holds the arrived-core bits.
REPLACEMENTS['src/threads.cpp'] = [
    ('    uint32_t arrived = 0;\n', '    uint32_t arrived = 0;  // bit per core that has arrived\n'),
    ('''    // arg1 is a core mask; we treat each set bit as one participant
    HRendezvous* r = g_rdv.get(arg(c, 0));
    uint32_t need = __builtin_popcount(arg(c, 1) & 7);
    std::unique_lock<std::mutex> lk(r->m);
    r->arrived++;
    r->cv.notify_all();
    park_wait(lk, r->cv, [&] { return r->arrived >= need; }, W_RDV, arg(c, 0));''',
     '''    // arg1 is a core mask: mark this core, then wait until every core in the mask has arrived
    HRendezvous* r = g_rdv.get(arg(c, 0));
    uint32_t need = arg(c, 1) & 7;
    std::unique_lock<std::mutex> lk(r->m);
    r->arrived |= 1u << (c->core & 3);
    r->cv.notify_all();
    park_wait(lk, r->cv, [&] { return (r->arrived & need) == need; }, W_RDV, arg(c, 0));'''),
]
REPLACEMENTS['src/savestate.cpp'] = [
    ('fopen((config::game_dir + "/code/cking.rpx").c_str(), "rb")',
     'fopen((config::game_dir + "/code/PRJ_031.rpx").c_str(), "rb")'),
    # The stage name is Wind Waker HD data: closing the window asked for it and read the null page.
    ('    const char* p = (const char*)mem::ptr(kStageName);\n',
     '    if (!guest_data_valid(0x1046F0B0)) return "";\n'
     '    const char* p = (const char*)mem::ptr(kStageName);\n'),
    # Portable states hold Wind Waker HD save data: Captain Toad's states are always full ones.
    ('bool full_states() {\n',
     'bool full_states() {\n#ifdef CT_FOREIGN_GUEST\n    return true;\n#endif\n'),
]
REPLACEMENTS['../CMakeLists.txt'] = [
    ('target_include_directories(wwhd PRIVATE runtime/include runtime/src runtime/src/gx2)\n',
     'target_include_directories(wwhd PRIVATE runtime/include runtime/src runtime/src/gx2)\n'
     '# Captain Toad runtime services the reference runtime lacks (CaptainToadRecomp tools/patch_runtime.py)\n'
     'set(CT_EXTRA_SOURCES "" CACHE STRING "Captain Toad runtime sources added to the game executable")\n'
     'target_sources(wwhd PRIVATE ${CT_EXTRA_SOURCES})\n'),
    # Star Fox Guard VR (runtime/sfg_xr_host.cpp): the OpenXR loader, linked statically on Windows, built from the
    # same pinned OpenXR-SDK release the reference fetches for its Quest host (cmake/OpenXR.cmake). Same block as
    # CaptainToadRecomp (tools/runtime_patches/core.py); CT_OPENXR=1 compiles the host in.
    ('target_sources(wwhd PRIVATE ${CT_EXTRA_SOURCES})\n',
     'target_sources(wwhd PRIVATE ${CT_EXTRA_SOURCES})\n'
     'if(WIN32 AND NOT ANDROID)\n'
     '  include(FetchContent)\n'
     '  set(BUILD_TESTS OFF CACHE BOOL "" FORCE)\n'
     '  set(BUILD_API_LAYERS OFF CACHE BOOL "" FORCE)\n'
     '  set(BUILD_CONFORMANCE_TESTS OFF CACHE BOOL "" FORCE)\n'
     '  set(BUILD_SDK_TESTS OFF CACHE BOOL "" FORCE)\n'
     '  set(DYNAMIC_LOADER OFF CACHE BOOL "" FORCE)\n'
     '  FetchContent_Declare(sfg_openxr_sdk\n'
     '    URL https://github.com/KhronosGroup/OpenXR-SDK/archive/refs/tags/release-1.1.63.tar.gz\n'
     '    URL_HASH SHA256=5b8dac0608f49498fe8e95f562fe6bcf0bc781e561f137348a8c251d06a88b6f)\n'
     '  FetchContent_MakeAvailable(sfg_openxr_sdk)\n'
     '  target_link_libraries(wwhd PRIVATE openxr_loader)\n'
     '  target_compile_definitions(wwhd PRIVATE CT_OPENXR=1)\n'
     'endif()\n'),
]
# Dynamic resolution starts on (down to 0.75 of the internal resolution), so a scene the GPU can't
# draw in time costs resolution instead of frame rate. The saved setting and WWHD_DYNRES_MIN still win.
REPLACEMENTS['src/dynres.cpp'] = [
    ('std::atomic<float> g_min{env_min() ? clamp_min((float)atof(env_min())) : 0.0f};\n',
     'std::atomic<float> g_min{env_min() ? clamp_min((float)atof(env_min())) : 0.75f};\n'),
]
REPLACEMENTS['src/aspect.cpp'] = [
    # Android: the picture takes the phone's shape (runtime/sfg_frame.cpp draws Captain Toad wider)
    ('    if (!e || !*e) return kOriginal;\n',
     '#if defined(CT_FOREIGN_GUEST) && defined(__ANDROID__)\n    if (!e || !*e) return kWindow;\n#else\n'
     '    if (!e || !*e) return kOriginal;\n#endif  // Captain Toad Android aspect\n'),
    ('void set_fov_scale(float scale) {\n', 'void set_fov_scale(float scale) {\n' + _ct_keep.format('scale = 1.0f;  // Wind Waker HD only')),
    # Without the camera hook (runtime/sfg_frame.cpp; another region or version) a wider shape would stretch the
    # game's 16:9 camera: the picture keeps 16:9 whatever the setting.
    ('    float a = requested();\n    bool changed = !same(a, g_game);\n',
     '    float a = requested();\n'
     '#ifdef CT_FOREIGN_GUEST\n'
     '    if (!ct_camera_hook_available()) a = kBase;  // CaptainToadRecomp: no camera hook in this build\n'
     '#endif\n'
     '    bool changed = !same(a, g_game);\n'),
    ('static uint64_t g_swaps = 0, g_changed_swap = 0;\n',
     '#ifdef CT_FOREIGN_GUEST\nextern "C" bool ct_camera_hook_available();  // runtime/sfg_frame.cpp\n#endif\n'
     'static uint64_t g_swaps = 0, g_changed_swap = 0;\n'),
]
REPLACEMENTS['src/interp.cpp'] = [
    ('void set_mode(int m) {\n    g_on = false;\n',
     'void set_mode(int m) {\n' + _ct_keep.format('m = 0;  // Wind Waker HD frame pacing (its hooks); Captain Toad runs at 60') + '    g_on = false;\n'),
]
# PlayStation button prompts: the game reads a copy of FontData.szs with shapes for U+E000..E003
# (runtime/sfg_frame.cpp), the way the reference serves its item icon pack.
REPLACEMENTS['src/hle/fs.cpp'] = [
    ('    if(mode=="r"||mode=="rb")if(auto icons=item_icons::pack_for(guest,path);!icons.empty())return icons;\n',
     '    if(mode=="r"||mode=="rb")if(auto icons=item_icons::pack_for(guest,path);!icons.empty())return icons;\n'
     '#ifdef CT_FOREIGN_GUEST\n'
     '    if(mode=="r"||mode=="rb")if(auto font=ct_prompts::font_for(guest,path);!font.empty())return font;  // runtime/sfg_frame.cpp\n'
     '#endif\n'),
    ('#include "../rtl_text.h"\n',
     '#include "../rtl_text.h"\n'
     '#ifdef CT_FOREIGN_GUEST\nnamespace ct_prompts { std::string font_for(const std::string& guest, const std::string& host_path); }\n#endif\n'),
]
# Mods: Captain Toad packages (content trees, Cemu graphic packs, SDCafiine folders) installed from a file
# or folder, with their own game ID so Wind Waker HD mods are refused. The Wind Waker HD catalogue, its
# built-in mods, the GameCube game and code mods (Wind Waker HD's guest ABI) are left out; Cheats stay in
# More. The tab is Mods again.
_ct_package_id = ('#ifdef CT_FOREIGN_GUEST\n#define WWHD_PACKAGE_GAME_ID "star-fox-guard"  // CaptainToadRecomp\n'
                  '#else\n#define WWHD_PACKAGE_GAME_ID "wwhd"\n#endif\n')
REPLACEMENTS['src/mods/packages.h'] = [
    ('inline constexpr const char* kGameId="wwhd";\ninline constexpr const char* kLegacyGameId="wwhd-usa";\n',
     '#ifdef CT_FOREIGN_GUEST  // Captain Toad packages (CaptainToadRecomp); Wind Waker HD ones are refused\n'
     'inline constexpr const char* kGameId="star-fox-guard";\ninline constexpr const char* kLegacyGameId="star-fox-guard";\n#else\n'
     'inline constexpr const char* kGameId="wwhd";\ninline constexpr const char* kLegacyGameId="wwhd-usa";\n#endif\n'),
]
for _file in ('src/mods/content.cpp', 'src/mods/cemu_pack.cpp'):
    REPLACEMENTS[_file] = [
        ('#include "../exception_report.h"\n', '#include "../exception_report.h"\n' + _ct_package_id),
        ('m["game_id"]="wwhd"', 'm["game_id"]=WWHD_PACKAGE_GAME_ID'),
    ]
# A parked thread may resume from either of two return addresses that continue the same way
# (runtime/sfg_frame.cpp ct_equivalent_return: sead's thread loop), so a state saved in one session loads
# in a new one.
REPLACEMENTS['src/threads.cpp'] += [
    ('bool same_chain(const Cpu& cur, const Cpu& saved) {\n',
     '#ifdef CT_FOREIGN_GUEST\nextern "C" uint32_t ct_equivalent_return(uint32_t lr);  // runtime/sfg_frame.cpp\n#else\n'
     'static uint32_t ct_equivalent_return(uint32_t lr) { return lr; }\n#endif\n'
     'bool same_chain(const Cpu& cur, const Cpu& saved) {\n'),
    ('        if (ld32(na + 4) != ss::snap_ld32(na + 4)) return false;\n',
     '        if (ct_equivalent_return(ld32(na + 4)) != ct_equivalent_return(ss::snap_ld32(na + 4))) return false;\n'),
    # A thread the game starts later (in a course, for one) cannot be made up: say what to do.
    ('            snprintf(buf, sizeof buf, "thread %08X (running in the save) does not exist yet", s.guest);\n',
     '#ifdef CT_FOREIGN_GUEST\n'
     '            snprintf(buf, sizeof buf, "the game has not started everything the state needs yet (thread %08X): "\n'
     '                     "go where it was saved (into a course for one saved in a course), then load", s.guest);\n'
     '#else\n'
     '            snprintf(buf, sizeof buf, "thread %08X (running in the save) does not exist yet", s.guest);\n'
     '#endif\n'),
]
# Gyro controllers (macOS, Windows, Linux): the reference's Controller gyro source (SDL3 sensors; the
# AppKit host's GameController.framework) and Cemuhook (DSU) move the virtual GamePad as on Android.
# Desktop builds start with Controller gyro, which does nothing until a controller with motion sensors
# is connected; a saved choice and WWHD_GYRO still win. The mouse source waits for Wind Waker HD's
# aiming hooks, so Captain Toad leaves it out, and the dialog describes Captain Toad.
REPLACEMENTS['src/motion/motion.h'] = [
    ('    int source = kOff;\n',
     '#if defined(CT_FOREIGN_GUEST) && !defined(__ANDROID__)\n'
     '    int source = kController;  // Captain Toad on desktops: a controller\'s gyro moves the GamePad\n'
     '#else\n'
     '    int source = kOff;\n'
     '#endif\n'),
]
# Sound output: the reference decides between the TV mix and the GamePad mix from Wind Waker HD's sound
# player (audio_output_mode.h), which Captain Toad does not have, so it always played the TV mix alone
# and lost what the game sends to the GamePad only. Automatic now plays the GamePad mix while the TV mix
# has been silent for a quarter of a second and the GamePad's is not, and otherwise the TV mix with the
# voices that only reach the GamePad (Settings > Audio > GamePad sounds). WWHD_AUDIO_OUTPUT still wins.
REPLACEMENTS['src/hle/ax.cpp'] += [
    ('    const float pad_gain = g_output.play_gamepad_only && audio::gamepad_sounds() ? audio::gamepad_sounds_volume() : 0.f;\n',
     '#ifdef CT_FOREIGN_GUEST\n'
     '    if (g_output.source == audio::OutputSelect::kAuto) {  // Captain Toad (CaptainToadRecomp tools/patch_runtime.py)\n'
     '        constexpr int kQuietFrames = 83;  // 0.25 s of 3 ms frames\n'
     '        static int tv_quiet = kQuietFrames;\n'
     '        bool tv_on = false, drc_on = false;\n'
     '        for (int i = 0; i < kSamples48; ++i) {\n'
     '            for (int ch = 0; ch < channels; ++ch) tv_on |= std::abs(tv_lr[ch][i]) > 8;\n'
     '            for (int ch = 0; ch < 2; ++ch) drc_on |= std::abs(drc_lr[ch][i]) > 8;\n'
     '        }\n'
     '        tv_quiet = tv_on ? 0 : std::min(tv_quiet + 1, kQuietFrames);\n'
     '        const bool pad = drc_on && tv_quiet >= kQuietFrames;\n'
     '        if (pad != g_output.play_drc) LOG("[ax] host output: %s", pad ? "GamePad (the TV mix is silent)" : "TV");\n'
     '        g_output.play_tv = !pad;\n'
     '        g_output.play_drc = pad;\n'
     '        g_output.play_gamepad_only = !pad;\n'
     '    }\n'
     '#endif  // Captain Toad sound output\n'
     '    const float pad_gain = g_output.play_gamepad_only && audio::gamepad_sounds() ? audio::gamepad_sounds_volume() : 0.f;\n'),
]
# A dynamic export without HLE returned 0 when called, as Cemu's unsupported-import stub does. The
# strict build stops there instead, like a missing static import.
REPLACEMENTS['src/hle/coreinit_misc.cpp'] = [
    ('            static void (*stub)(Cpu*) = [](Cpu* c) { log_msg("[dynload] call to unimplemented dynamic export (lr=%08X)", c->lr); c->r[3] = 0; };\n',
     '#ifdef CT_DIAGNOSTIC_STRICT_HLE\n'
     '            static void (*stub)(Cpu*) = [](Cpu* c) { log_msg("[ct-stop] missing HLE dynamic export (lr=%08X; see FindExport above)", c->lr); std::_Exit(78); };\n'
     '#else\n'
     '            static void (*stub)(Cpu*) = [](Cpu* c) { log_msg("[dynload] call to unimplemented dynamic export (lr=%08X)", c->lr); c->r[3] = 0; };\n'
     '#endif\n'),
]
# The phone's own gyro: the reference's 1.0 still needed the phone turned too far for a little camera
# movement in Captain Toad; 1.5 was judged right on a Galaxy S25 Ultra. Saved settings keep their value.
REPLACEMENTS['src/motion/motion.cpp'] = [
    ('float default_sensitivity(int source) { return source == kDevice ? 1.0f : Tuning::kDefaultSensitivity; }\n',
     'float default_sensitivity(int source) { return source == kDevice ? 1.5f : Tuning::kDefaultSensitivity; }  // CaptainToadRecomp (reference: 1.0)\n'),
]

# Star Fox Guard: when the game's main thread returns (the game decided to quit), write the last
# function entries of every thread if WWHD_TRACE_FUNCS=1 is set, as a crash does (captures/trace_dump.txt).
REPLACEMENTS['src/main.cpp'].append(
    ('        LOG("[boot] game main thread returned");\n',
     '        LOG("[boot] game main thread returned");\n'
     '        if (g_ppc_trace) { FILE* f = fopen("captures/trace_dump.txt", "w"); if (f) { trace_dump(f, 3000); fclose(f); LOG("[boot] wrote captures/trace_dump.txt"); } }  // StarFoxGuardRecomp\n'))

# Star Fox Guard: OSMutex hand-over. The reference's unlock frees the mutex and wakes one waiter, but the
# waiter must first get its emulated core back, and a thread that locks and unlocks in a tight polling
# loop (the engine's main thread while its file and sound threads start) takes the mutex again long
# before that: the waiters starved and start-up hung. On the console the woken thread runs at once
# (it has a higher priority or its own core). Here an unlock with threads waiting reserves the mutex
# for them: nobody else can take it until one of the waiters has.
REPLACEMENTS.setdefault('src/threads.cpp', []).extend([
    ('    const void* owner = nullptr;\n    int count = 0;\n};\nstatic ObjTable<HMutex> g_mutexes;\n',
     '    const void* owner = nullptr;\n    int count = 0;\n    int waiting = 0;  // StarFoxGuardRecomp: threads inside mutex_lock\'s wait\n};\n'
     'static const char kMutexReserved = 0;  // owner while an unlocked mutex is kept for its waiters\n'
     'static ObjTable<HMutex> g_mutexes;\n'),
    ('    if (mx->owner == self) { mx->count++; return; }\n'
     '    park_wait(lk, mx->cv, [&] { return mx->owner == nullptr; }, W_MUTEX, addr);\n',
     '    if (mx->owner == self) { mx->count++; return; }\n'
     '    if (mx->owner == nullptr) { mx->owner = self; mx->count = 1; return; }\n'
     '    mx->waiting++;\n'
     '    park_wait(lk, mx->cv, [&] { return mx->owner == nullptr || mx->owner == &kMutexReserved; }, W_MUTEX, addr);\n'
     '    mx->waiting--;\n'),
    ('        if (--mx->count > 0) return;\n        mx->owner = nullptr;\n        mx->count = 0;\n    }\n    mx->cv.notify_one();\n',
     '        if (--mx->count > 0) return;\n        mx->owner = mx->waiting > 0 ? &kMutexReserved : nullptr;  // StarFoxGuardRecomp\n        mx->count = 0;\n    }\n    mx->cv.notify_one();\n'),
])

# Star Fox Guard diagnostic (SFG_MUTEX_LOG=1): each mutex remembers who took it and from where; a thread
# that has to wait logs the mutex, itself and the holder (first 200 waits).
REPLACEMENTS['src/threads.cpp'].extend([
    ('    int waiting = 0;  // StarFoxGuardRecomp: threads inside mutex_lock\'s wait\n};\n',
     '    int waiting = 0;  // StarFoxGuardRecomp: threads inside mutex_lock\'s wait\n'
     '    uint32_t owner_thread = 0, owner_lr = 0;  // guest OSThread and return address of the holder (SFG_MUTEX_LOG)\n};\n'
     'static void sfg_mutex_took(HMutex* mx) {\n'
     '    Cpu* c = threads::current();\n'
     '    mx->owner_thread = threads::current_thread();\n'
     '    mx->owner_lr = c ? c->lr : 0;\n'
     '}\n'
     'static void sfg_mutex_waits(HMutex* mx, uint32_t addr) {\n'
     '    static const bool on = getenv("SFG_MUTEX_LOG") != nullptr;\n'
     '    static std::atomic<int> lines{0};\n'
     '    if (!on || lines++ >= 200) return;\n'
     '    Cpu* c = threads::current();\n'
     '    LOG("[sfg-mutex] %08X: thread %08X (lr %08X, core %u) waits; held %d deep by thread %08X (lr %08X)%s", addr,\n'
     '        threads::current_thread(), c ? c->lr : 0, c ? c->core : 9, mx->count, mx->owner_thread, mx->owner_lr,\n'
     '        mx->owner == nullptr ? " [free]" : "");\n'
     '}\n'),
    ('    if (mx->owner == nullptr) { mx->owner = self; mx->count = 1; return; }\n'
     '    mx->waiting++;\n',
     '    if (mx->owner == nullptr) { mx->owner = self; mx->count = 1; sfg_mutex_took(mx); return; }\n'
     '    sfg_mutex_waits(mx, addr);\n'
     '    mx->waiting++;\n'),
    ('    mx->waiting--;\n    mx->owner = self;\n    mx->count = 1;\n}\n',
     '    mx->waiting--;\n    mx->owner = self;\n    mx->count = 1;\n    sfg_mutex_took(mx);\n}\n'),
])

# Star Fox Guard: the guest OSMutex must show its owner and lock count. The reference keeps a mutex's
# state on the host only and leaves the structure in game memory untouched (apart from the tag). The
# CRI library in this game reads the count field itself: its unlock helper (0x02939550) calls
# OSUnlockMutex only "if (mutex->count > 0)", so with the field always 0 it never unlocked anything and
# the first two threads that needed a mutex the main thread had used waited for ever. Cafe OS layout:
# owner (OSThread*) at +0x1C, count at +0x20. Only the three OSMutex calls write the fields: the
# runtime's internal locks (__ghs*) use small or fake addresses.
REPLACEMENTS['src/threads.cpp'].extend([
    ('HLE(coreinit, OSLockMutex) { mutex_lock(arg(c, 0)); }\n',
     'static void sfg_mutex_locked(uint32_t m) { st32(m + 0x20, ld32(m + 0x20) + 1); st32(m + 0x1C, threads::current_thread()); }\n'
     'HLE(coreinit, OSLockMutex) { mutex_lock(arg(c, 0)); sfg_mutex_locked(arg(c, 0)); }  // StarFoxGuardRecomp: guest fields\n'),
    ('HLE(coreinit, OSTryLockMutex) { ret(c, mutex_trylock(arg(c, 0))); }\n',
     'HLE(coreinit, OSTryLockMutex) { const uint32_t m = arg(c, 0); const bool ok = mutex_trylock(m); if (ok) sfg_mutex_locked(m); ret(c, ok); }\n'),
    ('HLE(coreinit, OSUnlockMutex) { mutex_unlock(arg(c, 0)); }\n',
     'HLE(coreinit, OSUnlockMutex) {\n'
     '    const uint32_t m = arg(c, 0), depth = ld32(m + 0x20);  // still held by this thread: nobody else writes them\n'
     '    if (depth) { st32(m + 0x20, depth - 1); if (depth == 1) st32(m + 0x1C, 0); }\n'
     '    mutex_unlock(m);\n'
     '}\n'),
])

REPLACEMENTS['src/threads.cpp'].append(
    ('    st32(arg(c, 0), 0x6D557458);  // "mUtX"\n',
     '    st32(arg(c, 0), 0x6D557458);  // "mUtX"\n'
     '    st32(arg(c, 0) + 0x1C, 0); st32(arg(c, 0) + 0x20, 0);  // StarFoxGuardRecomp: owner and count start clear\n'))


# Star Fox Guard: a draw whose shader samples a texture unit the game left without a texture (address 0)
# or with one the renderer cannot make. The reference stops the game ("missing sampled texture"); the
# console would read whatever memory the unit points at. Here the last texture resolved for the same
# kind of sampler stands in (the reference's own WWHD_DSWEEP stand-in, now always on), and the first
# cases are logged with the unit's texture words.
REPLACEMENTS.setdefault('src/gfx/vulkan/draw.cpp', []).extend([
    ('  if (!s && sweep && standIn[depthCompare].surface) {\n',
     '  if (!s && standIn[depthCompare].surface) {  // StarFoxGuardRecomp: always, not only for WWHD_DSWEEP\n'
     '    static std::atomic<int> logged{0};\n'
     '    if (logged++ < 8)\n'
     '      LOG("[sfg-tex] %s shader %016llX unit %u has no usable texture (words %08X %08X %08X %08X %08X %08X %08X): last texture stands in",\n'
     '          sh->vertex ? "vertex" : "pixel", (unsigned long long)sh->key, unit, words[0], words[1], words[2], words[3], words[4], words[5], words[6]);\n'),
    ('  if (sweep) { standIn[depthCompare].surface = s; memcpy(standIn[depthCompare].words, words, sizeof standIn[depthCompare].words); }\n',
     '  { standIn[depthCompare].surface = s; memcpy(standIn[depthCompare].words, words, sizeof standIn[depthCompare].words); }  // StarFoxGuardRecomp\n'),
])





# A later change to text that an earlier change of this file introduced is folded into that earlier
# change. tools/patch_runtime.py skips a change whose result is already in the file and otherwise needs
# its original text exactly once; an unfolded chain would satisfy neither after the first run.
def _fold(pairs):
    out = []
    for old, new in pairs:
        for i, (first_old, first_new) in enumerate(out):
            if old in first_new:
                out[i] = (first_old, first_new.replace(old, new))
                break
        else:
            out.append((old, new))
    return out
for _name in list(REPLACEMENTS):
    REPLACEMENTS[_name] = _fold(REPLACEMENTS[_name])

# Save states (StarFoxGuardRecomp, 2026-12-06): Star Fox Guard's host-side state (task coroutines, the
# locked cache, tiling apertures; runtime/sfg_frame.cpp sfg_ss_*) gates a save, travels in its own
# section 'SFGH' and is checked and put back on a load.
REPLACEMENTS['src/threads.cpp'].append(
    ('bool threads_ss_save(ss::Writer& w, std::string& why) {\n    std::lock_guard<std::mutex> lk(g_threads_mutex);\n',
     '#ifdef CT_FOREIGN_GUEST\nbool sfg_ss_ready(std::string& why);  // runtime/sfg_frame.cpp\n#endif\n'
     'bool threads_ss_save(ss::Writer& w, std::string& why) {\n'
     '#ifdef CT_FOREIGN_GUEST\n    if (!sfg_ss_ready(why)) return false;  // a task or aperture is busy: retried on the next frames\n#endif\n'
     '    std::lock_guard<std::mutex> lk(g_threads_mutex);\n'))
REPLACEMENTS['src/savestate.cpp'] += [
    ('void gx2_ss_load(ss::Reader& r);\n',
     'void gx2_ss_load(ss::Reader& r);\n'
     '#ifdef CT_FOREIGN_GUEST\n'
     '// Star Fox Guard host-side state (runtime/sfg_frame.cpp)\n'
     'void sfg_ss_save(ss::Writer& w);\nbool sfg_ss_check(ss::Reader r, std::string& why);\nvoid sfg_ss_load(ss::Reader r);\n'
     'constexpr uint32_t kSecSfg = 0x53464748u;  // \'SFGH\'\n'
     '#endif\n'),
    ('    payload->b.reserve(512u << 20);\n    put_section(*payload, kSecThreads, threads_w);\n',
     '    payload->b.reserve(512u << 20);\n    put_section(*payload, kSecThreads, threads_w);\n'
     '#ifdef CT_FOREIGN_GUEST\n    { Writer sw; sfg_ss_save(sw); put_section(*payload, kSecSfg, sw); }\n#endif\n'),
    ('    auto* payload=&metadata;\n    put_section(*payload, kSecThreads, threads_w);\n',
     '    auto* payload=&metadata;\n    put_section(*payload, kSecThreads, threads_w);\n'
     '#ifdef CT_FOREIGN_GUEST\n    { Writer sw; sfg_ss_save(sw); put_section(*payload, kSecSfg, sw); }\n#endif\n'),
    ('        ok=ok && threads_ss_check(s->section(kSecThreads),why);\n',
     '        ok=ok && threads_ss_check(s->section(kSecThreads),why);\n'
     '#ifdef CT_FOREIGN_GUEST\n        ok=ok && sfg_ss_check(s->section(kSecSfg),why);\n#endif\n'),
    ('    r = s->section(kSecThreads);\n    threads_ss_load(r);  // last: wakes the parked threads',
     '#ifdef CT_FOREIGN_GUEST\n    sfg_ss_load(s->section(kSecSfg));\n#endif\n'
     '    r = s->section(kSecThreads);\n    threads_ss_load(r);  // last: wakes the parked threads'),
]

# Diagnostic (StarFoxGuardRecomp, 2026-12-06): SFG_FS_LOG=1 logs every file the game opens or looks up,
# with the result (0 = found; negative = an FS error), to find files the game asks for and does not get.
REPLACEMENTS['src/hle/fs.cpp'] += [
    ('HLE(coreinit, FSOpenFile) {\n    ret(c, open_file(mem::read_cstr(arg(c, 2)), mem::read_cstr(arg(c, 3)), arg(c, 4)));\n}\n',
     'HLE(coreinit, FSOpenFile) {\n    ret(c, open_file(mem::read_cstr(arg(c, 2)), mem::read_cstr(arg(c, 3)), arg(c, 4)));\n'
     '#ifdef CT_FOREIGN_GUEST\n'
     '    static const bool sfg_log = getenv("SFG_FS_LOG") != nullptr;\n'
     '    if (sfg_log) LOG("[sfg-fs] open %s (%s) -> %d", mem::read_cstr(arg(c, 2)).c_str(), mem::read_cstr(arg(c, 3)).c_str(), (int)c->r[3]);\n'
     '#endif\n}\n'),
    ('HLE(coreinit, FSGetStat) { ret(c, stat_path(mem::read_cstr(arg(c, 2)), arg(c, 3))); }\n',
     'HLE(coreinit, FSGetStat) {\n    ret(c, stat_path(mem::read_cstr(arg(c, 2)), arg(c, 3)));\n'
     '#ifdef CT_FOREIGN_GUEST\n'
     '    static const bool sfg_log = getenv("SFG_FS_LOG") != nullptr;\n'
     '    if (sfg_log) LOG("[sfg-fs] stat %s -> %d", mem::read_cstr(arg(c, 2)).c_str(), (int)c->r[3]);\n'
     '#endif\n}\n'),
]

# Star Fox Guard diagnostic (2026-12-06, title movie): the first draws of each pixel shader that sample a
# 1280-wide R8 texture (a CRI Mana movie plane) log their output state: colour target, write mask, blend,
# alpha test, depth test, viewport. Shows whether the movie quad is drawn invisibly or off target.
REPLACEMENTS.setdefault('src/gfx/vulkan/draw.cpp', []).extend([
    ('  auto *s = sampled_texture(r + texbase + unit * 7, sh->dec->textureUsesDepthCompare[unit], reach);\n',
     '  auto *s = sampled_texture(r + texbase + unit * 7, sh->dec->textureUsesDepthCompare[unit], reach);\n'
     '  if (sfg_surf_start >= 0 && s && s->gpuWritten) sfg_surf_sampled(s);  // StarFoxGuardRecomp diagnostic: SFG_SURFACE_LOG (first: one entry per anchor)\n'
     '  if (!sh->vertex && s && s->width == 1280 && (s->format & 0x3F) == 0x01 && unit == 0) {  // StarFoxGuardRecomp diagnostic: the movie constant\n'
     '    static uint64_t n = 0;\n'
     '    if (n++ % 30 == 0 && n < 30 * 40) {\n'
     '      for (const auto& e : sh->dec->list_remappedUniformEntries_register) {\n'
     '        const uint32_t* v = r + mmSQ_ALU_CONSTANT0_0 + e.indexOffset / 4; float f4[4]; memcpy(f4, v, 16);\n'
     '        LOG("[sfg-movie] draw %llu ps const reg +%u -> uf %u: %08X %08X %08X %08X = %.3f %.3f %.3f %.3f", (unsigned long long)n, (unsigned)e.indexOffset, (unsigned)e.mappedIndexOffset, v[0], v[1], v[2], v[3], f4[0], f4[1], f4[2], f4[3]);\n'
     '      }\n'
     '      for (const auto& g : sh->dec->list_remappedUniformEntries_bufferGroups) {\n'
     '        const uint32_t addr = r[mmSQ_PS_UNIFORM_BLOCK_START + g.kcacheBankIdOffset / 4];\n'
     '        for (const auto& e : g.entries) {\n'
     '          uint32_t v[4] = {}; if (addr) memcpy(v, mem::ptr(addr + e.indexOffset), 16); float f4[4]; memcpy(f4, v, 16);\n'
     '          LOG("[sfg-movie] draw %llu ps block %u at %08X +%u -> uf %u: %08X %08X %08X %08X = %.3f %.3f %.3f %.3f (host order)", (unsigned long long)n, (unsigned)g.bufferId, addr, (unsigned)e.indexOffset, (unsigned)e.mappedIndexOffset, v[0], v[1], v[2], v[3], f4[0], f4[1], f4[2], f4[3]);\n'
     '        }\n'
     '      }\n'
     '      if (sh->dec->list_remappedUniformEntries_register.empty() && sh->dec->list_remappedUniformEntries_bufferGroups.empty()) LOG("[sfg-movie] uniform mode %u: no remapped entries", (unsigned)sh->dec->uniformMode);\n'
     '    }\n'
     '  }\n'
     '  if (!sh->vertex && s && s->width == 1280 && (s->format & 0x3F) == 0x01) {  // StarFoxGuardRecomp diagnostic\n'
     '    static std::set<uint32_t> seen; static int lines = 0;\n'
     '    const uint32_t ps = r[mmSQ_PGM_START_PS] << 8;\n'
     '    if (seen.insert(ps).second && lines++ < 8) {\n'
     '      auto f = [&](uint32_t reg) { float v; memcpy(&v, &r[reg], 4); return v; };\n'
     '      LOG("[sfg-movie] frame %llu draw %llu ps %08X unit %u tex %08X: CB0 base %08X info %08X | target mask %08X | blend0 %08X color ctl %08X | alpha test %08X ref %.3f | depth ctl %08X | viewport x %.1f+%.1f y %.1f",\n'
     '          (unsigned long long)R.frame, (unsigned long long)R.drawCount, ps, unit, s->addr, r[0xA010] << 8, r[0xA028],\n'
     '          r[REGADDR::CB_TARGET_MASK], r[REGADDR::CB_BLEND0_CONTROL], r[REGADDR::CB_COLOR_CONTROL], r[REGADDR::SX_ALPHA_TEST_CONTROL],\n'
     '          f(REGADDR::SX_ALPHA_REF), r[REGADDR::DB_DEPTH_CONTROL], f(REGADDR::PA_CL_VPORT_XOFFSET), f(REGADDR::PA_CL_VPORT_XSCALE),\n'
     '          f(REGADDR::PA_CL_VPORT_YSCALE));\n'
     '    }\n'
     '  }\n'),
])

# Star Fox Guard (2026-12-07): nn::boss::Initialize must succeed. The game (021C0B1C) only starts its SpotPass
# worker thread (021C0AA8) after a successful Initialize; the title's start-up sequence (021E513C step 5) creates a
# task for that thread anyway and step 6 waits for it for ever. The service is local on a console and works
# offline; the tasks themselves still fail (sfg_hle.cpp and the stubs below).
REPLACEMENTS.setdefault('src/hle/system_stubs.cpp', []).extend([
    ('HLE(nn_boss, Initialize__Q2_2nn4bossFv) { ret(c, kResultFail); }\n'
     'HLE(nn_boss, IsInitialized__Q2_2nn4bossFv) { ret(c, 0); }\n',
     '#ifdef CT_FOREIGN_GUEST\n'
     'HLE(nn_boss, Initialize__Q2_2nn4bossFv) { ret(c, kResultOk); }\n'
     'HLE(nn_boss, IsInitialized__Q2_2nn4bossFv) { ret(c, 1); }\n'
     '#else\n'
     'HLE(nn_boss, Initialize__Q2_2nn4bossFv) { ret(c, kResultFail); }\n'
     'HLE(nn_boss, IsInitialized__Q2_2nn4bossFv) { ret(c, 0); }\n'
     '#endif\n'),
])

# Star Fox Guard VR controls (runtime/sfg_xr_host.cpp, sfg_xr_pad): the VR controllers' buttons, sticks and the
# GamePad-panel touch join the GamePad state of every VPADRead (repeat reads included: sticks and touch are
# taken from `p` on them). After the leftover mods, the Pro Controller zeroing and the gyro-stick check, before
# the buttons become the guest's hold/trig/release. Weak: absent unless the VR host is built; a no-op with VR off.
REPLACEMENTS['src/hle/system_stubs.cpp'].extend([
    ('namespace interp { bool repeat_input(); bool fresh_sticks(); void trace_read(const char*); uint64_t logic_steps(); }\n',
     'namespace interp { bool repeat_input(); bool fresh_sticks(); void trace_read(const char*); uint64_t logic_steps(); }\n'
     '// Star Fox Guard VR controllers (StarFoxGuardRecomp runtime/sfg_xr_host.cpp); weak: absent unless built\n'
     '__attribute__((weak)) void sfg_xr_pad(input::PadState*);\n'),
    ('        motion::right_stick(p.rx, p.ry);  // the game ignores the gyro while it is pushed (gyro diagnostics)\n'
     '    }\n'
     '    uint32_t hold = p.buttons;\n',
     '        motion::right_stick(p.rx, p.ry);  // the game ignores the gyro while it is pushed (gyro diagnostics)\n'
     '    }\n'
     '    if (::sfg_xr_pad) ::sfg_xr_pad(&p);  // Star Fox Guard VR: controllers and the GamePad-panel touch, every read\n'
     '    uint32_t hold = p.buttons;\n'),
])

# Star Fox Guard stereo 3D level 1 (2026-12-08, runtime/sfg_xr_host.cpp): counters for the "[sfg stereo]" log line.
# How many vertex-uniform projection rows project_eye rewrote per eye (eye < 0 is the left eye: eye 0 of the
# renderer; apply_eye_rows counts the rows of eye 1's replayed buffers), how many draws were recorded per eye
# while a stereo mode is on, and how many of those had a camera shift (a 16:9 screen-shaped target, no layout).
# It answers whether the stock stereo mode reaches the game's camera at all. Relaxed atomics: cheap.
REPLACEMENTS['src/gfx/stereo_projection.h'] = [
    ('#include <cmath>\n#include <cstring>\n#include <cstddef>\n',
     '#include <atomic>\n#include <cmath>\n#include <cstring>\n#include <cstddef>\n#include <cstdint>\n#include <cstdlib>\n'),
    ('inline bool project_eye(float* p, float eye, float convergence) {\n'
     '    if (!camera_projection(p)) return false;\n',
     '// StarFoxGuardRecomp diagnostic ([sfg stereo] log line, runtime/sfg_xr_host.cpp); index 0: left eye (eye < 0), 1: right\n'
     'inline std::atomic<uint64_t> projectedRows[2]{};      // projection rows rewritten\n'
     'inline std::atomic<uint64_t> eyeDraws[2]{};           // draws recorded while a stereo mode is on\n'
     'inline std::atomic<uint64_t> eyeShiftedDraws[2]{};    // ... of which with a camera shift\n'
     'inline void count_projected(float eye, uint64_t n = 1) { projectedRows[eye > 0 ? 1 : 0].fetch_add(n, std::memory_order_relaxed); }\n'
     'inline bool project_eye(float* p, float eye, float convergence) {\n'
     '    if (!camera_projection(p)) return false;\n'
     '    count_projected(eye);\n'),
    ('inline void apply_eye_rows(unsigned char* bytes, const EyeRows& rows, float eye, float convergence) {\n',
     'inline void apply_eye_rows(unsigned char* bytes, const EyeRows& rows, float eye, float convergence) {\n'
     '    if (rows.count) count_projected(eye, uint64_t(rows.count));  // StarFoxGuardRecomp diagnostic\n'),
]
# Star Fox Guard head-coupled parallax (2026-12-08, runtime/sfg_xr_host.cpp update_parallax, SFG_VR_PARALLAX): while
# parallaxOn is set, the per-eye camera offsets (parallaxX/Y, game units, set once per XR frame) replace the stock fixed
# +-depth*3.2 in project_eye and apply_eye_rows: x as before (p3 -= ex*p0, p2 -= ex*p0/conv), and the same shear for y on
# the next row of the matrix (p7 -= ey*p5, p6 -= ey*p5/conv). EyeRows remembers p5 and where row 1 sits (yOffset) so the
# replayed eye gets the same y shear. The eye index is the sign of `eye` as before (eye > 0: right eye of the renderer).
REPLACEMENTS['src/gfx/stereo_projection.h'].extend([
    ('    for (int i=0;i<16;++i) if (!std::isfinite(p[i])) return false;\n    return true;\n}\n',
     '    for (int i=0;i<16;++i) if (!std::isfinite(p[i])) return false;\n    return true;\n}\n'
     '// StarFoxGuardRecomp head-coupled parallax (runtime/sfg_xr_host.cpp, SFG_VR_PARALLAX): per render eye (0: left, eye < 0)\n'
     '// the camera offset (x, y) in game units; used instead of the fixed offset while parallaxOn is set.\n'
     'inline std::atomic<bool> parallaxOn{false};\n'
     'inline std::atomic<float> parallaxX[2]{}, parallaxY[2]{};\n'
     '// StarFoxGuardRecomp: set per draw (vulkan/draw.cpp): false -> the stock fixed offset for this draw (a small camera feed)\n'
     'inline thread_local bool drawParallax = true;\n'
     'inline float parallax_min_width() {  // SFG_VR_PARALLAX_MINW, pixels of viewport width; default 480\n'
     '    static const float v = [] { const char* e = std::getenv("SFG_VR_PARALLAX_MINW"); return e && *e ? float(std::atof(e)) : 480.0f; }();\n'
     '    return v;\n'
     '}\n'
     'inline std::atomic<uint64_t> parallaxDraws{0}, fixedDraws{0};  // left-eye draws with a camera shift: parallax / fixed offset\n'
     'constexpr int kViewportSlots = 12;\n'
     'inline std::atomic<uint32_t> viewportKey[kViewportSlots]{};     // width << 16 | height, 0: free\n'
     'inline std::atomic<uint64_t> viewportCount[kViewportSlots]{};\n'
     'inline void note_viewport(float w, float h) {\n'
     '    const uint32_t key = (uint32_t(w + 0.5f) & 0xFFFF) << 16 | (uint32_t(h + 0.5f) & 0xFFFF);\n'
     '    if (!key) return;\n'
     '    for (int i = 0; i < kViewportSlots; ++i) {\n'
     '        uint32_t k = viewportKey[i].load(std::memory_order_relaxed);\n'
     '        if (k == 0 && viewportKey[i].compare_exchange_strong(k, key)) k = key;\n'
     '        if (k == key) { viewportCount[i].fetch_add(1, std::memory_order_relaxed); return; }\n'
     '    }\n'
     '}\n'
     'inline float feed_depth() {  // SFG_VR_FEED_DEPTH: multiplier on the fixed eye offset of the small feeds; default 0.5\n'
     '    static const float v = [] { const char* e = std::getenv("SFG_VR_FEED_DEPTH"); return e && *e ? float(std::atof(e)) : 0.5f; }();\n'
     '    return v;\n'
     '}\n'
     'inline float feed_conv() {  // SFG_VR_FEED_CONV: convergence (game units) for those draws; <= 0: the global one\n'
     '    static const float v = [] { const char* e = std::getenv("SFG_VR_FEED_CONV"); return e && *e ? float(std::atof(e)) : 0.0f; }();\n'
     '    return v;\n'
     '}\n'
     'inline void eye_offsets(float eye, float& ex, float& ey, float& convergence) {\n'
     '    ex = eye; ey = 0;\n'
     '    if (drawParallax && parallaxOn.load(std::memory_order_relaxed)) {\n'
     '        const int i = eye > 0 ? 1 : 0;\n'
     '        ex = parallaxX[i].load(std::memory_order_relaxed); ey = parallaxY[i].load(std::memory_order_relaxed);\n'
     '    } else if (!drawParallax) {  // a small feed: lighter depth, own convergence (project_eye and the replay share this call)\n'
     '        ex = eye*feed_depth();\n'
     '        if (feed_conv() > 0) convergence = feed_conv();\n'
     '    }\n'
     '}\n'),
    ('    count_projected(eye);\n'
     '    const float projectedEye = eye*p[0];\n'
     '    p[2] -= projectedEye/convergence;\n'
     '    p[3] -= projectedEye;\n'
     '    return true;\n',
     '    count_projected(eye);\n'
     '    float ex, ey;\n'
     '    eye_offsets(eye,ex,ey,convergence);\n'
     '    const float projectedEye = ex*p[0];\n'
     '    p[2] -= projectedEye/convergence;\n'
     '    p[3] -= projectedEye;\n'
     '    if (ey != 0) {  // head-coupled parallax: the same shear on the y row (p4..p7)\n'
     '        const float projectedY = ey*p[5];\n'
     '        p[6] -= projectedY/convergence;\n'
     '        p[7] -= projectedY;\n'
     '    }\n'
     '    return true;\n'),
    ('    struct Row { unsigned offset; float p0, p2, p3; };\n',
     '    struct Row { unsigned offset; float p0, p2, p3, p5; int yOffset; };  // yOffset: where the y row (p4..p7) sits, -1: unknown\n'),
    ('    void add(size_t offset, const float* unshifted) {\n'
     '        if (count < 16) rows[count++] = {unsigned(offset), unshifted[0], unshifted[2], unshifted[3]};\n',
     '    void add(size_t offset, const float* unshifted, int yOffset = -1) {  // unshifted: p[0..5]\n'
     '        if (count < 16) rows[count++] = {unsigned(offset), unshifted[0], unshifted[2], unshifted[3], unshifted[5], yOffset};\n'),
    ('        const float projectedEye = eye*row.p0;\n'
     '        const float shifted[2] = {row.p2 - projectedEye/convergence, row.p3 - projectedEye};\n'
     '        std::memcpy(bytes+row.offset+8, shifted, sizeof shifted);\n',
     '        float ex, ey;\n'
     '        eye_offsets(eye,ex,ey,convergence);\n'
     '        const float projectedEye = ex*row.p0;\n'
     '        const float shifted[2] = {row.p2 - projectedEye/convergence, row.p3 - projectedEye};\n'
     '        std::memcpy(bytes+row.offset+8, shifted, sizeof shifted);\n'
     '        if (row.yOffset >= 0) {  // the y row: p6, p7 were 0 unshifted\n'
     '            const float projectedY = ey*row.p5;\n'
     '            const float shiftedY[2] = {-projectedY/convergence, -projectedY};\n'
     '            std::memcpy(bytes+row.yOffset+8, shiftedY, sizeof shiftedY);\n'
     '        }\n'),
    ('        const float unshifted[4] = {p[0],p[1],p[2],p[3]};\n'
     '        if (project_eye(p,eye,convergence)) {\n'
     '            if (rows) rows->add(rowBase+at,unshifted);\n'
     '            std::memcpy(bytes+at,p,16);\n',
     '        const float unshifted[6] = {p[0],p[1],p[2],p[3],p[4],p[5]};\n'
     '        if (project_eye(p,eye,convergence)) {\n'
     '            if (rows) rows->add(rowBase+at,unshifted,int(rowBase+at+16));\n'
     '            std::memcpy(bytes+at,p,32);  // the x row and the y row (parallax)\n'),
])
REPLACEMENTS.setdefault('src/gfx/vulkan/draw.cpp', []).extend([
    ('      ? (stereoEye ? 1.0f : -1.0f)*stereo::frame.depth*stereo::eyeDistanceAtUnitDepth : 0.0f;\n',
     '      ? (stereoEye ? 1.0f : -1.0f)*stereo::frame.depth*stereo::eyeDistanceAtUnitDepth : 0.0f;\n'
     '  if (stereo::frame.mode != stereo::Off) {  // StarFoxGuardRecomp diagnostic: [sfg stereo] counters\n'
     '    stereo::eyeDraws[stereoEye ? 1 : 0].fetch_add(1, std::memory_order_relaxed);\n'
     '    if (cameraEye != 0.0f) stereo::eyeShiftedDraws[stereoEye ? 1 : 0].fetch_add(1, std::memory_order_relaxed);\n'
     '  }\n'),
])

# Star Fox Guard parallax on the main view only (2026-12-08, B5): draw.cpp decides per draw from the viewport width
# (PA_CL_VPORT_XSCALE*2, pixels): at least SFG_VR_PARALLAX_MINW (default 480: main view 640 passes, feeds 320 do not) -> head-coupled
# parallax; narrower (the small security-camera feeds) -> the stock fixed offset, ey = 0. The choice is a thread_local flag
# set in the draw before bind_stage/replay_stage (same thread, same draw call: eye 0's first pass and eye 1's replay agree),
# read by eye_offsets. Counters for the "[sfg stereo]" line: parallaxDraws/fixedDraws (left-eye draws with a camera shift)
# and the viewport sizes seen (note_viewport).
REPLACEMENTS['src/gfx/vulkan/draw.cpp'].append(
    ('    if (cameraEye != 0.0f) stereo::eyeShiftedDraws[stereoEye ? 1 : 0].fetch_add(1, std::memory_order_relaxed);\n'
     '  }\n',
     '    if (cameraEye != 0.0f) stereo::eyeShiftedDraws[stereoEye ? 1 : 0].fetch_add(1, std::memory_order_relaxed);\n'
     '  }\n'
     '  stereo::drawParallax = true;  // StarFoxGuardRecomp: parallax only on the main view (viewport wide enough), else the fixed offset\n'
     '  if (cameraEye != 0.0f) {\n'
     '    float vxs, vys; std::memcpy(&vxs, &r[REGADDR::PA_CL_VPORT_XSCALE], 4); std::memcpy(&vys, &r[REGADDR::PA_CL_VPORT_YSCALE], 4);\n'
     '    const float vw = std::fabs(vxs) * 2, vh = std::fabs(vys) * 2;\n'
     '    stereo::drawParallax = vw >= stereo::parallax_min_width();\n'
     '    if (!stereoEye) {\n'
     '      (stereo::drawParallax ? stereo::parallaxDraws : stereo::fixedDraws).fetch_add(1, std::memory_order_relaxed);\n'
     '      stereo::note_viewport(vw, vh);\n'
     '    }\n'
     '  }\n'))

# Star Fox Guard diagnostic (2026-12-08): SFG_SURFACE_LOG hooks in the draw (the helpers are in graphics.py's surfaces.cpp
# entry): colour render-target binds with draw counts after the targets resolve, and GPU-written textures a draw samples.
REPLACEMENTS.setdefault('src/gfx/vulkan/draw.cpp', []).extend([
    ('using namespace Latte;\nnamespace gfxvk {\nnamespace {\n',
     'using namespace Latte;\nnamespace gfxvk {\n'
     'extern int sfg_surf_start;  // StarFoxGuardRecomp diagnostic: SFG_SURFACE_LOG (surfaces.cpp); -1 = off\n'
     'bool sfg_surf_window();\n'
     'void sfg_surf_draw(const Surface* const* colors, const Surface* depth, const float* vp, uint32_t tl, uint32_t br);\n'
     'void sfg_surf_sampled(const Surface* s);\n'
     'namespace {\n'),
    ('  rprof::mark(rprof::kTargets);\n',
     '  rprof::mark(rprof::kTargets);\n'
     '  if (sfg_surf_start >= 0 && sfg_surf_window()) {  // StarFoxGuardRecomp diagnostic: SFG_SURFACE_LOG, a colour bind\n'
     '    auto reg = [&](uint32_t i) { float v; std::memcpy(&v, &r[i], 4); return v; };\n'
     '    const float vpv[4] = {reg(REGADDR::PA_CL_VPORT_XOFFSET) - reg(REGADDR::PA_CL_VPORT_XSCALE),\n'
     '                          reg(REGADDR::PA_CL_VPORT_YOFFSET) - reg(REGADDR::PA_CL_VPORT_YSCALE),\n'
     '                          reg(REGADDR::PA_CL_VPORT_XSCALE) * 2, reg(REGADDR::PA_CL_VPORT_YSCALE) * 2};\n'
     '    const Surface* cs[8];\n'
     '    for (int i = 0; i < 8; ++i) cs[i] = colors[i];\n'
     '    sfg_surf_draw(cs, depth, vpv, r[REGADDR::PA_SC_GENERIC_SCISSOR_TL], r[REGADDR::PA_SC_GENERIC_SCISSOR_BR]);\n'
     '  }\n'),
])
