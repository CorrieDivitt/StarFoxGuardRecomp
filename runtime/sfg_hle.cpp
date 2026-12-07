// Star Fox Guard imports that neither the reference runtime nor the files inherited from
// CaptainToadRecomp provide. Added in the order the game reaches them (build\analysis lists all 264).
// Built into the full runtime through CT_EXTRA_SOURCES.
#include "runtime.h"
#include <atomic>

// ---------------------------------------------------------------- proc_ui
// The game hands over buffers in which Cafe OS would keep MEM1 and the foreground bucket while the
// game is in the background (HOME Menu, another application). This runtime never sends the game to
// the background (ProcUIProcessMessages always answers "in foreground"), so nothing is ever stored.
HLE(proc_ui, ProcUISetMEM1Storage) {}
HLE(proc_ui, ProcUISetBucketStorage) {}
// (type, callback, param, priority, core): background/foreground notifications per core; never sent.
HLE(proc_ui, ProcUIRegisterCallbackCore) {}

// ---------------------------------------------------------------- coreinit: locked cache
// On the Wii U each core has 16 KiB of data cache that a program can lock and use as very fast scratch
// memory, filled from and written back to main memory in 32-byte blocks ("DMA"). The engine takes
// 0x3000 bytes of it on every worker thread at start-up and gives up when it gets none; its render and
// sound code take 2-8 KiB more on other threads of the same core. Here every guest thread has its own
// 16 KiB (one shared 16 KiB per core ran out: 18,891 refused 8 KiB requests on core 2 in one run),
// handed out in 512-byte units; a transfer is a plain copy that is complete when the call returns.
// The blocks sit at and above the console's locked-cache address 0xFFC00000 (16 KiB apart, up to 256
// threads): games check the range. Star Fox Guard's scratch allocator frees only addresses at or
// above 0xFF000000 (02197FF8); in ordinary memory nothing was ever freed. The whole 4 GiB of guest
// memory is mapped, so the range needs no set-up. Behaviour follows Cemu's coreinit_LockedCache.cpp
// (MPL-2.0) apart from the per-thread blocks.
#include <cstring>
#include <mutex>
#include <cstdlib>
#include <algorithm>
#include <vector>
#include <unordered_map>
namespace {
constexpr uint32_t kLcSize = 0x4000, kLcUnit = 0x200, kLcUnits = kLcSize / kLcUnit, kLcSlots = 256;
struct LockedCache {
    uint32_t base = 0;             // guest address of this thread's 16 KiB
    uint8_t owner[kLcUnits] = {};  // 0 free, else 1 + index of the allocation's first unit
    int enabled = 0;               // LCEnableDMA nesting
};
std::unordered_map<uint32_t, LockedCache> g_lc;  // by guest OSThread
std::mutex g_lc_mutex;
uint32_t g_lc_next = 0;  // blocks handed out so far
LockedCache& lc_of(Cpu* c) {
    const uint32_t thread = threads::current_thread();
    LockedCache& lc = g_lc[thread];
    if (!lc.base) {
        if (g_lc_next >= kLcSlots) fatal("[ct-stop] more than %u threads use the locked cache", kLcSlots);
        lc.base = 0xFFC00000u + g_lc_next++ * kLcSize;
        LOG("[sfg-lc] thread %08X (core %u): locked cache at %08X", thread, c->core, lc.base);
    }
    return lc;
}
uint8_t* host(uint32_t guest) { return (uint8_t*)PPC_MEM_BASE + guest; }
}
HLE(coreinit, LCEnableDMA) { std::lock_guard<std::mutex> lk(g_lc_mutex); lc_of(c).enabled++; ret(c, 1); }
HLE(coreinit, LCDisableDMA) { std::lock_guard<std::mutex> lk(g_lc_mutex); LockedCache& lc = lc_of(c); if (lc.enabled > 0) lc.enabled--; }
HLE(coreinit, LCGetAllocatableSize) {  // the largest run of free units, in bytes
    std::lock_guard<std::mutex> lk(g_lc_mutex);
    LockedCache& lc = lc_of(c);
    uint32_t best = 0, run = 0;
    for (uint32_t i = 0; i < kLcUnits; i++) { run = lc.owner[i] ? 0 : run + 1; if (run > best) best = run; }
    ret(c, best * kLcUnit);
}
HLE(coreinit, LCAlloc) {  // (bytes): rounded up to 512; null when no run of that size is free
    std::lock_guard<std::mutex> lk(g_lc_mutex);
    LockedCache& lc = lc_of(c);
    const uint32_t units = (arg(c, 0) + kLcUnit - 1) / kLcUnit;
    if (units == 0 || units > kLcUnits) { ret(c, 0); return; }
    for (uint32_t first = 0; first + units <= kLcUnits; first++) {
        uint32_t n = 0;
        while (n < units && !lc.owner[first + n]) n++;
        if (n < units) { first += n; continue; }
        for (uint32_t i = 0; i < units; i++) lc.owner[first + i] = uint8_t(first + 1);
        ret(c, lc.base + first * kLcUnit);
        return;
    }
    static int refused = 0;
    if (refused++ < 20) LOG("[sfg-lc] thread %08X: no room for %u bytes (lr %08X)", threads::current_thread(), arg(c, 0), c->lr);
    ret(c, 0);
}
HLE(coreinit, LCDealloc) {  // (address returned by LCAlloc)
    std::lock_guard<std::mutex> lk(g_lc_mutex);
    LockedCache& lc = lc_of(c);
    const uint32_t a = arg(c, 0);
    if (a < lc.base || a >= lc.base + kLcSize) return;
    const uint8_t tag = uint8_t((a - lc.base) / kLcUnit + 1);
    for (uint32_t i = 0; i < kLcUnits; i++) if (lc.owner[i] == tag) lc.owner[i] = 0;
}
// (destination in the locked cache, source in memory, 32-byte blocks; 0 means 128 blocks)
HLE(coreinit, LCLoadDMABlocks) {
    const uint32_t blocks = arg(c, 2) ? arg(c, 2) : 128;
    std::memmove(host(arg(c, 0)), host(arg(c, 1)), size_t(blocks) * 32);
}
// (destination in memory, source in the locked cache, 32-byte blocks; 0 means 128 blocks)
HLE(coreinit, LCStoreDMABlocks) {
    const uint32_t blocks = arg(c, 2) ? arg(c, 2) : 128;
    std::memmove(host(arg(c, 0)), host(arg(c, 1)), size_t(blocks) * 32);
}
HLE(coreinit, LCWaitDMAQueue) {}  // every transfer above has finished when it returns

// Save states (runtime/sfg_frame.cpp): the locked cache lies outside the memory a state holds, so its
// blocks (which thread has which, the units in use) and their contents travel in the 'SFGH' section.
// Blocks handed out after the save keep their place (the next free block never goes back).
#include "savestate.h"
void sfg_lc_ss_save(ss::Writer& w) {
    std::lock_guard<std::mutex> lk(g_lc_mutex);
    std::vector<std::pair<uint32_t, LockedCache>> v(g_lc.begin(), g_lc.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first < b.first; });
    w.u32(g_lc_next);
    w.u32((uint32_t)v.size());
    for (auto& [thread, lc] : v) { w.u32(thread); w.u32(lc.base); w.u32((uint32_t)lc.enabled); w.bytes(lc.owner, kLcUnits); }
    w.bytes(host(0xFFC00000u), size_t(g_lc_next) * kLcSize);
}
bool sfg_lc_ss_check(ss::Reader& r, std::string& why) {
    const uint32_t n_blocks = r.u32(), n = r.u32();
    if (!r.ok || n_blocks > kLcSlots || n > kLcSlots || !r.bytes(nullptr, size_t(n) * (12 + kLcUnits) + size_t(n_blocks) * kLcSize)) {
        why = "corrupt locked-cache section";
        return false;
    }
    return true;
}
void sfg_lc_ss_load(ss::Reader& r) {
    std::lock_guard<std::mutex> lk(g_lc_mutex);
    const uint32_t n_blocks = r.u32(), n = r.u32();
    g_lc.clear();
    for (uint32_t i = 0; i < n && r.ok; i++) {
        const uint32_t thread = r.u32();
        LockedCache& lc = g_lc[thread];
        lc.base = r.u32();
        lc.enabled = (int)r.u32();
        r.bytes(lc.owner, kLcUnits);
    }
    r.bytes(host(0xFFC00000u), size_t(n_blocks) * kLcSize);
    g_lc_next = std::max(g_lc_next, n_blocks);
}

// ---------------------------------------------------------------- coreinit: file system
// (client, block, buffer, size, count, position, handle, flags, error mask): a read from a given place
// in the file. CRI's file reader uses nothing else for the two .cpk archives. Done as the reference's
// own seek followed by its read, so save-file limits and path handling stay in one place. One thread
// reads a given handle at a time (CRI's reader thread), so the two steps are not interleaved.
std::atomic<uint64_t> g_sfg_read_bytes{0}, g_sfg_read_calls{0};  // diagnostic totals (sfg_frame.cpp SFG_SCENE_LOG)
HLE(coreinit, FSReadFileWithPos) {
    static const PpcFunc set_pos = hle_find("coreinit", "FSSetPosFile"), read = hle_find("coreinit", "FSReadFile");
    if (!set_pos || !read) fatal("[ct-stop] FSSetPosFile / FSReadFile are unavailable for FSReadFileWithPos");
    const uint32_t client = arg(c, 0), block = arg(c, 1), buffer = arg(c, 2), size = arg(c, 3), count = arg(c, 4),
                   pos = arg(c, 5), handle = arg(c, 6), flags = arg(c, 7);
    Cpu call = *c;
    call.r[3] = client; call.r[4] = block; call.r[5] = handle; call.r[6] = pos; call.r[7] = 0xFFFFFFFFu;
    set_pos(&call);
    if ((int32_t)call.r[3] < 0) { ret(c, call.r[3]); return; }
    call = *c;
    call.r[3] = client; call.r[4] = block; call.r[5] = buffer; call.r[6] = size; call.r[7] = count;
    call.r[8] = handle; call.r[9] = flags; call.r[10] = 0xFFFFFFFFu;
    read(&call);
    if ((int32_t)call.r[3] > 0) { g_sfg_read_bytes += uint64_t(call.r[3]) * size; g_sfg_read_calls++; }
    ret(c, call.r[3]);
}
// Save quota bookkeeping is the console's; files are written when the game writes them.
HLE(coreinit, FSFlushQuota) { ret(c, 0); }

// ---------------------------------------------------------------- coreinit: small queries
HLE(coreinit, OSIsMainCore) { ret(c, c->core == 1); }             // core 1 runs the program's main thread
HLE(coreinit, OSIsHomeButtonMenuEnabled) { ret(c, 1); }           // as on a retail console; there is no HOME Menu here
// (address out, size out): the memory a foreground program may use beside MEM1 and MEM2. The reference
// maps the whole bucket (mem::kFgBucket); this game builds its own heap over it.
HLE(coreinit, OSGetForegroundBucket) {
    if (arg(c, 0)) st32(arg(c, 0), mem::kFgBucket);
    if (arg(c, 1)) st32(arg(c, 1), mem::kFgBucketSize);
    ret(c, 1);
}
HLE(coreinit, OSGetForegroundBucketFreeArea) {
    if (arg(c, 0)) st32(arg(c, 0), mem::kFgBucket);
    if (arg(c, 1)) st32(arg(c, 1), mem::kFgBucketSize);
    LOG("[sfg] foreground bucket free area %08X + %08X handed to the game", mem::kFgBucket, mem::kFgBucketSize);
    ret(c, 1);
}
// Auto power-down ("APD") is a console setting; it is off here.
HLE(coreinit, IMIsAPDEnabledBySysSettings) { if (arg(c, 0)) st32(arg(c, 0), 0); ret(c, 0); }
HLE(coreinit, IMGetAPDPeriod) { if (arg(c, 0)) st32(arg(c, 0), 3600); ret(c, 0); }
HLE(coreinit, IMGetTimeBeforeAPD) { if (arg(c, 0)) st32(arg(c, 0), 3600); ret(c, 0); }

// ---------------------------------------------------------------- vpad / padscore set-up
// Tuning of the GamePad's and Wii Remotes' sensors, button repeat and pointer: the reference input
// layer has none of these to tune. No Wii Remote is ever connected, so the callbacks are never called;
// registering returns the previous callback (none).
HLE(vpad, VPADSetAccParam) {}
HLE(vpad, VPADSetBtnRepeat) {}
HLE(padscore, KPADReset) { ret(c, 0); }
HLE(padscore, KPADSetAccParam) {}
HLE(padscore, KPADSetBtnRepeat) {}
HLE(padscore, KPADSetDistParam) {}
HLE(padscore, KPADSetHoriParam) {}
HLE(padscore, KPADSetPosParam) {}
HLE(padscore, KPADEnableStickCrossClamp) {}
HLE(padscore, KPADSetControlDpdCallback) {}
HLE(padscore, KPADSetControlMplsCallback) {}
HLE(padscore, KPADSetSamplingCallback) { ret(c, 0); }
HLE(padscore, KPADSetConnectCallback) { ret(c, 0); }
HLE(padscore, WPADDisableBluetooth) {}
HLE(padscore, WPADResetAutoSleepTimeCount) {}
// The game waits in a loop until the Wii Remote library reports 1 (ready).
HLE(padscore, WPADGetStatus) { ret(c, 1); }

// ---------------------------------------------------------------- coreinit: 64-bit compare-and-swap
// (address, expected, new value): the engine's lock-free lists keep a pointer and a counter in one
// 64-bit word. The 32-bit PowerPC has no 64-bit reserved load, so on the console this call is the only
// thing that updates such a word atomically, and one host lock around every 64-bit swap is enough.
// Big-endian in game memory: the high word first. Returns 1 when the word held the expected value.
HLE(coreinit, OSCompareAndSwapAtomic64) {
    static std::mutex m;
    const uint32_t a = arg(c, 0);
    const uint64_t expected = arg64(c, 5), wanted = arg64(c, 7);  // r5:r6 and r7:r8 (r4 is padding)
    std::lock_guard<std::mutex> lk(m);
    const uint64_t now = ((uint64_t)ld32(a) << 32) | ld32(a + 4);
    if (now != expected) { ret(c, 0); return; }
    st32(a, (uint32_t)(wanted >> 32));
    st32(a + 4, (uint32_t)wanted);
    ret(c, 1);
}

// ---------------------------------------------------------------- nsyskbd (USB keyboard)
// No USB keyboard is ever attached: set-up succeeds, every channel reads as disconnected (status 1;
// 0 means attached, the game then reads keys) and KBDGetKey reports no key (non-zero; the game reads
// keys while it returns 0).
HLE(nsyskbd, KBDInit) { ret(c, 0); }
HLE(nsyskbd, KBDInitRegionJP) { ret(c, 0); }
HLE(nsyskbd, KBDSetCountry) { ret(c, 0); }
HLE(nsyskbd, KBDSetLedsRetry) { ret(c, 0); }
HLE(nsyskbd, KBDGetChannelStatus) { if (arg(c, 1)) st32(arg(c, 1), 1); ret(c, 0); }
HLE(nsyskbd, KBDGetModState) { if (arg(c, 1)) st32(arg(c, 1), 0); ret(c, 0); }
HLE(nsyskbd, KBDGetKey) { ret(c, uint32_t(-1)); }

// ---------------------------------------------------------------- vpad gyro settings
// The GamePad gyro corrections the game may switch: the reference has no GamePad gyro to correct.
HLE(vpad, VPADIsEnableGyroZeroPlay) { ret(c, 0); }
HLE(vpad, VPADIsEnableGyroZeroDrift) { ret(c, 0); }
HLE(vpad, VPADIsEnableGyroDirRevise) { ret(c, 0); }
HLE(vpad, VPADIsEnableGyroAccRevise) { ret(c, 0); }

// ---------------------------------------------------------------- snd_core device settings
// (device, input channels, output channels, matrix): how Wwise's 6 channels are mixed down per output.
// The reference mixer does its own down-mix to the host's speakers, so the matrix is accepted unused.
HLE(snd_core, AXSetDeviceRemixMatrix) {
    static bool logged = false;
    if (!logged) { logged = true; LOG("[sfg-ax] AXSetDeviceRemixMatrix(%u, %u in, %u out) accepted; the host mixer down-mixes itself", arg(c, 0), arg(c, 1), arg(c, 2)); }
    ret(c, 0);
}
// (mode out): the GamePad's virtual-surround mode: off.
HLE(snd_core, AXGetDRCVSMode) { if (arg(c, 0)) st32(arg(c, 0), 0); ret(c, 0); }

// ---------------------------------------------------------------- gx2: copies and apertures
// Built on the reference's GX2CopySurface (whole level and slice), called with the arguments it takes.
namespace {
void copy_surface(Cpu* c, uint32_t src, uint32_t srcMip, uint32_t srcSlice, uint32_t dst, uint32_t dstMip, uint32_t dstSlice) {
    static const PpcFunc copy = hle_find("gx2", "GX2CopySurface");
    if (!copy) fatal("[ct-stop] GX2CopySurface is unavailable");
    Cpu call = *c;
    call.r[3] = src; call.r[4] = srcMip; call.r[5] = srcSlice;
    call.r[6] = dst; call.r[7] = dstMip; call.r[8] = dstSlice;
    copy(&call);
}
}
// (src, srcMip, srcSlice, dst, dstMip, dstSlice, rect count, source rects, destination points)
// APPROXIMATION: copies the whole level instead of the listed rectangles (logged the first times).
HLE(gx2, GX2CopySurfaceEx) {
    static int logged = 0;
    if (logged < 4) {
        logged++;
        const uint32_t rects = arg(c, 7);
        LOG("[sfg-gx2] GX2CopySurfaceEx %08X -> %08X, %u rect(s), first %d,%d-%d,%d: copied whole (approximation)", arg(c, 0), arg(c, 3),
            arg(c, 6), rects ? (int32_t)ld32(rects) : 0, rects ? (int32_t)ld32(rects + 4) : 0, rects ? (int32_t)ld32(rects + 8) : 0,
            rects ? (int32_t)ld32(rects + 12) : 0);
    }
    copy_surface(c, arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3), arg(c, 4), arg(c, 5));
}
// (depth buffer, destination texture surface, mip, slice): GX2DepthBuffer starts with its GX2Surface;
// its view mip and first slice follow at +0x74 and +0x78.
HLE(gx2, GX2ConvertDepthBufferToTextureSurface) {
    const uint32_t db = arg(c, 0);
    copy_surface(c, db, ld32(db + 0x74), ld32(db + 0x78), arg(c, 1), arg(c, 2), arg(c, 3));
}
// (surface, mip, slice, endian swap, handle out, address out): a linear CPU view of a tiled surface.
// NOT IMPLEMENTED: hands out the surface's own image memory (tiled, not linear); logged.
// Tiling apertures: the CPU's linear view of a tiled surface. The game locks small surfaces this way
// to read GPU results on the CPU (the 8x8 RGBA8 copies of its exposure pass, 026A6A40/026A6A7C, then
// GX2FreeTilingAperture at 026A6B38). The GPU's picture never reaches guest memory by itself (the
// Vulkan renderer writes back linear surfaces only), so the aperture is made here: the surface level is
// copied with GX2CopySurface into a temporary linear-aligned surface (written back to guest memory by
// the renderer, or detiled from guest memory when the GPU never drew it), then packed at the surface's
// own pitch into a buffer the game reads. Buffers are pooled by size (runtime memory is never freed).
// CPU writes through an aperture (the game writes its exposure result this way) are tiled back into the
// surface by GX2FreeTilingAperture: a CPU GX2CopySurface from a linear surface, which also makes the
// renderer upload the new contents. SFG_APERTURE_LOG=1 logs each aperture.
namespace {
struct Aperture { uint32_t buf = 0, size = 0, sum = 0; bool used = false;
    uint32_t surf = 0, level = 0, slice = 0, w = 0, h = 0, pitch = 0, bpe = 0, swap = 0; };
std::mutex g_ap_mu;
std::vector<Aperture> g_ap;
std::vector<Aperture> g_ap_back;  // linear sources for writing an aperture back (never GPU copy targets)
uint32_t g_ap_tmp = 0;  // temporary linear GX2Surface (0x74 bytes)
uint32_t ap_bytes_per_element(uint32_t format) {
    switch (format & 0x3F) {
    case 0x01: case 0x02: return 1;
    case 0x05: case 0x06: case 0x07: case 0x08: case 0x0A: case 0x0B: case 0x0C: return 2;
    case 0x0D: case 0x0E: case 0x0F: case 0x10: case 0x11: case 0x16: case 0x19: case 0x1A: case 0x1B: return 4;
    case 0x1D: case 0x1E: case 0x1F: case 0x20: return 8;
    case 0x22: case 0x23: return 16;
    default: return 0;  // compressed and unusual formats
    }
}
uint32_t ap_sum(uint32_t addr, uint32_t size) {
    uint32_t h = 2166136261u;
    const uint8_t* p = mem::ptr(addr);
    for (uint32_t i = 0; i < size; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}
}  // namespace
// Save states: an aperture is open only inside the game's exposure code, never at the frame start; a
// save waits until none is (runtime/sfg_frame.cpp sfg_ss_ready). The pool lies in runtime memory.
bool sfg_ap_ss_ready(std::string& why) {
    std::lock_guard<std::mutex> lk(g_ap_mu);
    for (auto& a : g_ap)
        if (a.used) { why = "a tiling aperture is open"; return false; }
    return true;
}
HLE(gx2, GX2AllocateTilingApertureEx) {
    static const bool verbose = getenv("SFG_APERTURE_LOG") != nullptr;
    static const PpcFunc copy = hle_find("gx2", "GX2CopySurface");
    static const PpcFunc calc = hle_find("gx2", "GX2CalcSurfaceSizeAndAlignment");
    const uint32_t s = arg(c, 0), level = arg(c, 1), slice = arg(c, 2), endian = arg(c, 3), outHandle = arg(c, 4), outAddr = arg(c, 5);
    const uint32_t format = ld32(s + 0x14), bpe = ap_bytes_per_element(format);
    const uint32_t w = std::max<uint32_t>(ld32(s + 4) >> level, 1), h = std::max<uint32_t>(ld32(s + 8) >> level, 1);
    const uint32_t pitch = level == 0 ? ld32(s + 0x3C) : std::max<uint32_t>(ld32(s + 0x3C) >> level, w);
    if (!copy || !calc || !bpe || level >= std::max<uint32_t>(ld32(s + 0x10), 1)) {
        static int logged = 0;
        if (logged++ < 8) LOG("[sfg-gx2] GX2AllocateTilingApertureEx(%08X, mip %u, slice %u): format %03X not supported, image %08X given as is", s, level, slice, format, ld32(s + 0x24));
        if (outHandle) st32(outHandle, 0);
        if (outAddr) st32(outAddr, ld32(s + 0x24));
        return;
    }
    std::lock_guard<std::mutex> lk(g_ap_mu);
    if (!g_ap_tmp) g_ap_tmp = mem::runtime_alloc(0x80, 0x40);
    // the temporary surface: this level as a single 2D linear-aligned level
    for (uint32_t i = 0; i < 0x74; i += 4) st32(g_ap_tmp + i, ld32(s + i));
    st32(g_ap_tmp + 0x00, 1);           // dim 2D
    st32(g_ap_tmp + 0x04, w);
    st32(g_ap_tmp + 0x08, h);
    st32(g_ap_tmp + 0x0C, 1);           // depth
    st32(g_ap_tmp + 0x10, 1);           // levels
    st32(g_ap_tmp + 0x18, 0);           // aa
    st32(g_ap_tmp + 0x24, 0);
    st32(g_ap_tmp + 0x2C, 0);
    st32(g_ap_tmp + 0x30, 1);           // GX2_TILE_MODE_LINEAR_ALIGNED
    st32(g_ap_tmp + 0x34, 0);           // swizzle
    Cpu call = *c;
    call.r[3] = g_ap_tmp;
    calc(&call);
    const uint32_t tmpSize = ld32(g_ap_tmp + 0x20), tmpPitch = ld32(g_ap_tmp + 0x3C);
    const uint32_t apSize = pitch * h * bpe;
    auto take = [&](uint32_t size) -> int {
        for (size_t i = 0; i < g_ap.size(); i++)
            if (!g_ap[i].used && g_ap[i].size == size) { g_ap[i].used = true; return (int)i; }
        Aperture a; a.buf = mem::runtime_alloc(size, 0x100); a.size = size; a.used = true;
        g_ap.push_back(a);
        return (int)g_ap.size() - 1;
    };
    const int ti = take(std::max<uint32_t>(tmpSize, 0x100));
    const int ai = take(std::max<uint32_t>(apSize, 0x100));
    st32(g_ap_tmp + 0x24, g_ap[ti].buf);
    call = *c;
    call.r[3] = s; call.r[4] = level; call.r[5] = slice;
    call.r[6] = g_ap_tmp; call.r[7] = 0; call.r[8] = 0;
    copy(&call);
    // pack at the surface's pitch, with the endian swap asked for (0 none, 1 8in16, 2 8in32, 3 default)
    const uint32_t swap = endian == 3 ? (bpe == 2 ? 1 : bpe >= 4 ? 2 : 0) : endian;
    const uint8_t* src = mem::ptr(g_ap[ti].buf);
    uint8_t* dst = mem::ptr(g_ap[ai].buf);
    for (uint32_t y = 0; y < h; y++) {
        memcpy(dst + size_t(y) * pitch * bpe, src + size_t(y) * tmpPitch * bpe, size_t(w) * bpe);
        if (swap == 1)
            for (uint32_t i = 0; i + 1 < w * bpe; i += 2) std::swap(dst[size_t(y) * pitch * bpe + i], dst[size_t(y) * pitch * bpe + i + 1]);
        else if (swap == 2)
            for (uint32_t i = 0; i + 3 < w * bpe; i += 4) {
                uint8_t* q = dst + size_t(y) * pitch * bpe + i;
                std::swap(q[0], q[3]); std::swap(q[1], q[2]);
            }
    }
    g_ap[ti].used = false;
    g_ap[ai].sum = ap_sum(g_ap[ai].buf, g_ap[ai].size);
    g_ap[ai].surf = s; g_ap[ai].level = level; g_ap[ai].slice = slice; g_ap[ai].w = w; g_ap[ai].h = h;
    g_ap[ai].pitch = pitch; g_ap[ai].bpe = bpe; g_ap[ai].swap = swap;
    static int logged = 0;
    if (verbose || logged++ < 4)
        LOG("[sfg-gx2] tiling aperture %d: %08X mip %u slice %u, format %03X %ux%u pitch %u endian %u -> %08X (first texel %08X)", ai + 1, s, level, slice,
            format, w, h, pitch, endian, g_ap[ai].buf, ld32(g_ap[ai].buf));
    if (outHandle) st32(outHandle, uint32_t(ai + 1));
    if (outAddr) st32(outAddr, g_ap[ai].buf);
}
HLE(gx2, GX2FreeTilingAperture) {
    static const bool verbose = getenv("SFG_APERTURE_LOG") != nullptr;
    static const PpcFunc copy = hle_find("gx2", "GX2CopySurface");
    static const PpcFunc calc = hle_find("gx2", "GX2CalcSurfaceSizeAndAlignment");
    const uint32_t handle = arg(c, 0);
    std::lock_guard<std::mutex> lk(g_ap_mu);
    if (!handle || handle > g_ap.size()) return;
    Aperture& a = g_ap[handle - 1];
    if (!a.used) return;
    a.used = false;
    if (ap_sum(a.buf, a.size) == a.sum) return;  // only read
    // the temporary linear surface again, then its texels from the aperture (pitch, endian swap undone)
    const uint32_t s = a.surf;
    for (uint32_t i = 0; i < 0x74; i += 4) st32(g_ap_tmp + i, ld32(s + i));
    st32(g_ap_tmp + 0x00, 1); st32(g_ap_tmp + 0x04, a.w); st32(g_ap_tmp + 0x08, a.h); st32(g_ap_tmp + 0x0C, 1);
    st32(g_ap_tmp + 0x10, 1); st32(g_ap_tmp + 0x18, 0); st32(g_ap_tmp + 0x24, 0); st32(g_ap_tmp + 0x2C, 0);
    st32(g_ap_tmp + 0x30, 1); st32(g_ap_tmp + 0x34, 0);
    Cpu call = *c;
    call.r[3] = g_ap_tmp;
    calc(&call);
    const uint32_t tmpSize = std::max<uint32_t>(ld32(g_ap_tmp + 0x20), 0x100), tmpPitch = ld32(g_ap_tmp + 0x3C);
    Aperture* back = nullptr;
    for (auto& b : g_ap_back) if (b.size == tmpSize) { back = &b; break; }
    if (!back) { Aperture b; b.buf = mem::runtime_alloc(tmpSize, 0x100); b.size = tmpSize; g_ap_back.push_back(b); back = &g_ap_back.back(); }
    uint8_t* dst = mem::ptr(back->buf);
    const uint8_t* src = mem::ptr(a.buf);
    for (uint32_t y = 0; y < a.h; y++) {
        uint8_t* row = dst + size_t(y) * tmpPitch * a.bpe;
        memcpy(row, src + size_t(y) * a.pitch * a.bpe, size_t(a.w) * a.bpe);
        if (a.swap == 1)
            for (uint32_t i = 0; i + 1 < a.w * a.bpe; i += 2) std::swap(row[i], row[i + 1]);
        else if (a.swap == 2)
            for (uint32_t i = 0; i + 3 < a.w * a.bpe; i += 4) { std::swap(row[i], row[i + 3]); std::swap(row[i + 1], row[i + 2]); }
    }
    st32(g_ap_tmp + 0x24, back->buf);
    call = *c;
    call.r[3] = g_ap_tmp; call.r[4] = 0; call.r[5] = 0;
    call.r[6] = s; call.r[7] = a.level; call.r[8] = a.slice;
    copy(&call);
    static int logged = 0;
    if (verbose || logged++ < 4)
        LOG("[sfg-gx2] tiling aperture %u written back: %08X mip %u slice %u, format %03X %ux%u (first texel %08X)", handle, s, a.level, a.slice,
            ld32(s + 0x14), a.w, a.h, ld32(a.buf));
}

// ---------------------------------------------------------------- coreinit: thread count
HLE(coreinit, OSCheckActiveThreads) { ret(c, threads::diagnostic_count()); }

// (event, initial value, mode, name): OSInitEvent with a name for the debugger.
HLE(coreinit, OSInitEventEx) {
    static const PpcFunc init = hle_find("coreinit", "OSInitEvent");
    if (!init) fatal("[ct-stop] OSInitEvent is unavailable for OSInitEventEx");
    Cpu call = *c;
    init(&call);
}

// ---------------------------------------------------------------- offline: network, friends, account
// Nintendo Network closed in April 2024 and this runtime has no network at all. The game is told so as
// plainly as the calls allow: not connected, friends service not online, log-in refused. nn::Result:
// 0 = success, top bit set = failure.
namespace { constexpr uint32_t kResultFailure = 0xA0A00500u; }
// 2026-12-07: the game's connect thread (024018D0, state word 100F9A38) retries ConnectAsync for ever when the call
// itself fails, and its busy flag 100F9A44 then never clears: the title's start-up sequence (021E513C step 4) waits on
// it behind NOW LOADING. A console with no network accepts the call and reports the failure through GetStatus
// (-1 = failed) and GetLastErrorCode (reference stub: 1100); the game then carries on offline.
HLE(nn_ac, ConnectAsync__Q2_2nn2acFv) { ret(c, 0); }
HLE(nn_ac, IsApplicationConnected__Q2_2nn2acFPb) { if (arg(c, 0)) st8(arg(c, 0), 0); ret(c, 0); }
HLE(nn_ac, GetStatus__Q2_2nn2acFPQ3_2nn2ac6Status) { if (arg(c, 0)) st32(arg(c, 0), 0xFFFFFFFFu); ret(c, 0); }
HLE(nn_ac, GetCloseStatus__Q2_2nn2acFPQ3_2nn2ac6Status) { if (arg(c, 0)) st32(arg(c, 0), 0); ret(c, 0); }
HLE(nn_ac, GetAssignedAddress__Q2_2nn2acFPUl) { if (arg(c, 0)) st32(arg(c, 0), 0); ret(c, kResultFailure); }
HLE(nn_ac, GetAssignedSubnet__Q2_2nn2acFPUl) { if (arg(c, 0)) st32(arg(c, 0), 0); ret(c, kResultFailure); }
HLE(nn_fp, Initialize__Q2_2nn2fpFv) { ret(c, 0); }
HLE(nn_fp, Finalize__Q2_2nn2fpFv) { ret(c, 0); }
HLE(nn_fp, IsInitialized__Q2_2nn2fpFv) { ret(c, 1); }
HLE(nn_fp, IsOnline__Q2_2nn2fpFv) { ret(c, 0); }
HLE(nn_fp, LoginAsync__Q2_2nn2fpFPFQ2_2nn6ResultPv_vPv) { ret(c, kResultFailure); }  // no callback follows
HLE(nn_fp, Logout__Q2_2nn2fpFv) { ret(c, 0); }
HLE(nn_fp, SetNotificationHandler__Q2_2nn2fpFUiPFQ3_2nn2fp16NotificationTypeUiPv_vPv) { ret(c, 0); }
// One local account. Its name and ids are fixed placeholders.
HLE(nn_act, GetUuid__Q2_2nn3actFP7ACTUuid) {
    if (arg(c, 0)) for (int i = 0; i < 16; i += 4) st32(arg(c, 0) + i, 0x53464700u + i);
    ret(c, 0);
}
HLE(nn_act, GetTransferableIdEx__Q2_2nn3actFPULUiUc) { if (arg(c, 0)) { st32(arg(c, 0), 0); st32(arg(c, 0) + 4, 0x5346471u); } ret(c, 0); }
HLE(nn_act, GetAccountId__Q2_2nn3actFPc) { if (arg(c, 0)) mem::write_cstr(arg(c, 0), "player", 17); ret(c, 0); }
HLE(nn_act, GetMiiName__Q2_2nn3actFPw) {  // UTF-16 big-endian, at most 10 characters and the terminator
    static const char name[] = "Player";
    if (arg(c, 0)) { for (int i = 0; i <= 6; i++) st16(arg(c, 0) + 2 * i, (uint16_t)name[i]); }
    ret(c, 0);
}
// nn::boss::TaskResult wraps an nn::Result (the first word).
HLE(nn_boss, __ct__Q3_2nn4boss10TaskResultFQ2_2nn6Result) { st32(arg(c, 0), arg(c, 1)); ret(c, arg(c, 0)); }
HLE(nn_boss, IsFailure__Q3_2nn4boss10TaskResultCFv) { ret(c, (ld32(arg(c, 0)) >> 31) & 1); }
// 2026-12-07: the rest of nn_boss (SpotPass), reached by the title's start-up sequence (021C0D8C from 021E513C step 5).
// Offline answers: objects construct, every set-up, run and read fails, nothing is stored. Results come back in r3.
HLE(nn_boss, __ct__Q3_2nn4boss15NbdlTaskSettingFv) { ret(c, arg(c, 0)); }
HLE(nn_boss, __ct__Q3_2nn4boss5TitleFv) { ret(c, arg(c, 0)); }
HLE(nn_boss, __ct__Q3_2nn4boss6NsDataFv) { ret(c, arg(c, 0)); }
HLE(nn_boss, __ct__Q3_2nn4boss7StorageFv) { ret(c, arg(c, 0)); }
HLE(nn_boss, __ct__Q3_2nn4boss8DataNameFv) { ret(c, arg(c, 0)); }
HLE(nn_boss, __dt__Q3_2nn4boss5TitleFv) { ret(c, arg(c, 0)); }
HLE(nn_boss, __dt__Q3_2nn4boss6NsDataFv) { ret(c, arg(c, 0)); }
HLE(nn_boss, __dt__Q3_2nn4boss7StorageFv) { ret(c, arg(c, 0)); }
HLE(nn_boss, Initialize__Q3_2nn4boss15NbdlTaskSettingFPCcLT1) { ret(c, kResultFailure); }
HLE(nn_boss, Initialize__Q3_2nn4boss4TaskFPCc) { ret(c, kResultFailure); }
HLE(nn_boss, Initialize__Q3_2nn4boss6NsDataFRCQ3_2nn4boss7StoragePCc) { ret(c, kResultFailure); }
HLE(nn_boss, Initialize__Q3_2nn4boss7StorageFPCcQ3_2nn4boss11StorageKind) { ret(c, kResultFailure); }
HLE(nn_boss, Run__Q3_2nn4boss4TaskFb) { ret(c, kResultFailure); }
HLE(nn_boss, Unregister__Q3_2nn4boss4TaskFv) { ret(c, kResultFailure); }
HLE(nn_boss, StopScheduling__Q3_2nn4boss4TaskFv) { ret(c, 0); }
HLE(nn_boss, GetTurnState__Q3_2nn4boss4TaskCFPUi) { if (arg(c, 1)) st32(arg(c, 1), 0); ret(c, 17); }  // 17: the game's "ended with an error" case (021C0750)
HLE(nn_boss, GetResult__Q3_2nn4boss4TaskCFPUi) { if (arg(c, 1)) st32(arg(c, 1), 0); ret(c, kResultFailure); }
HLE(nn_boss, ErrorCode__Q3_2nn4boss10TaskResultCFv) { ret(c, 0); }
HLE(nn_boss, GetDataList__Q3_2nn4boss7StorageCFPQ3_2nn4boss8DataNameUiPUiT2) { if (arg(c, 3)) st32(arg(c, 3), 0); ret(c, kResultFailure); }
HLE(nn_boss, Exist__Q3_2nn4boss6NsDataCFv) { ret(c, 0); }
HLE(nn_boss, GetReadFlag__Q3_2nn4boss6NsDataCFv) { ret(c, 0); }
HLE(nn_boss, GetSize__Q3_2nn4boss6NsDataCFv) { c->r[4] = 0; ret(c, 0); }  // 64-bit size in r3:r4
HLE(nn_boss, Read__Q3_2nn4boss6NsDataFPLPvUi) { if (arg(c, 1)) { st32(arg(c, 1), 0); st32(arg(c, 1) + 4, 0); } ret(c, kResultFailure); }
HLE(nn_boss, SetReadFlag__Q3_2nn4boss6NsDataFb) { ret(c, kResultFailure); }
HLE(nn_boss, Finalize__Q3_2nn4boss6NsDataFv) { ret(c, 0); }
HLE(nn_boss, SetNewArrivalFlagOff__Q3_2nn4boss5TitleFv) { ret(c, 0); }
HLE(nn_boss, Set__Q3_2nn4boss17PlayReportSettingFPCcUi) { ret(c, 1); }
// Another title's shared data (system fonts and the like are found elsewhere): not available.
HLE(nn_save, SAVEGetSharedDataTitlePath) { ret(c, uint32_t(-6)); }  // FS_STATUS_NOT_FOUND
// (system application id): no system applications (e-Manual, Mii Maker...) are installed.
HLE(sysapp, _SYSGetSystemApplicationTitleId) { ret64(c, 0); }

// ---------------------------------------------------------------- gx2: occlusion queries
// NOT IMPLEMENTED on the GPU: every query reports its object as visible (a large sample count), so
// effects that fade with visibility (lens flares, glows) are always on.
HLE(gx2, GX2QueryBegin) {}
HLE(gx2, GX2QueryEnd) {}
HLE(gx2, GX2QueryGetOcclusionResult) {  // (query, u64* samples): TRUE when the result is ready
    if (arg(c, 1)) { st32(arg(c, 1), 0); st32(arg(c, 1) + 4, 0x10000); }
    ret(c, 1);
}
// The account's Mii (FFLStoreData, 0x60 bytes): none; the game falls back to its default.
HLE(nn_act, GetMii__Q2_2nn3actFP12FFLStoreData) { ret(c, kResultFailure); }
