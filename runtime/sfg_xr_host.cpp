// Star Fox Guard VR: the Windows OpenXR host. Cut down from CaptainToadRecomp's runtime/ct_xr_host.cpp.
//
// On only with SFG_VR=1 (CT_VR=1 does the same). The renderer creates its Vulkan instance and device through
// the VR runtime (XR_KHR_vulkan_enable2), so the runtime can add what it needs and both use the GPU the
// headset is attached to; then this file opens a session and runs the headset's frame loop on its own thread.
//
// The headset shows the game as two flat panels, no stereo and no head-driven camera:
//   the TV picture (R.tv.scan), a large panel straight ahead, and
//   the GamePad picture (R.drc.scan), a small panel low in front of you, tilted back like a tablet on a desk.
// Each panel has its own swapchain, sized to its own scan. Inside the renderer's TV present (render thread, the
// queue lock held) the finished scans are blitted into the swapchain images; the frame loop shows them as two
// mono XrCompositionLayerQuad layers (eyeVisibility BOTH). The panels are placed relative to where the head was
// at the last recentre (once at the start; F8; or when the runtime's own recentre moves the space).
//
// Called through weak declarations from gfx/vulkan/backend.cpp (tools/runtime_patches/graphics.py); the OpenXR
// loader is linked statically on Windows (tools/runtime_patches/core.py, CMakeLists), which defines CT_OPENXR.
// Without it, or without SFG_VR=1, the renderer creates its Vulkan objects as before and the game runs flat.
// Any OpenXR failure is logged ("[sfg vr] ...") and leaves the game running flat.
//
// Environment:
//   SFG_VR=1 (or CT_VR=1)         turn VR on
//   SFG_VR_STEREO=1              stereo 3D at VR start: the renderer's stock Full SBS mode (F1 overlay > 3D output), shown as two
//                                TV quads, the left eye's picture to the left eye, the right eye's to the right (level 1)
//   SFG_VR_STEREO_DEPTH=<f>      stereo depth (0..5) and
//   SFG_VR_STEREO_CONV=<f>       convergence (10..10000) applied once at VR start; unset: what is saved/default. F1 sliders work live.
//   SFG_VR_PARALLAX=0|1          head-coupled parallax of the stereo TV window (default 1 when SFG_VR_STEREO=1; 0: the stock fixed
//                                eye offset). Each eye's position in the TV panel's frame drives the camera shift (x and y)
//   SFG_VR_PARALLAX_GAIN=<f>     scale of that shift (default 1.0; 1.0: 0.032 m of head = depth*3.2 game units)
//   SFG_VR_PARALLAX_MINW=<px>    parallax only on draws whose viewport is at least this wide (the main view); narrower draws (the small
//                                security-camera feeds) get the fixed stereo offset. Default 480 (main view 640 passes, feeds 320 do not); 0: all draws
//   SFG_VR_TV=width,x,y,z         TV panel: width in metres, centre in metres from the recentre point (default 2.4,0,0.1,-2.5)
//   SFG_VR_PAD=width,x,y,z,tilt   GamePad panel, tilt back in degrees (default 0.45,0,-0.35,-0.55,35)
//     (x right, y up, z backwards: -z is ahead; the offsets turn with the head's direction at the recentre)
//   SFG_VR_SKY=<file.sfgscene>    level 2: a sky around the head, drawn behind the panels (SFG_VR_SKY_SCALE=<f>)
//   SFG_VR_STAGE=<file.sfgscene|cube>  a stage model in the room (SFG_VR_STAGE_SCALE=<metres per unit, default 0.1>,
//                                SFG_VR_STAGE_POS=x,y,z,yawDeg from the recentre point, default 0,-1.2,0,0); "cube": a 1 m test cube.
//                                More switches and the file format: sfg_xr_scene.cpp. Both are drawn at headset rate by sfg_xr_scene.cpp
//                                into per-eye swapchains and submitted as the first (rearmost) composition layer.
//   WWHD_DRC_MODE                 set to "off" by VR when unset, so the separate GamePad window is not shown
//
// Controllers (OpenXR action set "gameplay"; users can rebind every action in SteamVR's binding editor):
//   trigger ("select")   touches the GamePad panel where the controller's beam hits it (a dot shows the spot)
//   thumbsticks          left stick -> GamePad left stick, right stick -> GamePad right stick
//   face buttons         as the flat build maps an Xbox pad (by position): Xbox A -> GamePad B, B -> A, X -> Y, Y -> X
//   right squeeze ("tv_aim") while held, the beam on the TV panel steers a virtual stick (SFG_VR_TVAIM*)
//   left squeeze         while the left beam is on a panel (TV or GamePad): grab it. The GamePad follows the left controller
//                        rigidly; the TV (both eye quads) only follows its position and keeps its orientation. Until released; the left stick then resizes it (up bigger, down smaller; ~1.5x per second at full
//                        deflection, 0.1..8 m wide) and is NOT sent to the game. On release the layout is saved
//   SFG_VR_LAYOUT_RESET=1       ignore and overwrite ./vr_layout.txt (the saved TV and GamePad pose and width). Precedence at
//                               start: SFG_VR_TV / SFG_VR_PAD > vr_layout.txt > the defaults below
//   right stick click    recentres the panels (like F8)
//   SFG_VR_TVAIM=0              turn the TV-panel aim off (default on)
//   SFG_VR_TVAIM_GAIN=2.0       stick = gain * offset from the TV's centre (offset -1..1 per axis)
//   SFG_VR_TVAIM_DEADZONE=0.15  added to the magnitude when the offset is above 0.02 (passes the game's dead zone)
//   SFG_VR_TVAIM_STICK=left     "left" or "right": the GamePad stick the aim drives
//   SFG_VR_TVAIM_INVERT_Y=0     un-flip the vertical aim (default flipped: owner 2026-12-07, pointing up = camera up)
#include "runtime.h"

#ifdef CT_OPENXR
#include "gfx/vulkan/backend.h"
#include "gfx/vulkan/deferred_dispatch.h"
#include "gfx/vulkan/stereo.h"  // stereo::frame, stereoRight (the stock stereo 3D mode)
#include "input.h"
#include "sfg_xr_scene.h"  // static 3D surroundings (sky + stage) as a projection layer behind the panels (level 2)
#define XR_USE_GRAPHICS_API_VULKAN
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace gfxvk { std::mutex& graphics_queue_mutex(); }  // the renderer's queue lock (pod_commands.cpp)
namespace interp { bool repeat_input(); uint64_t logic_steps(); }  // interp.cpp: the game thread's pad read state
#ifdef _WIN32
extern "C" __declspec(dllimport) short __stdcall GetAsyncKeyState(int);  // user32: the recentre key
#endif

namespace {

// ---- Where the panels hang. Metres from the recentre point (the head at the recentre, turned to face where it
// looked then): x right, y up, z backwards, so -z is ahead. Override with SFG_VR_TV / SFG_VR_PAD.
struct PanelPlace {
    double width;     // metres; the height follows the picture's shape
    double x, y, z;   // the panel's centre
    double tiltBack;  // degrees: the top leans away from you (0: upright, facing you)
    // a grabbed or saved layout: the orientation is this quaternion (relative to the recentre's turn), not tiltBack
    bool useQ = false;
    double qx = 0, qy = 0, qz = 0, qw = 1;
};
constexpr PanelPlace kTvDefault{2.4, 0.0, 0.1, -2.5, 0.0};
constexpr PanelPlace kPadDefault{0.45, 0.0, -0.35, -0.55, 35.0};

constexpr int kPanels = 3;  // 0: the TV, 1: the GamePad, 2: the TV's right-eye picture (stereo 3D only; same place as 0)
constexpr int kRightEye = 2;
const char* const kPanelName[kPanels] = {"TV", "GamePad", "TV right eye"};
constexpr uint32_t kMaxSwapchainSide = 4096;
constexpr int kMaxPanelFailures = 30;  // in a row: the panel is switched off

struct Panel {
    PanelPlace place{};
    XrSwapchain swapchain = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageVulkan2KHR> images;
    uint32_t width = 0, height = 0;          // the swapchain's size
    uint32_t pictureWidth = 0, pictureHeight = 0;  // the scan's size the swapchain was made for
    VkFormat format = VK_FORMAT_UNDEFINED;
    bool acquired = false;                   // render thread: an image waits for its release
    uint32_t index = 0;                      // the acquired image
    bool hasPicture = false;                 // queue lock: a released picture can be shown
    bool firstLogged = false;
    int failures = 0;                        // in a row
    bool off = false;                        // switched off after repeated failures
};

struct Host {
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace base = XR_NULL_HANDLE;   // LOCAL (or STAGE): the panels' reference space
    XrSpace view = XR_NULL_HANDLE;   // the head, located in `base` for the recentre
    const char* baseName = "LOCAL";
    PFN_xrGetVulkanGraphicsRequirements2KHR requirements = nullptr;
    PFN_xrCreateVulkanInstanceKHR createInstance = nullptr;
    PFN_xrGetVulkanGraphicsDevice2KHR graphicsDevice = nullptr;
    PFN_xrCreateVulkanDeviceKHR createDevice = nullptr;
    VkInstance vkInstance = VK_NULL_HANDLE;   // created through the runtime
    VkPhysicalDevice vkPhysical = VK_NULL_HANDLE;
    bool vkDevice = false;                    // the device was created through the runtime
    std::thread thread;
    std::atomic<bool> stop{false};
    std::atomic<bool> running{false};         // the session is between begin and end
    std::atomic<bool> recentre{true};         // take the next tracked head pose as the reference
    std::vector<int64_t> formats;             // the runtime's swapchain formats (listed once)
    bool formatsListed = false;
    Panel panel[kPanels];
    std::atomic<bool> firstPictureLogged{false};
    bool stereoOn = false;                    // queue lock: the renderer shows a stereo mode and panel 2 follows the TV
    bool stereoSwap = false;                  // queue lock: stereo::frame.swap (the left eye shows stereoRight)
    ~Host() {
        // process exit: end the frame loop; the runtime cleans up after the process
        stop = true;
        if (thread.joinable()) thread.join();
    }
};
Host g;
bool g_tried = false;

// ---- Controllers: what the headset's controllers do (the actions, the snapshot the game thread reads)
constexpr const char* kFrameProfileExtension = "XR_VALVE_frame_controller_interaction";
constexpr const char* kFrameProfiles[] = {"/interaction_profiles/valve/frame_controller_valve",
                                          "/interaction_profiles/valve/frame_controller"};  // the second: only if the first fails
constexpr const char* kTouchProfile = "/interaction_profiles/oculus/touch_controller";
constexpr const char* kIndexProfile = "/interaction_profiles/valve/index_controller";

// One OpenXR action per GamePad button (VPAD bits from input.h).
enum Btn { kBtnA, kBtnB, kBtnX, kBtnY, kBtnL, kBtnR, kBtnZL, kBtnZR, kBtnPlus, kBtnMinus, kBtnL3, kBtnCount };
struct BtnInfo { const char* id; const char* name; uint32_t bit; };
const BtnInfo kBtnInfo[kBtnCount] = {
    {"gamepad_a", "GamePad A", input::kA},          {"gamepad_b", "GamePad B", input::kB},
    {"gamepad_x", "GamePad X", input::kX},          {"gamepad_y", "GamePad Y", input::kY},
    {"gamepad_l", "GamePad L", input::kL},          {"gamepad_r", "GamePad R", input::kR},
    {"gamepad_zl", "GamePad ZL", input::kZL},       {"gamepad_zr", "GamePad ZR", input::kZR},
    {"gamepad_plus", "GamePad Plus (pause)", input::kPlus}, {"gamepad_minus", "GamePad Minus", input::kMinus},
    {"gamepad_l3", "GamePad left stick click", input::kStickL}};
constexpr Btn kShootButton = kBtnB;  // what the Xbox A position gives (and so the left hand's d-pad): haptic on press

struct Controls {
    bool haveFrameProfile = false, haveDpadBinding = false;
    std::atomic<bool> ready{false};     // actions attached
    std::atomic<bool> focused{false};   // session state FOCUSED: only then are actions synced
    XrActionSet set = XR_NULL_HANDLE;
    XrAction btn[kBtnCount]{};
    XrAction select = XR_NULL_HANDLE, tvAim = XR_NULL_HANDLE, stickL = XR_NULL_HANDLE, stickR = XR_NULL_HANDLE;
    XrAction recentre = XR_NULL_HANDLE, aimPose = XR_NULL_HANDLE, haptic = XR_NULL_HANDLE;
    XrPath hand[2]{};                   // /user/hand/left, /user/hand/right
    XrSpace aimSpace[2]{};
};
Controls ctl;

// TV-panel aim settings (environment, read once)
struct TvAimConfig {
    bool on = true;
    float gain = 2.0f, dead = 0.15f;
    bool right = false, invertY = false;
};
TvAimConfig g_tvaim;

// A beam's spot on a panel, for the dot drawn there
struct Dot { bool on = false; float u = 0, v = 0; bool pressed = false; };

// The frame loop's view of the controllers, handed to the game thread (sfg_xr_pad) and the render thread (dots)
// under its own mutex, never the queue lock.
struct Snapshot {
    uint32_t held = 0;                  // GamePad buttons held now
    uint32_t pending = 0;               // pressed since the game thread last took them (a tap between two reads)
    float lsx = 0, lsy = 0, rsx = 0, rsy = 0;
    bool touch = false;                 // a hand's trigger is down on the GamePad panel
    float tx = 0, ty = 0;               // ... where, 0..1 from the picture's top left
    bool tvaim = false;                 // a hand holds tv_aim with its beam on the TV panel
    float tvx = 0, tvy = 0;             // ... offset from the TV's centre, -1..1 (x right, y up)
    Dot dot[2][2];                      // [panel: 0 TV, 1 GamePad][hand: 0 left, 1 right]
};
std::mutex g_snap_mu;
Snapshot g_snap;

bool wanted() {
    static const bool on = [] {
        const char* e = std::getenv("SFG_VR");
        if (!(e && e[0] == '1')) e = std::getenv("CT_VR");
        return e && e[0] == '1';
    }();
    return on;
}

// up to `count` numbers, comma-separated, from an environment variable
void env_numbers(const char* name, double* out, int count) {
    const char* e = std::getenv(name);
    for (int i = 0; e && *e && i < count; ++i) {
        char* end = nullptr;
        const double v = std::strtod(e, &end);
        if (end == e) break;
        out[i] = v;
        e = *end == ',' ? end + 1 : end;
    }
}
PanelPlace place_from_env(const char* name, PanelPlace p) {
    double v[5] = {p.width, p.x, p.y, p.z, p.tiltBack};
    env_numbers(name, v, 5);
    if (!(v[0] >= 0.05 && v[0] <= 50.0)) v[0] = p.width;
    if (!(std::fabs(v[4]) <= 90.0)) v[4] = p.tiltBack;
    return {v[0], v[1], v[2], v[3], v[4]};
}

// ---- The saved layout: ./vr_layout.txt, one line per panel: "tv|pad width x y z qx qy qz qw" (metres from the
// recentre point as for SFG_VR_TV; the quaternion is relative to the recentre's turn). Written when a grab ends.
constexpr const char* kLayoutFile = "vr_layout.txt";
constexpr double kMinPanelWidth = 0.1, kMaxPanelWidth = 8.0;
void place_quat(const PanelPlace& p, double q[4]) {
    if (p.useQ) { q[0] = p.qx; q[1] = p.qy; q[2] = p.qz; q[3] = p.qw; return; }
    const double tilt = -p.tiltBack * 3.14159265358979323846 / 180.0;
    q[0] = std::sin(0.5 * tilt); q[1] = 0; q[2] = 0; q[3] = std::cos(0.5 * tilt);
}
// Horizon lock: removes the roll from an orientation (x y z w, normalised in place). The panel's normal (its +z) is kept; the new
// x axis is cross(up, normal) so the top edge stays level. False (q untouched) when the normal is near vertical.
bool level_quat(double q[4]) {
    const double x = q[0], y = q[1], z = q[2], w = q[3];
    const double nx = 2 * (x * z + w * y), ny = 2 * (y * z - w * x), nz = 1 - 2 * (x * x + y * y);
    if (!(std::fabs(ny) < 0.98)) return false;
    const double h = std::sqrt(nx * nx + nz * nz);
    const double ax = nz / h, az = -nx / h;                    // x axis = normalize(cross(up, n)), ay = 0
    const double bx = ny * az, by = nz * ax - nx * az, bz = -ny * ax;  // y axis = cross(n, x)
    const double m00 = ax, m10 = 0, m20 = az, m01 = bx, m11 = by, m21 = bz, m02 = nx, m12 = ny, m22 = nz;
    double r[4];
    const double tr = m00 + m11 + m22;
    if (tr > 0) { const double t = std::sqrt(tr + 1) * 2; r[3] = 0.25 * t; r[0] = (m21 - m12) / t; r[1] = (m02 - m20) / t; r[2] = (m10 - m01) / t; }
    else if (m00 > m11 && m00 > m22) { const double t = std::sqrt(1 + m00 - m11 - m22) * 2; r[3] = (m21 - m12) / t; r[0] = 0.25 * t; r[1] = (m01 + m10) / t; r[2] = (m02 + m20) / t; }
    else if (m11 > m22) { const double t = std::sqrt(1 + m11 - m00 - m22) * 2; r[3] = (m02 - m20) / t; r[0] = (m01 + m10) / t; r[1] = 0.25 * t; r[2] = (m12 + m21) / t; }
    else { const double t = std::sqrt(1 + m22 - m00 - m11) * 2; r[3] = (m10 - m01) / t; r[0] = (m02 + m20) / t; r[1] = (m12 + m21) / t; r[2] = 0.25 * t; }
    const double n = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2] + r[3] * r[3]);
    for (int i = 0; i < 4; ++i) q[i] = r[i] / n;
    return true;
}
void save_layout(const char* why) {
    std::FILE* f = std::fopen(kLayoutFile, "w");
    if (!f) { LOG("[sfg vr] layout: could not write %s (%s)", kLayoutFile, why); return; }
    std::fprintf(f, "# Star Fox Guard VR panel layout: name width x y z qx qy qz qw (metres from the recentre point)\n");
    for (int i = 0; i < 2; ++i) {
        const PanelPlace& p = g.panel[i].place;
        double q[4];
        place_quat(p, q);
        std::fprintf(f, "%s %.5f %.5f %.5f %.5f %.6f %.6f %.6f %.6f\n", i ? "pad" : "tv", p.width, p.x, p.y, p.z, q[0], q[1], q[2], q[3]);
    }
    std::fclose(f);
    LOG("[sfg vr] layout saved (%s) to %s: TV width %.2f at (%.2f, %.2f, %.2f); GamePad width %.2f at (%.2f, %.2f, %.2f)", why, kLayoutFile,
        g.panel[0].place.width, g.panel[0].place.x, g.panel[0].place.y, g.panel[0].place.z,
        g.panel[1].place.width, g.panel[1].place.x, g.panel[1].place.y, g.panel[1].place.z);
}
// fills out[i] and have[i] for the panels the file has; false when there is no file
bool load_layout(PanelPlace out[2], bool have[2]) {
    std::FILE* f = std::fopen(kLayoutFile, "r");
    if (!f) return false;
    char line[256];
    while (std::fgets(line, sizeof line, f)) {
        char name[8];
        double v[8];
        if (std::sscanf(line, "%7s %lf %lf %lf %lf %lf %lf %lf %lf", name, v, v + 1, v + 2, v + 3, v + 4, v + 5, v + 6, v + 7) != 9) continue;
        const int i = !std::strcmp(name, "tv") ? 0 : !std::strcmp(name, "pad") ? 1 : -1;
        const double n = std::sqrt(v[4] * v[4] + v[5] * v[5] + v[6] * v[6] + v[7] * v[7]);
        bool finite = n > 1e-6;
        for (double x : v) finite = finite && std::isfinite(x);
        if (i < 0 || !finite || !(v[0] >= kMinPanelWidth && v[0] <= kMaxPanelWidth)) continue;
        PanelPlace p{v[0], v[1], v[2], v[3], 0.0};
        p.useQ = true;
        p.qx = v[4] / n; p.qy = v[5] / n; p.qz = v[6] / n; p.qw = v[7] / n;
        if (i == 0) {  // the TV is horizon locked: an older saved roll comes back level
            double q[4] = {p.qx, p.qy, p.qz, p.qw};
            if (level_quat(q)) { p.qx = q[0]; p.qy = q[1]; p.qz = q[2]; p.qw = q[3]; }
        }
        out[i] = p;
        have[i] = true;
    }
    std::fclose(f);
    return true;
}

const char* result_text(XrResult r) {
    static thread_local char text[XR_MAX_RESULT_STRING_SIZE];
    if (g.instance && XR_SUCCEEDED(xrResultToString(g.instance, r, text))) return text;
    std::snprintf(text, sizeof text, "XrResult %d", int(r));
    return text;
}
// Every failure is logged with the call's name; a runtime failing every frame must not flood the log.
bool ok(XrResult r, const char* what) {
    if (XR_SUCCEEDED(r)) return true;
    static std::atomic<int> logged{0};
    const int n = logged.fetch_add(1);
    if (n < 40) LOG("[sfg vr] %s failed: %s", what, result_text(r));
    else if (n == 40) LOG("[sfg vr] (further OpenXR failures are not logged)");
    return false;
}
template <class F> bool proc(const char* name, F& out) {
    return ok(xrGetInstanceProcAddr(g.instance, name, reinterpret_cast<PFN_xrVoidFunction*>(&out)), name) && out;
}

bool key_down(int key) {
#ifdef _WIN32
    return (GetAsyncKeyState(key) & 0x8000) != 0;
#else
    (void)key;
    return false;
#endif
}
bool recentre_key() {  // F8
    static bool was = false;
    const bool down = key_down(0x77 /* VK_F8 */);
    const bool pressed = down && !was;
    was = down;
    return pressed;
}

const char* state_name(XrSessionState s) {
    switch (s) {
        case XR_SESSION_STATE_IDLE: return "IDLE";
        case XR_SESSION_STATE_READY: return "READY";
        case XR_SESSION_STATE_SYNCHRONIZED: return "SYNCHRONIZED";
        case XR_SESSION_STATE_VISIBLE: return "VISIBLE";
        case XR_SESSION_STATE_FOCUSED: return "FOCUSED";
        case XR_SESSION_STATE_STOPPING: return "STOPPING";
        case XR_SESSION_STATE_LOSS_PENDING: return "LOSS_PENDING";
        case XR_SESSION_STATE_EXITING: return "EXITING";
        default: return "UNKNOWN";
    }
}
const char* format_name(int64_t f) {
    switch (f) {
        case VK_FORMAT_R8G8B8A8_SRGB: return "R8G8B8A8_SRGB";
        case VK_FORMAT_B8G8R8A8_SRGB: return "B8G8R8A8_SRGB";
        case VK_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
        case VK_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
        default: return "other";
    }
}

// The OpenXR instance and the headset (once, at the renderer's first Vulkan call). False: run flat.
bool start_instance() {
    if (g_tried) return g.instance != XR_NULL_HANDLE;
    g_tried = true;
    {   // precedence: SFG_VR_TV / SFG_VR_PAD > ./vr_layout.txt > the defaults; SFG_VR_LAYOUT_RESET=1 ignores and overwrites the file
        PanelPlace saved[2] = {kTvDefault, kPadDefault};
        bool have[2] = {false, false};
        const char* rs = std::getenv("SFG_VR_LAYOUT_RESET");
        const bool reset = rs && rs[0] == '1';
        const bool fileFound = !reset && load_layout(saved, have);
        auto envSet = [](const char* n) { const char* e = std::getenv(n); return e && *e; };
        const char* const envName[2] = {"SFG_VR_TV", "SFG_VR_PAD"};
        const PanelPlace defaults[2] = {kTvDefault, kPadDefault};
        for (int i = 0; i < 2; ++i) {
            const bool fromEnv = envSet(envName[i]);
            g.panel[i].place = fromEnv ? place_from_env(envName[i], defaults[i]) : saved[i];
            LOG("[sfg vr] layout: %s panel from %s", kPanelName[i], fromEnv ? envName[i] : have[i] ? kLayoutFile : reset ? "the defaults (SFG_VR_LAYOUT_RESET=1)" : "the defaults");
        }
        if (reset) save_layout("reset");
        else if (fileFound) LOG("[sfg vr] layout: read %s", kLayoutFile);
    }
    g.panel[kRightEye].place = g.panel[0].place;
    uint32_t count = 0;
    if (!ok(xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr),
            "listing the VR runtime's extensions (is a VR runtime installed and active?)")) {
        LOG("[sfg vr] no usable OpenXR runtime; running flat");
        return false;
    }
    std::vector<XrExtensionProperties> extensions(count, {XR_TYPE_EXTENSION_PROPERTIES});
    xrEnumerateInstanceExtensionProperties(nullptr, count, &count, extensions.data());
    bool vulkan2 = false, frameProfile = false, dpadBinding = false, handTracking = false;
    for (const auto& e : extensions) {
        vulkan2 |= !std::strcmp(e.extensionName, XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME);
        frameProfile |= !std::strcmp(e.extensionName, kFrameProfileExtension);
        dpadBinding |= !std::strcmp(e.extensionName, XR_EXT_DPAD_BINDING_EXTENSION_NAME);
        handTracking |= !std::strcmp(e.extensionName, "XR_EXT_hand_tracking");
    }
    LOG("[sfg vr] runtime offers %u extensions; Steam Frame controller profile (%s): %s; XR_EXT_dpad_binding: %s; "
        "hand tracking (XR_EXT_hand_tracking): %s",
        count, kFrameProfileExtension, frameProfile ? "yes" : "no", dpadBinding ? "yes" : "no",
        handTracking ? "yes" : "no");
    ctl.haveFrameProfile = frameProfile;
    ctl.haveDpadBinding = dpadBinding;
    if (!vulkan2) {
        LOG("[sfg vr] the active VR runtime has no %s; running flat", XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME);
        return false;
    }
    // the Steam Frame's controller profile and the d-pad extension are enabled when the runtime has them (the
    // d-pad extension is enabled for completeness only: the left thumbstick stays an aim stick, see setup_input)
    std::vector<const char*> enabled = {XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME};
    if (frameProfile) enabled.push_back(kFrameProfileExtension);
    if (dpadBinding) enabled.push_back(XR_EXT_DPAD_BINDING_EXTENSION_NAME);
    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    std::strncpy(ci.applicationInfo.applicationName, "Star Fox Guard Recomp", XR_MAX_APPLICATION_NAME_SIZE - 1);
    ci.applicationInfo.applicationVersion = 1;
    std::strncpy(ci.applicationInfo.engineName, "StarFoxGuardRecompVR", XR_MAX_ENGINE_NAME_SIZE - 1);
    ci.applicationInfo.engineVersion = 1;
    ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;  // every current PC runtime accepts 1.0
    ci.enabledExtensionCount = uint32_t(enabled.size());
    ci.enabledExtensionNames = enabled.data();
    if (!ok(xrCreateInstance(&ci, &g.instance), "xrCreateInstance")) {
        g.instance = XR_NULL_HANDLE;
        LOG("[sfg vr] could not open the OpenXR runtime; running flat");
        return false;
    }
    XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
    if (XR_SUCCEEDED(xrGetInstanceProperties(g.instance, &ip)))
        LOG("[sfg vr] OpenXR runtime: %s %u.%u.%u", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion),
            XR_VERSION_MINOR(ip.runtimeVersion), XR_VERSION_PATCH(ip.runtimeVersion));
    XrSystemGetInfo si{XR_TYPE_SYSTEM_GET_INFO};
    si.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    if (!ok(xrGetSystem(g.instance, &si, &g.system), "xrGetSystem (is the headset connected and awake?)")) {
        xrDestroyInstance(g.instance);
        g.instance = XR_NULL_HANDLE;
        LOG("[sfg vr] no headset found; running flat");
        return false;
    }
    XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
    if (XR_SUCCEEDED(xrGetSystemProperties(g.instance, g.system, &sp)))
        LOG("[sfg vr] system: %s (vendor %u), largest image %ux%u, position tracking %s", sp.systemName, sp.vendorId,
            sp.graphicsProperties.maxSwapchainImageWidth, sp.graphicsProperties.maxSwapchainImageHeight,
            sp.trackingProperties.positionTracking ? "yes" : "no");
    if (!proc("xrGetVulkanGraphicsRequirements2KHR", g.requirements) ||
        !proc("xrCreateVulkanInstanceKHR", g.createInstance) ||
        !proc("xrGetVulkanGraphicsDevice2KHR", g.graphicsDevice) ||
        !proc("xrCreateVulkanDeviceKHR", g.createDevice)) {
        xrDestroyInstance(g.instance);
        g.instance = XR_NULL_HANDLE;
        LOG("[sfg vr] the runtime lacks the Vulkan binding calls; running flat");
        return false;
    }
    // must precede the Vulkan calls and the session
    XrGraphicsRequirementsVulkan2KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
    if (ok(g.requirements(g.instance, g.system, &req), "xrGetVulkanGraphicsRequirements2KHR"))
        LOG("[sfg vr] the runtime accepts Vulkan %u.%u to %u.%u", XR_VERSION_MAJOR(req.minApiVersionSupported),
            XR_VERSION_MINOR(req.minApiVersionSupported), XR_VERSION_MAJOR(req.maxApiVersionSupported),
            XR_VERSION_MINOR(req.maxApiVersionSupported));
    return true;
}

// Quaternions as (x, y, z, w)
XrQuaternionf quat_mul(const XrQuaternionf& a, const XrQuaternionf& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

// The recentre point: where the head was, and the direction it faced on the floor plane (sin/cos of the turn about up).
struct Reference {
    bool valid = false;
    double sinYaw = 0, cosYaw = 1;
    double pos[3]{};
};
Reference g_ref;  // frame loop only

void set_reference(const XrPosef& head) {
    const double x = head.orientation.x, y = head.orientation.y, z = head.orientation.z, w = head.orientation.w;
    // the head's forward (-z of its own axes) in the base space
    const double fx = -(2 * (x * z + y * w)), fz = -(1 - 2 * (x * x + y * y));
    const double h = std::sqrt(fx * fx + fz * fz);
    g_ref.sinYaw = h > 1e-3 ? -fx / h : 0.0;
    g_ref.cosYaw = h > 1e-3 ? -fz / h : 1.0;
    g_ref.pos[0] = head.position.x;
    g_ref.pos[1] = head.position.y;
    g_ref.pos[2] = head.position.z;
    g_ref.valid = true;
}

// A panel's pose in the base space: its offset turned by the recentre's direction, facing the recentre point's
// way back (so the panel faces the user), then tilted back about its own horizontal axis.
XrPosef panel_pose(const PanelPlace& p) {
    XrPosef pose{};
    const double s = g_ref.sinYaw, c = g_ref.cosYaw;
    pose.position.x = float(g_ref.pos[0] + p.x * c + p.z * s);
    pose.position.y = float(g_ref.pos[1] + p.y);
    pose.position.z = float(g_ref.pos[2] - p.x * s + p.z * c);
    const double yaw = std::atan2(s, c);
    const XrQuaternionf turn{0, float(std::sin(0.5 * yaw)), 0, float(std::cos(0.5 * yaw))};
    double q[4];  // the lean: tiltBack about x (negative lifts the front's normal up), or a grabbed/saved orientation
    place_quat(p, q);
    const XrQuaternionf lean{float(q[0]), float(q[1]), float(q[2]), float(q[3])};
    pose.orientation = quat_mul(turn, lean);
    return pose;
}

// The inverse of panel_pose: the place (offset and orientation relative to the recentre) of a pose in the base space.
void set_place_from_world(PanelPlace& p, const XrPosef& w) {
    const double s = g_ref.sinYaw, c = g_ref.cosYaw;
    const double dx = w.position.x - g_ref.pos[0], dz = w.position.z - g_ref.pos[2];
    p.x = dx * c - dz * s;
    p.y = w.position.y - g_ref.pos[1];
    p.z = dx * s + dz * c;
    const double yaw = std::atan2(s, c);
    const XrQuaternionf turnBack{0, float(-std::sin(0.5 * yaw)), 0, float(std::cos(0.5 * yaw))};
    const XrQuaternionf q = quat_mul(turnBack, w.orientation);
    const double n = std::sqrt(double(q.x) * q.x + double(q.y) * q.y + double(q.z) * q.z + double(q.w) * q.w);
    if (n < 1e-6) return;
    p.useQ = true;
    p.qx = q.x / n; p.qy = q.y / n; p.qz = q.z / n; p.qw = q.w / n;
}

// ---- Controllers: actions, bindings, and the per-frame reading (frame loop thread)

struct V3 { double x, y, z; };
V3 rotate(const XrQuaternionf& q, V3 v) {  // q * v * q^-1
    const V3 t{2 * (q.y * v.z - q.z * v.y), 2 * (q.z * v.x - q.x * v.z), 2 * (q.x * v.y - q.y * v.x)};
    return {v.x + q.w * t.x + (q.y * t.z - q.z * t.y), v.y + q.w * t.y + (q.z * t.x - q.x * t.z),
            v.z + q.w * t.z + (q.x * t.y - q.y * t.x)};
}
XrQuaternionf conjugate(const XrQuaternionf& q) { return {-q.x, -q.y, -q.z, q.w}; }
XrPosef pose_mul(const XrPosef& a, const XrPosef& b) {  // a then b: b expressed in a's frame, placed in a's parent
    const V3 t = rotate(a.orientation, {b.position.x, b.position.y, b.position.z});
    XrPosef r{};
    r.position = {float(a.position.x + t.x), float(a.position.y + t.y), float(a.position.z + t.z)};
    r.orientation = quat_mul(a.orientation, b.orientation);
    return r;
}
XrPosef pose_inverse(const XrPosef& a) {
    const XrQuaternionf q = conjugate(a.orientation);
    const V3 t = rotate(q, {-double(a.position.x), -double(a.position.y), -double(a.position.z)});
    XrPosef r{};
    r.position = {float(t.x), float(t.y), float(t.z)};
    r.orientation = q;
    return r;
}

// ---- Head-coupled parallax for the TV's stereo 3D window (SFG_VR_PARALLAX, default 1 when SFG_VR_STEREO=1; _GAIN default 1.0).
// Each frame: each eye's position (xrLocateViews) in the TV panel's frame (metres, x right, y up, from the panel centre) times
// k = depth * 3.2 / 0.032 * gain (game units; the stock fixed offset +-0.032 m <-> +-depth*3.2) becomes the eye's camera
// offset (x, y) in stereo_projection.h (project_eye / apply_eye_rows). Head Z is ignored. Frame loop thread.
void update_parallax(XrTime time) {
    static const bool wanted = [] {
        const char* s = std::getenv("SFG_VR_STEREO");
        if (!(s && s[0] == '1')) return false;
        const char* e = std::getenv("SFG_VR_PARALLAX");
        return !(e && e[0] == '0');
    }();
    if (!wanted) return;
    static const double gain = [] { const char* e = std::getenv("SFG_VR_PARALLAX_GAIN"); return e && *e ? std::atof(e) : 1.0; }();
    static auto lastLog = std::chrono::steady_clock::now();
    if (stereo::requestedMode.load() == stereo::Off || !g_ref.valid) { stereo::parallaxOn.store(false); return; }
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = time;
    li.space = g.base;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrView views[2]{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t n = 0;
    if (!XR_SUCCEEDED(xrLocateViews(g.session, &li, &vs, 2, &n, views)) || n != 2 ||
        !(vs.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT))
        return;  // no head pose this frame: keep what was set (off until the first valid pose)
    const XrPosef tv = panel_pose(g.panel[0].place);
    const XrQuaternionf inv = conjugate(tv.orientation);
    const double k = double(stereo::requestedDepth.load()) * stereo::eyeDistanceAtUnitDepth / 0.032 * gain;
    const bool swap = stereo::requestedSwap.load();
    V3 local[2];
    for (int u = 0; u < 2; ++u) {  // user eye u (0 left) in the TV panel's frame
        const XrVector3f& p = views[u].pose.position;
        local[u] = rotate(inv, {double(p.x) - tv.position.x, double(p.y) - tv.position.y, double(p.z) - tv.position.z});
    }
    for (int r = 0; r < 2; ++r) {  // render eye r (0 = the stock left eye, offset < 0) is shown to user eye r (or the other one when swapped)
        const V3& l = local[swap ? 1 - r : r];
        stereo::parallaxX[r].store(float(l.x * k));
        stereo::parallaxY[r].store(float(l.y * k));
    }
    stereo::parallaxOn.store(true);
    const auto now = std::chrono::steady_clock::now();
    if (now - lastLog >= std::chrono::seconds(2)) {
        lastLog = now;
        LOG("[sfg parallax] on, k %.1f (depth %.2f gain %.2f) swap %d | render eye 0: ex %.2f ey %.2f | render eye 1: ex %.2f ey %.2f units "
            "(left eye in TV frame %.3f %.3f %.3f m, right %.3f %.3f %.3f m)",
            k, stereo::requestedDepth.load(), gain, swap ? 1 : 0, stereo::parallaxX[0].load(), stereo::parallaxY[0].load(),
            stereo::parallaxX[1].load(), stereo::parallaxY[1].load(), local[0].x, local[0].y, local[0].z, local[1].x, local[1].y, local[1].z);
    }
}

// Where a ray from `aim` (forward = -z of the pose) meets a quad of the given size at `panel` (facing +z). The
// panel's front only. lx, ly: metres from the centre, x right, y up.
struct Hit { bool hit = false; double lx = 0, ly = 0, t = 0; };
Hit intersect(const XrPosef& aim, const XrPosef& panel, double width, double height) {
    Hit r;
    const V3 o{aim.position.x, aim.position.y, aim.position.z};
    const V3 d = rotate(aim.orientation, {0, 0, -1});
    const V3 n = rotate(panel.orientation, {0, 0, 1});
    const V3 c{panel.position.x, panel.position.y, panel.position.z};
    const double den = d.x * n.x + d.y * n.y + d.z * n.z;
    if (den > -1e-4) return r;  // parallel, or facing away from the panel's front
    const double t = ((c.x - o.x) * n.x + (c.y - o.y) * n.y + (c.z - o.z) * n.z) / den;
    if (t <= 0 || t > 50) return r;
    const V3 rel{o.x + t * d.x - c.x, o.y + t * d.y - c.y, o.z + t * d.z - c.z};
    const V3 local = rotate(conjugate(panel.orientation), rel);
    if (std::fabs(local.x) > width * 0.5 || std::fabs(local.y) > height * 0.5) return r;
    r.hit = true;
    r.lx = local.x;
    r.ly = local.y;
    r.t = t;
    return r;
}

void read_tvaim_config() {
    const char* e = std::getenv("SFG_VR_TVAIM");
    g_tvaim.on = !(e && e[0] == '0');
    double v[1];
    v[0] = g_tvaim.gain;
    env_numbers("SFG_VR_TVAIM_GAIN", v, 1);
    if (v[0] >= 0.1 && v[0] <= 20) g_tvaim.gain = float(v[0]);
    v[0] = g_tvaim.dead;
    env_numbers("SFG_VR_TVAIM_DEADZONE", v, 1);
    if (v[0] >= 0 && v[0] <= 1) g_tvaim.dead = float(v[0]);
    e = std::getenv("SFG_VR_TVAIM_STICK");
    g_tvaim.right = e && (e[0] == 'r' || e[0] == 'R');
    e = std::getenv("SFG_VR_TVAIM_INVERT_Y");
    g_tvaim.invertY = !(e && e[0] == '0');  // default on: the game's vertical stick is the reverse of pointing
}

bool string_path(const std::string& s, XrPath* out) {
    return XR_SUCCEEDED(xrStringToPath(g.instance, s.c_str(), out));
}

// The runtime's answer to a suggestion, without the generic logger's counting
XrResult suggest(XrPath profile, const std::vector<XrActionSuggestedBinding>& list) {
    XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    sb.interactionProfile = profile;
    sb.countSuggestedBindings = uint32_t(list.size());
    sb.suggestedBindings = list.data();
    return xrSuggestInteractionProfileBindings(g.instance, &sb);
}

struct Bind { XrAction action; std::string path; };
enum ProfileKind { kFrame, kTouch, kIndex };

// What each profile binds. Left hand: sticks, trigger (select), squeeze (tv_aim), shoot. Right hand: the face
// buttons by the flat build's Xbox table (Xbox A -> GamePad B, Xbox B -> A, Xbox X -> Y, Xbox Y -> X).
std::vector<Bind> make_bindings(ProfileKind kind) {
    std::vector<Bind> v;
    const std::string L = "/user/hand/left", R = "/user/hand/right";
    auto add = [&](XrAction a, const std::string& path) { v.push_back({a, path}); };
    // the pose first: every profile has it, so a refused suggestion for it means the profile is not usable
    add(ctl.aimPose, L + "/input/aim/pose");
    add(ctl.aimPose, R + "/input/aim/pose");
    add(ctl.haptic, L + "/output/haptic");
    add(ctl.haptic, R + "/output/haptic");
    add(ctl.select, L + "/input/trigger/value");
    add(ctl.select, R + "/input/trigger/value");
    add(ctl.tvAim, L + "/input/squeeze/value");
    add(ctl.tvAim, R + "/input/squeeze/value");
    add(ctl.stickL, L + "/input/thumbstick");
    add(ctl.stickR, R + "/input/thumbstick");
    add(ctl.btn[kBtnL3], L + "/input/thumbstick/click");
    add(ctl.recentre, R + "/input/thumbstick/click");
    const XrAction shoot = ctl.btn[kShootButton];
    switch (kind) {
        case kFrame:
            add(ctl.btn[kBtnB], R + "/input/a/click");  // Xbox A position -> GamePad B
            add(ctl.btn[kBtnA], R + "/input/b/click");  // Xbox B -> GamePad A
            add(ctl.btn[kBtnY], R + "/input/x/click");  // Xbox X -> GamePad Y
            add(ctl.btn[kBtnX], R + "/input/y/click");  // Xbox Y -> GamePad X
            add(ctl.btn[kBtnPlus], R + "/input/menu/click");
            add(ctl.btn[kBtnMinus], L + "/input/view/click");
            // bumpers (Xbox LB -> GamePad L, RB -> GamePad R); click first, value too in case click is refused
            add(ctl.btn[kBtnL], L + "/input/bumper/click");
            add(ctl.btn[kBtnL], L + "/input/bumper/value");
            add(ctl.btn[kBtnR], R + "/input/bumper/click");
            add(ctl.btn[kBtnR], R + "/input/bumper/value");
            for (const char* d : {"dpad_up", "dpad_down", "dpad_left", "dpad_right"}) add(shoot, L + "/input/" + d + "/click");
            add(shoot, L + "/input/x/click");  // in case the left hand has face buttons instead
            break;
        case kTouch:
            add(ctl.btn[kBtnB], R + "/input/a/click");
            add(ctl.btn[kBtnA], R + "/input/b/click");
            add(shoot, L + "/input/x/click");
            add(ctl.btn[kBtnX], L + "/input/y/click");  // Xbox Y position -> GamePad X
            add(ctl.btn[kBtnPlus], L + "/input/menu/click");
            break;
        case kIndex:
            add(ctl.btn[kBtnB], R + "/input/a/click");
            add(ctl.btn[kBtnA], R + "/input/b/click");
            add(shoot, L + "/input/a/click");
            add(ctl.btn[kBtnPlus], L + "/input/b/click");  // the Index has no menu button
            break;
    }
    return v;
}

const char* action_label(XrAction a) {
    if (a == ctl.select) return "select";
    if (a == ctl.tvAim) return "tv_aim";
    if (a == ctl.stickL) return "aim_left_stick";
    if (a == ctl.stickR) return "aim_right_stick";
    if (a == ctl.recentre) return "recentre";
    if (a == ctl.aimPose) return "aim pose";
    if (a == ctl.haptic) return "haptic";
    for (int i = 0; i < kBtnCount; ++i)
        if (a == ctl.btn[i]) return kBtnInfo[i].name;
    return "?";
}

// Suggests one profile's bindings. Each binding is tried on its own on top of those accepted so far, so a path
// the runtime does not know costs only that binding. Returns the accepted actions (for the unbound report).
bool suggest_profile(const char* name, ProfileKind kind, std::vector<XrAction>& bound) {
    XrPath profile = XR_NULL_PATH;
    if (!XR_SUCCEEDED(xrStringToPath(g.instance, name, &profile))) {
        LOG("[sfg vr] bindings %s: not a valid path string", name);
        return false;
    }
    const std::vector<Bind> all = make_bindings(kind);
    std::vector<XrActionSuggestedBinding> accepted;
    std::string rejected;
    int rejectedCount = 0;
    XrResult first = XR_SUCCESS;
    for (size_t i = 0; i < all.size(); ++i) {
        XrPath path = XR_NULL_PATH;
        if (!string_path(all[i].path, &path)) { rejected += " " + all[i].path; ++rejectedCount; continue; }
        std::vector<XrActionSuggestedBinding> trial = accepted;
        trial.push_back({all[i].action, path});
        const XrResult r = suggest(profile, trial);
        if (XR_SUCCEEDED(r)) {
            accepted = std::move(trial);
        } else {
            if (accepted.empty() && i == 0) {  // the pose itself: the profile is unusable here
                first = r;
                break;
            }
            rejected += " " + all[i].path;
            ++rejectedCount;
        }
    }
    if (first != XR_SUCCESS || accepted.empty()) {
        LOG("[sfg vr] bindings %s: refused by the runtime (%s)", name, first != XR_SUCCESS ? result_text(first) : "nothing accepted");
        return false;
    }
    suggest(profile, accepted);  // the final set (the last trial may have been a refused one)
    LOG("[sfg vr] bindings %s: %u accepted, %d refused%s%s", name, unsigned(accepted.size()), rejectedCount,
        rejectedCount ? ":" : "", rejected.c_str());
    // actions with no binding in this profile
    std::string none;
    std::vector<XrAction> mine;
    for (const auto& b : accepted) mine.push_back(b.action);
    auto has = [&](XrAction a) { return std::find(mine.begin(), mine.end(), a) != mine.end(); };
    for (XrAction a : {ctl.select, ctl.tvAim, ctl.stickL, ctl.stickR, ctl.recentre}) if (!has(a)) none += std::string(" ") + action_label(a) + ",";
    for (int i = 0; i < kBtnCount; ++i) if (!has(ctl.btn[i])) none += std::string(" ") + kBtnInfo[i].name + ",";
    LOG("[sfg vr] %s: actions without a binding (rebind in SteamVR's binding editor):%s", name, none.empty() ? " none" : none.c_str());
    bound.insert(bound.end(), mine.begin(), mine.end());
    return true;
}

// Action set, actions, suggested bindings, attach, aim spaces. False: no controller input (the game still shows).
bool setup_input() {
    read_tvaim_config();
    if (!string_path("/user/hand/left", &ctl.hand[0]) || !string_path("/user/hand/right", &ctl.hand[1])) return false;
    XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
    std::strncpy(si.actionSetName, "gameplay", XR_MAX_ACTION_SET_NAME_SIZE - 1);
    std::strncpy(si.localizedActionSetName, "Star Fox Guard gameplay", XR_MAX_LOCALIZED_ACTION_SET_NAME_SIZE - 1);
    if (!ok(xrCreateActionSet(g.instance, &si, &ctl.set), "xrCreateActionSet")) return false;
    auto make = [&](XrAction& out, XrActionType type, const char* id, const char* name, bool hands) {
        XrActionCreateInfo ai{XR_TYPE_ACTION_CREATE_INFO};
        ai.actionType = type;
        std::strncpy(ai.actionName, id, XR_MAX_ACTION_NAME_SIZE - 1);
        std::strncpy(ai.localizedActionName, name, XR_MAX_LOCALIZED_ACTION_NAME_SIZE - 1);
        if (hands) { ai.countSubactionPaths = 2; ai.subactionPaths = ctl.hand; }
        return ok(xrCreateAction(ctl.set, &ai, &out), id);
    };
    bool good = make(ctl.select, XR_ACTION_TYPE_BOOLEAN_INPUT, "select", "Touch GamePad screen (trigger)", true) &&
                make(ctl.tvAim, XR_ACTION_TYPE_BOOLEAN_INPUT, "tv_aim", "Aim with the TV panel (hold)", true) &&
                make(ctl.stickL, XR_ACTION_TYPE_VECTOR2F_INPUT, "aim_left_stick", "GamePad left stick", false) &&
                make(ctl.stickR, XR_ACTION_TYPE_VECTOR2F_INPUT, "aim_right_stick", "GamePad right stick", false) &&
                make(ctl.recentre, XR_ACTION_TYPE_BOOLEAN_INPUT, "recentre", "Recentre the panels", false) &&
                make(ctl.aimPose, XR_ACTION_TYPE_POSE_INPUT, "aim_pose", "Controller beam", true) &&
                make(ctl.haptic, XR_ACTION_TYPE_VIBRATION_OUTPUT, "haptic", "Vibration", true);
    for (int i = 0; good && i < kBtnCount; ++i)
        good = make(ctl.btn[i], XR_ACTION_TYPE_BOOLEAN_INPUT, kBtnInfo[i].id, kBtnInfo[i].name, true);
    if (!good) return false;

    std::vector<XrAction> bound;
    int accepted = 0;
    if (ctl.haveFrameProfile) {
        for (const char* name : kFrameProfiles) {
            if (suggest_profile(name, kFrame, bound)) { ++accepted; break; }
        }
    } else {
        LOG("[sfg vr] no Steam Frame controller profile in this runtime; the Touch profile is its documented fallback");
    }
    accepted += suggest_profile(kTouchProfile, kTouch, bound);
    accepted += suggest_profile(kIndexProfile, kIndex, bound);
    if (!accepted) LOG("[sfg vr] no interaction profile accepted bindings; controllers will do nothing");
    {
        std::string none;
        for (XrAction a : {ctl.select, ctl.tvAim, ctl.stickL, ctl.stickR, ctl.recentre})
            if (std::find(bound.begin(), bound.end(), a) == bound.end()) none += std::string(" ") + action_label(a) + ",";
        for (int i = 0; i < kBtnCount; ++i)
            if (std::find(bound.begin(), bound.end(), ctl.btn[i]) == bound.end()) none += std::string(" ") + kBtnInfo[i].name + ",";
        LOG("[sfg vr] actions bound in no profile at all:%s", none.empty() ? " none" : none.c_str());
    }
    XrSessionActionSetsAttachInfo ai{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    ai.countActionSets = 1;
    ai.actionSets = &ctl.set;
    if (!ok(xrAttachSessionActionSets(g.session, &ai), "xrAttachSessionActionSets")) return false;
    for (int h = 0; h < 2; ++h) {
        XrActionSpaceCreateInfo sp{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        sp.action = ctl.aimPose;
        sp.subactionPath = ctl.hand[h];
        sp.poseInActionSpace.orientation.w = 1;
        if (!ok(xrCreateActionSpace(g.session, &sp, &ctl.aimSpace[h]), "xrCreateActionSpace(aim)")) {
            ctl.aimSpace[h] = XR_NULL_HANDLE;
            return false;
        }
    }
    LOG("[sfg vr] controller actions ready (action set \"gameplay\"); trigger touches the GamePad panel, squeeze aims on the "
        "TV panel (%s%s)", g_tvaim.on ? "on, drives the " : "off", g_tvaim.on ? (g_tvaim.right ? "right stick" : "left stick") : "");
    if (g_tvaim.on)
        LOG("[sfg vr] TV aim settings: gain %.2f, dead-zone offset %.2f, stick %s, invert Y %s", g_tvaim.gain, g_tvaim.dead,
            g_tvaim.right ? "right" : "left", g_tvaim.invertY ? "yes" : "no");
    ctl.ready = true;
    return true;
}

void log_profiles() {
    for (int h = 0; h < 2; ++h) {
        XrInteractionProfileState st{XR_TYPE_INTERACTION_PROFILE_STATE};
        if (!XR_SUCCEEDED(xrGetCurrentInteractionProfile(g.session, ctl.hand[h], &st))) continue;
        char text[XR_MAX_PATH_LENGTH] = "(none)";
        uint32_t n = 0;
        if (st.interactionProfile != XR_NULL_PATH) xrPathToString(g.instance, st.interactionProfile, sizeof text, &n, text);
        LOG("[sfg vr] interaction profile, %s hand: %s", h ? "right" : "left", text);
    }
}

// SFG_VR_RUMBLE=<ms>,<strength 0..1>, default 80,1.0 (30 ms at 0.5 was not felt on the Steam Frame, 2026-12-07);
// SFG_VR_RUMBLE=0 turns vibration off. A pulse is never stopped with amplitude 0.
void pulse(int hand) {
    static float ms = -1.0f, amp = 1.0f;
    if (ms < 0.0f) {
        ms = 80.0f;
        if (const char* e = std::getenv("SFG_VR_RUMBLE")) {
            float a = 0.0f, b = 1.0f;
            int n = std::sscanf(e, "%f,%f", &a, &b);
            if (n >= 1) ms = a < 0.0f ? 0.0f : a;
            if (n >= 2) amp = b < 0.0f ? 0.0f : (b > 1.0f ? 1.0f : b);
        }
        LOG("[sfg vr] rumble: %.0f ms at strength %.2f%s", ms, amp, ms <= 0.0f ? " (off)" : "");
    }
    if (ms <= 0.0f || amp <= 0.0f) return;
    XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
    hi.action = ctl.haptic;
    hi.subactionPath = ctl.hand[hand];
    XrHapticVibration vib{XR_TYPE_HAPTIC_VIBRATION};
    vib.duration = XrDuration(ms * 1000000.0f);  // ns
    vib.frequency = XR_FREQUENCY_UNSPECIFIED;
    vib.amplitude = amp;
    ok(xrApplyHapticFeedback(g.session, &hi, reinterpret_cast<const XrHapticBaseHeader*>(&vib)), "xrApplyHapticFeedback");
}

bool get_bool(XrAction a, XrPath sub, bool* changed = nullptr) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    gi.subactionPath = sub;
    XrActionStateBoolean st{XR_TYPE_ACTION_STATE_BOOLEAN};
    if (!ok(xrGetActionStateBoolean(g.session, &gi, &st), "xrGetActionStateBoolean") || !st.isActive) return false;
    if (changed) *changed = st.changedSinceLastSync != XR_FALSE;
    return st.currentState != XR_FALSE;
}
bool get_vec2(XrAction a, float* x, float* y) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    XrActionStateVector2f st{XR_TYPE_ACTION_STATE_VECTOR2F};
    if (!ok(xrGetActionStateVector2f(g.session, &gi, &st), "xrGetActionStateVector2f") || !st.isActive) return false;
    *x = st.currentState.x;
    *y = st.currentState.y;
    return true;
}

void clear_snapshot() {  // nothing stays pressed when the controllers stop being read
    std::lock_guard<std::mutex> lock(g_snap_mu);
    g_snap = Snapshot{};
}

// Once per headset frame while FOCUSED (frame loop thread, before the frame's queue lock): sync the actions,
// ray-cast both beams against both panels, run the touch ownership, and publish the snapshot.
void update_input(XrTime time) {
    if (!ctl.ready) return;
    if (!ctl.focused) {
        return;
    }
    XrActiveActionSet active{ctl.set, XR_NULL_PATH};
    XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
    sync.countActiveActionSets = 1;
    sync.activeActionSets = &active;
    if (!ok(xrSyncActions(g.session, &sync), "xrSyncActions")) return;

    Snapshot s;
    uint32_t pressedNow = 0;
    bool shootPulse[2] = {false, false};
    for (int b = 0; b < kBtnCount; ++b)
        for (int h = 0; h < 2; ++h) {
            bool changed = false;
            if (!get_bool(ctl.btn[b], ctl.hand[h], &changed)) continue;
            s.held |= kBtnInfo[b].bit;
            if (changed) {
                pressedNow |= kBtnInfo[b].bit;
                if (b == kShootButton) shootPulse[h] = true;
            }
        }
    for (int h = 0; h < 2; ++h)
        if (shootPulse[h]) pulse(h);
    {
        bool changed = false;
        if (get_bool(ctl.recentre, XR_NULL_PATH, &changed) && changed) {
            g.recentre = true;
            LOG("[sfg vr] recentre (right stick click)");
        }
    }
    get_vec2(ctl.stickL, &s.lsx, &s.lsy);
    get_vec2(ctl.stickR, &s.rsx, &s.rsy);

    // panel geometry, as the frame will show it
    XrPosef panelPose[kPanels]{};
    double panelW[kPanels]{}, panelH[kPanels]{};
    bool panelOn[kPanels]{};
    if (g_ref.valid) {
        std::lock_guard<std::mutex> queue(gfxvk::graphics_queue_mutex());
        for (int i = 0; i < kPanels; ++i) {
            const Panel& p = g.panel[i];
            if (i == kRightEye || !p.hasPicture || !p.swapchain || !p.width || !p.height) continue;  // the right-eye copy has no beam target
            panelOn[i] = true;
            panelPose[i] = panel_pose(p.place);
            panelW[i] = p.place.width;
            panelH[i] = p.place.width * double(p.height) / double(p.width);
        }
    }
    bool trigger[2] = {false, false}, squeeze[2] = {false, false};
    XrPosef aimPose[2]{};
    bool aimOk[2] = {false, false};
    Hit hit[2][kPanels];
    for (int h = 0; h < 2; ++h) {
        trigger[h] = get_bool(ctl.select, ctl.hand[h]);
        squeeze[h] = get_bool(ctl.tvAim, ctl.hand[h]);
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        const XrSpaceLocationFlags need = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
        if (!ctl.aimSpace[h] || !XR_SUCCEEDED(xrLocateSpace(ctl.aimSpace[h], g.base, time, &loc)) ||
            (loc.locationFlags & need) != need)
            continue;
        aimPose[h] = loc.pose;
        aimOk[h] = true;
        for (int i = 0; i < kPanels; ++i)
            if (panelOn[i]) hit[h][i] = intersect(loc.pose, panelPose[i], panelW[i], panelH[i]);
    }
    auto uv = [&](int h, int i, float* u, float* v) {
        *u = float(std::min(1.0, std::max(0.0, 0.5 + hit[h][i].lx / panelW[i])));
        *v = float(std::min(1.0, std::max(0.0, 0.5 - hit[h][i].ly / panelH[i])));  // quad +y is up; the picture's y runs down
    };
    // Panel grab (left squeeze): a press while the left beam is on the TV or the GamePad grabs that panel; it follows the left
    // controller rigidly (the grab-time offset in position and orientation) until the squeeze is released. The left stick
    // resizes it meanwhile and is not sent to the game. The TV's right-eye copy takes the TV's place and width in the frame.
    static int grabbed = -1;
    static XrPosef grabOffset{};
    static bool wasSqueezeL = false;
    static auto lastUpdate = std::chrono::steady_clock::now();
    const auto nowT = std::chrono::steady_clock::now();
    const double dt = std::min(0.1, std::chrono::duration<double>(nowT - lastUpdate).count());
    lastUpdate = nowT;
    const float resizeStick = s.lsy;
    const float nudgeStickX = s.rsx, nudgeStickY = s.rsy;
    if (grabbed >= 0) {
        if (!squeeze[0]) {
            LOG("[sfg vr] grab ended: %s panel width %.2f m at (%.2f, %.2f, %.2f)", kPanelName[grabbed], g.panel[grabbed].place.width,
                g.panel[grabbed].place.x, g.panel[grabbed].place.y, g.panel[grabbed].place.z);
            grabbed = -1;
            save_layout("grab end");
        } else if (aimOk[0]) {
            PanelPlace& pl = g.panel[grabbed].place;
            if (std::fabs(resizeStick) > 0.15f) {  // dead zone, then smooth: 1.5x per second at full deflection
                const double d = (std::fabs(resizeStick) - 0.15) / 0.85 * (resizeStick < 0 ? -1.0 : 1.0);
                pl.width = std::min(kMaxPanelWidth, std::max(kMinPanelWidth, pl.width * std::exp(std::log(1.5) * d * dt)));
            }
            {   // right stick nudges the held panel: Y up/down (world up), X further (right) / closer (left) along the horizontal head-to-panel
                // direction, SFG_VR_NUDGE_SPEED m/s (default 1) at full deflection. Accumulated into grabOffset so the hand-follow keeps it.
                static const double nudgeSpeed = [] { const char* e = std::getenv("SFG_VR_NUDGE_SPEED"); return e && *e ? std::atof(e) : 1.0; }();
                auto dz = [](float v) { return std::fabs(v) > 0.15f ? (std::fabs(v) - 0.15) / 0.85 * (v < 0 ? -1.0 : 1.0) : 0.0; };
                const double nx = dz(nudgeStickX), ny = dz(nudgeStickY);
                if (nx != 0 || ny != 0) {
                    V3 d{0, ny * nudgeSpeed * dt, 0};
                    XrSpaceLocation hl{XR_TYPE_SPACE_LOCATION};
                    double hx = panelPose[grabbed].position.x, hz = panelPose[grabbed].position.z;
                    if (g.view && XR_SUCCEEDED(xrLocateSpace(g.view, g.base, time, &hl)) &&
                        (hl.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
                        hx -= hl.pose.position.x; hz -= hl.pose.position.z;
                    } else {
                        hx -= g_ref.pos[0]; hz -= g_ref.pos[2];
                    }
                    const double hn = std::sqrt(hx * hx + hz * hz);
                    if (hn > 0.05) { d.x = hx / hn * nx * nudgeSpeed * dt; d.z = hz / hn * nx * nudgeSpeed * dt; }
                    const V3 t = rotate(conjugate(aimPose[0].orientation), d);  // world step -> the controller's frame
                    grabOffset.position.x += float(t.x); grabOffset.position.y += float(t.y); grabOffset.position.z += float(t.z);
                }
            }
            if (grabbed == 0) {  // the TV (and its right-eye copy): follows the hand fully but horizon locked (no roll)
                const double kq[4] = {pl.qx, pl.qy, pl.qz, pl.qw};
                const bool hadQ = pl.useQ;
                XrPosef w = pose_mul(aimPose[0], grabOffset);
                double wq[4] = {w.orientation.x, w.orientation.y, w.orientation.z, w.orientation.w};
                const bool lev = level_quat(wq);
                if (lev) w.orientation = {float(wq[0]), float(wq[1]), float(wq[2]), float(wq[3])};
                set_place_from_world(pl, w);
                if (!lev && hadQ) { pl.qx = kq[0]; pl.qy = kq[1]; pl.qz = kq[2]; pl.qw = kq[3]; }  // normal near vertical: keep the last orientation
            } else {
                set_place_from_world(pl, pose_mul(aimPose[0], grabOffset));
            }
        }
    } else if (squeeze[0] && !wasSqueezeL && aimOk[0]) {
        int pick = -1;
        for (int i = 0; i < 2; ++i)  // the TV or the GamePad: the nearer one the beam hits
            if (panelOn[i] && hit[0][i].hit && (pick < 0 || hit[0][i].t < hit[0][pick].t)) pick = i;
        if (pick >= 0) {
            grabbed = pick;
            grabOffset = pose_mul(pose_inverse(aimPose[0]), panelPose[pick]);
            pulse(0);
            LOG("[sfg vr] grab started: %s panel, width %.2f m", kPanelName[pick], g.panel[pick].place.width);
        }
    }
    wasSqueezeL = squeeze[0];
    if (grabbed >= 0) s.lsx = s.lsy = s.rsx = s.rsy = 0;  // the left stick resizes, the right nudges: the game gets neither
    // GamePad touch: the first hand whose trigger goes down on the panel owns it until released (or the beam leaves)
    static int owner = -1;
    static bool wasTrigger[2] = {false, false};
    static bool touchLogged = false;
    if (owner >= 0 && !(trigger[owner] && hit[owner][1].hit)) owner = -1;
    if (owner < 0)
        for (int h = 1; h >= 0; --h)
            if (trigger[h] && !wasTrigger[h] && hit[h][1].hit) {
                owner = h;
                pulse(h);
                break;
            }
    wasTrigger[0] = trigger[0];
    wasTrigger[1] = trigger[1];
    if (owner >= 0) {
        s.touch = true;
        uv(owner, 1, &s.tx, &s.ty);
        if (!touchLogged) {
            touchLogged = true;
            LOG("[sfg vr] first GamePad touch: %s hand at (%.3f, %.3f) of the picture from its top left", owner ? "right" : "left", s.tx, s.ty);
        }
    }
    // TV aim
    static bool aimLogged = false;
    if (g_tvaim.on)
        for (int h = 1; h >= 1 && !s.tvaim; --h)  // the right hand only: the left squeeze grabs panels
            if (squeeze[h] && hit[h][0].hit) {
                s.tvaim = true;
                s.tvx = float(std::min(1.0, std::max(-1.0, hit[h][0].lx / (panelW[0] * 0.5))));
                s.tvy = float(std::min(1.0, std::max(-1.0, hit[h][0].ly / (panelH[0] * 0.5))));
                if (!aimLogged) {
                    aimLogged = true;
                    LOG("[sfg vr] TV aim engaged by the %s hand: offset (%.2f, %.2f); gain %.2f, dead-zone %.2f, %s stick%s", h ? "right" : "left",
                        s.tvx, s.tvy, g_tvaim.gain, g_tvaim.dead, g_tvaim.right ? "right" : "left", g_tvaim.invertY ? ", Y inverted" : "");
                }
            }
    // dots: the beam's spot on the GamePad panel (always), on the TV panel while tv_aim is held
    for (int h = 0; h < 2; ++h) {
        if (hit[h][1].hit) { s.dot[1][h].on = true; uv(h, 1, &s.dot[1][h].u, &s.dot[1][h].v); s.dot[1][h].pressed = trigger[h]; }
        if (g_tvaim.on && h == 1 && squeeze[h] && hit[h][0].hit) { s.dot[0][h].on = true; uv(h, 0, &s.dot[0][h].u, &s.dot[0][h].v); s.dot[0][h].pressed = true; }
    }
    std::lock_guard<std::mutex> lock(g_snap_mu);
    s.pending = g_snap.pending | pressedNow;
    g_snap = s;
}

// ---- Beam dots: a small square drawn into a panel's swapchain image after the picture is blitted in. A 1x1 image
// is cleared to the dot's colour in the renderer's command buffer and blitted (scaled, nearest) onto the spot: no
// render pass, no pipeline. A dark square under a coloured one makes the outline. (Render thread.)
struct DotImage { VkImage image = VK_NULL_HANDLE; VkDeviceMemory memory = VK_NULL_HANDLE; bool tried = false; };
DotImage g_dotImage;

bool ensure_dot_image() {
    if (g_dotImage.image) return true;
    if (g_dotImage.tried) return false;
    g_dotImage.tried = true;
    using namespace gfxvk;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {1, 1, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage image = VK_NULL_HANDLE;
    if (vkCreateImage(R.device, &ci, nullptr, &image) != VK_SUCCESS) {
        LOG("[sfg vr] could not create the beam-dot image; no dots");
        return false;
    }
    VkMemoryRequirements mr{};
    vkGetImageMemoryRequirements(R.device, image, &mr);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (vkAllocateMemory(R.device, &mai, nullptr, &memory) != VK_SUCCESS ||
        vkBindImageMemory(R.device, image, memory, 0) != VK_SUCCESS) {
        if (memory) vkFreeMemory(R.device, memory, nullptr);
        vkDestroyImage(R.device, image, nullptr);
        LOG("[sfg vr] could not back the beam-dot image; no dots");
        return false;
    }
    g_dotImage.image = image;
    g_dotImage.memory = memory;
    return true;
}

// An axis-aligned square of `colour` (rgba) centred on (cx, cy) with the given half-size, clipped to the image.
void blit_square(VkCommandBuffer cmd, VkImage dst, int width, int height, int cx, int cy, int half, const float* colour) {
    const int x0 = std::max(cx - half, 0), x1 = std::min(cx + half + 1, width);
    const int y0 = std::max(cy - half, 0), y1 = std::min(cy + half + 1, height);
    if (x1 <= x0 || y1 <= y0) return;
    using namespace gfxvk;
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = g_dotImage.image;
    b.subresourceRange = range;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;  // the old colour is not needed
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;  // the previous dot's blit has finished reading
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    record::vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                                 nullptr, 1, &b);
    VkClearColorValue value{};
    for (int k = 0; k < 4; ++k) value.float32[k] = colour[k];
    record::vkCmdClearColorImage(cmd, g_dotImage.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &range);
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    record::vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                                 nullptr, 1, &b);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {1, 1, 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[0] = {x0, y0, 0};
    blit.dstOffsets[1] = {x1, y1, 1};
    record::vkCmdBlitImage(cmd, g_dotImage.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
}

// The dot at (u, v) of a panel image (the picture's top left is (0, 0)). Left hand cyan, right hand orange;
// brighter while the trigger is down.
void draw_dot(VkCommandBuffer cmd, VkImage dst, int width, int height, const Dot& dot, int hand) {
    if (!dot.on || !ensure_dot_image()) return;
    const int diameter = std::max(6, int(0.012 * width + 0.5));
    const int half = diameter / 2, rim = std::max(2, diameter / 4);
    const int cx = int(dot.u * float(width)), cy = int(dot.v * float(height));
    static const float kDark[4] = {0.f, 0.f, 0.f, 1.f};
    static const float kColour[2][2][4] = {{{0.f, 0.55f, 0.6f, 1.f}, {0.4f, 1.f, 1.f, 1.f}},    // left: cyan, brighter pressed
                                           {{0.75f, 0.3f, 0.f, 1.f}, {1.f, 0.7f, 0.15f, 1.f}}};  // right: orange
    blit_square(cmd, dst, width, height, cx, cy, half + rim, kDark);
    blit_square(cmd, dst, width, height, cx, cy, half, kColour[hand][dot.pressed ? 1 : 0]);
}

// The headset's frame loop and the session's life, on its own thread.
void frame_loop() {
    bool running = false;
    int failures = 0;  // in a row: the loop gives up after 20
    bool announcedLayers = false;
    bool announcedStereo = false;
    struct SceneGuard { ~SceneGuard() { sfgscene::shutdown(); } } sceneGuard;  // frees the scene's GPU objects and swapchains when the loop ends
    auto give_up = [&](const char* why) {
        LOG("[sfg vr] %s; VR stopped, the game continues flat", why);
        g.running = false;
        ctl.focused = false;
        clear_snapshot();
    };
    while (!g.stop) {
        XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
        while (xrPollEvent(g.instance, &event) == XR_SUCCESS) {
            if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                const auto& changed = *reinterpret_cast<XrEventDataSessionStateChanged*>(&event);
                LOG("[sfg vr] session state: %s", state_name(changed.state));
                ctl.focused = changed.state == XR_SESSION_STATE_FOCUSED;  // actions are synced only then
                if (!ctl.focused) clear_snapshot();
                if (changed.state == XR_SESSION_STATE_READY) {
                    XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                    bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    running = ok(xrBeginSession(g.session, &bi), "xrBeginSession");
                    g.running = running;
                    if (running) LOG("[sfg vr] session running: the TV and GamePad pictures show as two panels");
                    else { give_up("the session would not start"); return; }
                } else if (changed.state == XR_SESSION_STATE_FOCUSED) {
                    g.recentre = true;  // the headset is on: put the panels in front of where it looks now
                } else if (changed.state == XR_SESSION_STATE_STOPPING) {
                    running = false;
                    g.running = false;
                    ok(xrEndSession(g.session), "xrEndSession");
                } else if (changed.state == XR_SESSION_STATE_EXITING || changed.state == XR_SESSION_STATE_LOSS_PENDING) {
                    give_up("the runtime closed the session");
                    return;
                }
            } else if (event.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) {
                if (ctl.ready) log_profiles();
            } else if (event.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
                g.recentre = true;  // the headset's own recentre moved the space: start again from the head
            } else if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
                give_up("the VR runtime is going away");
                return;
            }
            event = {XR_TYPE_EVENT_DATA_BUFFER};
        }
        if (!running) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        XrFrameState fs{XR_TYPE_FRAME_STATE};
        if (!ok(xrWaitFrame(g.session, nullptr, &fs), "xrWaitFrame")) {
            if (++failures > 20) { give_up("the VR runtime keeps failing"); return; }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        {
            // the runtime may use the renderer's queue in any of its frame calls: under the queue lock
            std::lock_guard<std::mutex> queue(gfxvk::graphics_queue_mutex());
            if (!ok(xrBeginFrame(g.session, nullptr), "xrBeginFrame") && ++failures > 20) {
                give_up("the VR runtime keeps failing");
                return;
            }
        }
        // the recentre: once at the start (the first tracked head pose), then F8 and the runtime's own recentre
        {
            const bool key = recentre_key();
            if (g.recentre.load() || key || !g_ref.valid) {
                XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
                const XrSpaceLocationFlags need = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
                if (XR_SUCCEEDED(xrLocateSpace(g.view, g.base, fs.predictedDisplayTime, &loc)) &&
                    (loc.locationFlags & need) == need) {
                    g.recentre = false;
                    set_reference(loc.pose);
                    LOG("[sfg vr] recentred: head at (%.2f, %.2f, %.2f) m in %s space, facing %.0f degrees", g_ref.pos[0],
                        g_ref.pos[1], g_ref.pos[2], g.baseName, std::atan2(g_ref.sinYaw, g_ref.cosYaw) * 57.29577951308232);
                }
            }
        }
        update_input(fs.predictedDisplayTime);  // controllers: only while FOCUSED
        update_parallax(fs.predictedDisplayTime);  // head-coupled parallax of the stereo TV (SFG_VR_PARALLAX)
        // level 2: the sky/stage projection layer (null when no scene is loaded); drawn here, before the queue lock below is
        // taken, because sfgscene::frame takes that lock itself for its acquire/submit/release
        const XrCompositionLayerBaseHeader* sceneLayer = nullptr;
        if (fs.shouldRender && g_ref.valid && sfgscene::active()) {
            sfgscene::Ref ref;
            ref.sinYaw = g_ref.sinYaw;
            ref.cosYaw = g_ref.cosYaw;
            for (int i = 0; i < 3; ++i) ref.pos[i] = g_ref.pos[i];
            sceneLayer = sfgscene::frame(g.base, fs.predictedDisplayTime, ref);
        }
        XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
        ei.displayTime = fs.predictedDisplayTime;
        ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        XrCompositionLayerQuad quad[kPanels];
        for (auto& q : quad) q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        const XrCompositionLayerBaseHeader* layers[kPanels + 1]{};
        uint32_t layerCount = 0;
        // from here to xrEndFrame under the queue lock: a panel's picture is released and shown consistently
        std::lock_guard<std::mutex> queue(gfxvk::graphics_queue_mutex());
        if (fs.shouldRender && g_ref.valid) {
            // stereo 3D: the TV shows as two quads, one per eye (the left eye's picture is R.tv.scan, the right eye's
            // stereoRight.scan; swapped when the renderer's swap flag is set); only once both pictures exist
            const bool stereoShown = g.stereoOn && g.panel[0].hasPicture && g.panel[0].swapchain &&
                                     g.panel[kRightEye].hasPicture && g.panel[kRightEye].swapchain;
            auto add_quad = [&](int i, XrEyeVisibility eye) {
                Panel& p = g.panel[i];
                if (!p.hasPicture || !p.swapchain || !p.width || !p.height) return;
                const Panel& shape = g.panel[i == kRightEye ? 0 : i];  // the right eye: the TV's place and size
                XrCompositionLayerQuad& q = quad[layerCount];
                q.layerFlags = 0;
                q.space = g.base;
                q.eyeVisibility = eye;
                q.subImage.swapchain = p.swapchain;
                q.subImage.imageRect = {{0, 0}, {int32_t(p.width), int32_t(p.height)}};
                q.subImage.imageArrayIndex = 0;
                q.pose = panel_pose(shape.place);
                q.size = {float(shape.place.width), float(shape.place.width * double(p.height) / double(p.width))};
                layers[layerCount] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&q);
                ++layerCount;
            };
            if (stereoShown) {
                add_quad(g.stereoSwap ? kRightEye : 0, XR_EYE_VISIBILITY_LEFT);
                add_quad(g.stereoSwap ? 0 : kRightEye, XR_EYE_VISIBILITY_RIGHT);
                if (!announcedStereo) {
                    announcedStereo = true;
                    LOG("[sfg vr] stereo 3D: the TV shows as two eye quads (swap %d)", g.stereoSwap ? 1 : 0);
                }
            } else {
                add_quad(0, XR_EYE_VISIBILITY_BOTH);
            }
            add_quad(1, XR_EYE_VISIBILITY_BOTH);  // the GamePad panel
        }
        const uint32_t panelCount = layerCount;
        if (sceneLayer) {  // the surroundings go first: the panels are drawn over them
            std::memmove(layers + 1, layers, layerCount * sizeof layers[0]);
            layers[0] = sceneLayer;
            ++layerCount;
        }
        ei.layerCount = layerCount;
        ei.layers = layerCount ? layers : nullptr;
        if (layerCount && !announcedLayers) {
            announcedLayers = true;
            LOG("[sfg vr] showing %u panel(s)%s in %s space", panelCount, sceneLayer ? " over the scene layer" : "", g.baseName);
        }
        if (ok(xrEndFrame(g.session, &ei), "xrEndFrame")) failures = 0;
        else if (++failures > 20) { give_up("the VR runtime keeps failing"); return; }
    }
}

// Lists the runtime's swapchain formats once.
bool list_formats() {
    if (g.formatsListed) return !g.formats.empty();
    g.formatsListed = true;
    uint32_t n = 0;
    xrEnumerateSwapchainFormats(g.session, 0, &n, nullptr);
    g.formats.resize(n);
    if (!n || !ok(xrEnumerateSwapchainFormats(g.session, n, &n, g.formats.data()), "xrEnumerateSwapchainFormats")) {
        g.formats.clear();
        return false;
    }
    return true;
}
bool srgb(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB || f == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}
void destroy_swapchain(Panel& p) {
    if (p.swapchain) xrDestroySwapchain(p.swapchain);
    p.swapchain = XR_NULL_HANDLE;
    p.images.clear();
    p.hasPicture = false;
    p.acquired = false;
    p.format = VK_FORMAT_UNDEFINED;
}
// A panel's swapchain, made at its first picture (queue lock held). An sRGB format when the game's picture is
// linear or sRGB (a blit then keeps its colours), otherwise an 8-bit UNORM one.
bool make_swapchain(int i, VkFormat source, bool linearValues, VkExtent3D picture) {
    Panel& p = g.panel[i];
    if (p.swapchain) return true;
    if (!list_formats()) return false;
    p.pictureWidth = p.width = picture.width;
    p.pictureHeight = p.height = picture.height;
    if (p.width > kMaxSwapchainSide) {
        p.height = uint32_t(uint64_t(p.height) * kMaxSwapchainSide / p.width);
        p.width = kMaxSwapchainSide;
    }
    const bool encode = linearValues || srgb(source);
    const VkFormat wantedFormats[] = {encode ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM,
                                      encode ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM};
    p.format = VK_FORMAT_UNDEFINED;
    for (VkFormat w : wantedFormats)
        for (int64_t f : g.formats)
            if (p.format == VK_FORMAT_UNDEFINED && f == int64_t(w)) p.format = w;
    if (p.format == VK_FORMAT_UNDEFINED) {
        static bool logged[kPanels]{};  // once per panel: the reason does not change between attempts
        if (!logged[i]) {
            logged[i] = true;
            LOG("[sfg vr] the headset offers no 8-bit %s image format for the %s panel (game picture format %d, %s values); no picture",
                encode ? "sRGB RGBA" : "UNORM RGBA", kPanelName[i], int(source), linearValues ? "linear" : "display-encoded");
        }
        return false;
    }
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
                    XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = int64_t(p.format);
    ci.sampleCount = 1;
    ci.width = p.width;
    ci.height = p.height;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    if (!ok(xrCreateSwapchain(g.session, &ci, &p.swapchain), "xrCreateSwapchain")) { p.swapchain = XR_NULL_HANDLE; return false; }
    uint32_t count = 0;
    xrEnumerateSwapchainImages(p.swapchain, 0, &count, nullptr);
    p.images.assign(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
    if (!ok(xrEnumerateSwapchainImages(p.swapchain, count, &count,
                reinterpret_cast<XrSwapchainImageBaseHeader*>(p.images.data())), "xrEnumerateSwapchainImages")) {
        destroy_swapchain(p);
        return false;
    }
    LOG("[sfg vr] %s panel: swapchain %ux%u, format %s (%d); game picture format %d, %s values", kPanelName[i], p.width,
        p.height, format_name(int64_t(p.format)), int(p.format), int(source), linearValues ? "linear" : "display-encoded");
    return true;
}

// ---- Stereo 3D (level 1): the renderer's stock stereo mode (F1 overlay > 3D output) draws the scene once per eye;
// the right eye's picture is stereoRight.scan. Both helpers run on the render thread (sfg_xr_record).

// SFG_VR_STEREO=1 (+ SFG_VR_STEREO_DEPTH / SFG_VR_STEREO_CONV): applied once, at VR start (after the saved settings
// were loaded, so they win over those); after that the F1 sliders are free.
void stereo_switch() {
    static bool done = false;
    if (done) return;
    done = true;
    const char* e = std::getenv("SFG_VR_STEREO");
    if (!(e && e[0] == '1')) return;
    stereo::set_mode(stereo::FullSBS);
    LOG("[sfg vr] SFG_VR_STEREO=1: stereo mode Full SBS");
    if (const char* d = std::getenv("SFG_VR_STEREO_DEPTH"); d && *d) {
        stereo::set_depth(float(std::atof(d)));
        LOG("[sfg vr] SFG_VR_STEREO_DEPTH=%s: stereo depth %.3f", d, stereo::requestedDepth.load());
    }
    if (const char* c = std::getenv("SFG_VR_STEREO_CONV"); c && *c) {
        stereo::set_convergence(float(std::atof(c)));
        LOG("[sfg vr] SFG_VR_STEREO_CONV=%s: stereo convergence %.1f", c, stereo::requestedConvergence.load());
    }
}

// Once per ~2 s while a stereo mode is on (or SFG_VR_STEREO is set): the "[sfg stereo]" line. The counters are
// per eye since the last line: projection rows project_eye rewrote (stereo_projection.h), draws recorded and draws
// that had a camera shift (draw.cpp). If the eye-1 numbers stay 0 while the mode is on, the stock mode does not
// reach the game's camera (or draws no second eye).
void stereo_diagnostic() {
    static const bool asked = [] { const char* e = std::getenv("SFG_VR_STEREO"); return e && e[0] == '1'; }();
    static auto last = std::chrono::steady_clock::now();
    static uint64_t prevRows[2]{}, prevDraws[2]{}, prevShifted[2]{}, prevPar = 0, prevFixed = 0;
    if (stereo::frame.mode == stereo::Off && !asked) return;
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(2)) return;
    last = now;
    uint64_t rows[2], draws[2], shifted[2];
    for (int e = 0; e < 2; ++e) {
        rows[e] = stereo::projectedRows[e].load(std::memory_order_relaxed);
        draws[e] = stereo::eyeDraws[e].load(std::memory_order_relaxed);
        shifted[e] = stereo::eyeShiftedDraws[e].load(std::memory_order_relaxed);
    }
    static const char* const kModeName[] = {"Off", "HalfSBS", "FullSBS", "TAB"};
    const int m = stereo::frame.mode;
    LOG("[sfg stereo] mode %s, depth %.3f, convergence %.1f, swap %d | projection rows rewritten since last line: left %llu right %llu | "
        "draws: left %llu right %llu (with camera shift: left %llu right %llu) | right-eye scan %s",
        m >= 0 && m < 4 ? kModeName[m] : "?", stereo::frame.depth, stereo::frame.convergence, stereo::frame.swap ? 1 : 0,
        (unsigned long long)(rows[0] - prevRows[0]), (unsigned long long)(rows[1] - prevRows[1]),
        (unsigned long long)(draws[0] - prevDraws[0]), (unsigned long long)(draws[1] - prevDraws[1]),
        (unsigned long long)(shifted[0] - prevShifted[0]), (unsigned long long)(shifted[1] - prevShifted[1]),
        gfxvk::stereoRight.scan ? "yes" : "no");
    for (int e = 0; e < 2; ++e) { prevRows[e] = rows[e]; prevDraws[e] = draws[e]; prevShifted[e] = shifted[e]; }
    // Parallax only on the main view: left-eye draws with a camera shift that got head-coupled parallax / the fixed offset since the
    // last line, and the viewport sizes (since start, widest counts first, top 6) of those draws.
    const uint64_t par = stereo::parallaxDraws.load(std::memory_order_relaxed), fix = stereo::fixedDraws.load(std::memory_order_relaxed);
    struct Vp { uint32_t key; uint64_t n; } vps[stereo::kViewportSlots];
    int nvp = 0;
    for (int i = 0; i < stereo::kViewportSlots; ++i) {
        const uint32_t k = stereo::viewportKey[i].load(std::memory_order_relaxed);
        if (k) vps[nvp++] = {k, stereo::viewportCount[i].load(std::memory_order_relaxed)};
    }
    std::sort(vps, vps + nvp, [](const Vp& a, const Vp& b) { return a.n > b.n; });
    std::string vpText;
    for (int i = 0; i < nvp && i < 6; ++i) {
        char b[48]; std::snprintf(b, sizeof b, " %ux%u:%llu", vps[i].key >> 16, vps[i].key & 0xFFFF, (unsigned long long)vps[i].n);
        vpText += b;
    }
    LOG("[sfg stereo] parallax split (viewport width >= %.0f px; feeds: depth x%.2f, conv %.2f): draws with parallax %llu, with fixed offset %llu since last line | viewports seen (since start, WxH:draws):%s",
        stereo::parallax_min_width(), stereo::feed_depth(), stereo::feed_conv() > 0 ? stereo::feed_conv() : double(stereo::requestedConvergence.load()), (unsigned long long)(par - prevPar), (unsigned long long)(fix - prevFixed), vpText.c_str());
    prevPar = par; prevFixed = fix;
}

}  // namespace

// backend.cpp, in place of vkCreateInstance. False: not handled here (VR off or unavailable); the
// renderer creates the instance itself and the game runs flat.
bool sfg_xr_create_vk_instance(const VkInstanceCreateInfo* createInfo, PFN_vkGetInstanceProcAddr getProc,
                               VkInstance* out, VkResult* result) {
    if (!wanted() || !getProc || !start_instance()) return false;
    XrVulkanInstanceCreateInfoKHR ci{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
    ci.systemId = g.system;
    ci.pfnGetInstanceProcAddr = getProc;
    ci.vulkanCreateInfo = createInfo;
    VkResult vk = VK_SUCCESS;
    if (!ok(g.createInstance(g.instance, &ci, out, &vk), "xrCreateVulkanInstanceKHR")) return false;
    *result = vk;
    if (vk == VK_SUCCESS) g.vkInstance = *out;
    else LOG("[sfg vr] Vulkan refused the instance the VR runtime asked for (VkResult %d)", int(vk));
    return true;
}

// backend.cpp, after its own choice: the GPU the headset is attached to (null: no preference).
VkPhysicalDevice sfg_xr_vk_physical_device(VkInstance instance) {
    if (!g.instance || instance != g.vkInstance) return VK_NULL_HANDLE;
    XrVulkanGraphicsDeviceGetInfoKHR gi{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
    gi.systemId = g.system;
    gi.vulkanInstance = instance;
    VkPhysicalDevice device = VK_NULL_HANDLE;
    if (!ok(g.graphicsDevice(g.instance, &gi, &device), "xrGetVulkanGraphicsDevice2KHR")) return VK_NULL_HANDLE;
    g.vkPhysical = device;
    return device;
}

// backend.cpp, in place of vkCreateDevice. False: not handled here.
bool sfg_xr_create_vk_device(VkPhysicalDevice physical, const VkDeviceCreateInfo* createInfo,
                             PFN_vkGetInstanceProcAddr getProc, VkDevice* out, VkResult* result) {
    if (!g.instance || !g.vkPhysical) return false;
    if (physical != g.vkPhysical) {
        LOG("[sfg vr] the game chose another GPU than the headset's (setting or WWHD_VK_DEVICE); running flat");
        return false;
    }
    XrVulkanDeviceCreateInfoKHR ci{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
    ci.systemId = g.system;
    ci.pfnGetInstanceProcAddr = getProc;
    ci.vulkanPhysicalDevice = physical;
    ci.vulkanCreateInfo = createInfo;
    VkResult vk = VK_SUCCESS;
    if (!ok(g.createDevice(g.instance, &ci, out, &vk), "xrCreateVulkanDeviceKHR")) return false;
    *result = vk;
    g.vkDevice = vk == VK_SUCCESS;
    return true;
}

// backend.cpp, once the device and its queue exist: open the session and start the frame loop.
void sfg_xr_vk_ready(VkInstance instance, VkPhysicalDevice physical, VkDevice device, uint32_t queueFamily,
                     uint32_t queueIndex) {
    if (!g.instance || !g.vkDevice || g.session) return;
    XrGraphicsBindingVulkan2KHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
    binding.instance = instance;
    binding.physicalDevice = physical;
    binding.device = device;
    binding.queueFamilyIndex = queueFamily;
    binding.queueIndex = queueIndex;
    XrSessionCreateInfo si{XR_TYPE_SESSION_CREATE_INFO};
    si.next = &binding;
    si.systemId = g.system;
    if (!ok(xrCreateSession(g.instance, &si, &g.session), "xrCreateSession")) {
        g.session = XR_NULL_HANDLE;
        LOG("[sfg vr] could not open the VR session; running flat");
        return;
    }
    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rs.poseInReferenceSpace.orientation.w = 1;
    if (!XR_SUCCEEDED(xrCreateReferenceSpace(g.session, &rs, &g.base))) {
        g.base = XR_NULL_HANDLE;
        rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
        g.baseName = "STAGE";
        LOG("[sfg vr] no LOCAL reference space; trying STAGE");
        if (!ok(xrCreateReferenceSpace(g.session, &rs, &g.base), "xrCreateReferenceSpace(STAGE)")) {
            g.base = XR_NULL_HANDLE;
            LOG("[sfg vr] no reference space; running flat");
            return;
        }
    }
    XrReferenceSpaceCreateInfo vs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    vs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    vs.poseInReferenceSpace.orientation.w = 1;
    if (!ok(xrCreateReferenceSpace(g.session, &vs, &g.view), "xrCreateReferenceSpace(VIEW)")) {
        g.view = XR_NULL_HANDLE;
        LOG("[sfg vr] no head space; running flat");
        return;
    }
    if (!setup_input()) LOG("[sfg vr] controller input could not be set up; the panels still show, the controllers do nothing");
    // VR shows the GamePad as a panel in the headset: the separate GamePad window stays hidden (the renderer reads
    // WWHD_DRC_MODE after this point, in hostui::load_saved_options; the environment wins over the saved setting)
    if (!std::getenv("WWHD_DRC_MODE")) {
#ifdef _WIN32
        _putenv_s("WWHD_DRC_MODE", "off");
#else
        setenv("WWHD_DRC_MODE", "off", 0);
#endif
        LOG("[sfg vr] GamePad window off (WWHD_DRC_MODE=off); the GamePad picture is a panel in the headset");
    }
    LOG("[sfg vr] VR session opened (%s space; TV panel %.2f m wide at (%.2f, %.2f, %.2f), GamePad panel %.2f m wide at "
        "(%.2f, %.2f, %.2f) tilted %.0f degrees); waiting for the headset; F8 recentres",
        g.baseName, g.panel[0].place.width, g.panel[0].place.x, g.panel[0].place.y, g.panel[0].place.z,
        g.panel[1].place.width, g.panel[1].place.x, g.panel[1].place.y, g.panel[1].place.z, g.panel[1].place.tiltBack);
    sfgscene::configure(g.instance, g.system, g.session);  // SFG_VR_SKY / SFG_VR_STAGE: load the files (no-op when unset)
    g.thread = std::thread(frame_loop);
}

// backend.cpp present(), TV screen, after its composition is recorded (render thread): copy the TV scan and
// the GamePad scan into their panels' swapchain images, in the renderer's command buffer.
void sfg_xr_record() {
    using namespace gfxvk;
    stereo_diagnostic();
    if (!g.running) return;
    stereo_switch();
    const bool stereoNow = stereo::frame.mode != stereo::Off;  // render thread: the mode this frame was drawn in
    Screen* const screen[kPanels] = {&R.tv, &R.drc, &stereoRight};
    Surface* source[kPanels]{};
    VkExtent3D extent[kPanels]{};
    for (int i = 0; i < kPanels; ++i) {
        if (i == kRightEye && !stereoNow) continue;
        Surface* s = screen[i]->scan.get();
        if (!s || !s->image || g.panel[i].off) continue;  // no scan (yet): that panel is skipped
        extent[i] = scan_display_extent(*screen[i]);  // the right eye: its own image's extent (not a doubled canvas)
        if (extent[i].width && extent[i].height) source[i] = s;
    }
    {
        // the runtime may use the queue in any of these calls, making the swapchains included
        std::lock_guard<std::mutex> queue(graphics_queue_mutex());
        g.stereoOn = stereoNow;
        g.stereoSwap = stereo::frame.swap;
        if (!stereoNow) g.panel[kRightEye].hasPicture = false;  // stereo off: the TV is the mono quad again
        for (int i = 0; i < kPanels; ++i) {
            if (!source[i]) continue;
            Panel& p = g.panel[i];
            if (p.swapchain && (extent[i].width != p.pictureWidth || extent[i].height != p.pictureHeight))
                destroy_swapchain(p);  // the picture changed size (resolution setting): a new swapchain
            // stereoRight.srgb is never set by the game (only the TV's and GamePad's are), so its scanSrgb stays false;
            // the right eye shows the same kind of picture as the TV: use the TV's value
            const bool linearValues = i == kRightEye ? R.tv.scanSrgb : screen[i]->scanSrgb;
            bool good = make_swapchain(i, source[i]->fmt.pixel, linearValues, extent[i]);
            if (good) {
                XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                good = ok(xrAcquireSwapchainImage(p.swapchain, &ai, &p.index), "xrAcquireSwapchainImage");
                if (good) {
                    p.acquired = true;
                    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                    wi.timeout = 100000000;  // 100 ms
                    good = ok(xrWaitSwapchainImage(p.swapchain, &wi), "xrWaitSwapchainImage");
                    if (!good) {  // give the image back at once, unused
                        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                        xrReleaseSwapchainImage(p.swapchain, &ri);
                        p.acquired = false;
                    }
                }
            }
            if (good) {
                p.failures = 0;
            } else {
                source[i] = nullptr;
                if (++p.failures >= kMaxPanelFailures) {
                    p.off = true;
                    LOG("[sfg vr] the %s panel failed %d times in a row; that panel is switched off", kPanelName[i],
                        p.failures);
                }
            }
        }
    }
    if (!source[0] && !source[1] && !source[kRightEye]) return;
    VkCommandBuffer cmd = command_buffer();
    Snapshot view;  // the controllers' beam spots
    {
        std::lock_guard<std::mutex> lock(g_snap_mu);
        for (int i = 0; i < 2; ++i)
            for (int h = 0; h < 2; ++h) view.dot[i][h] = g_snap.dot[i][h];
    }
    for (int i = 0; i < kPanels; ++i) {
        if (!source[i] || !g.panel[i].acquired) continue;
        Panel& p = g.panel[i];
        transition_image(source[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_ACCESS_TRANSFER_READ_BIT);
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;  // as the runtime hands it over
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = p.images[p.index].image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        record::vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &b);
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        // the whole stored image (dynamic resolution may make it smaller than the display size), scaled to the panel,
        // as upstream's compose samples the whole scan
        blit.srcOffsets[1] = {int32_t(source[i]->extent.width), int32_t(source[i]->extent.height), 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[1] = {int32_t(p.width), int32_t(p.height), 1};
        record::vkCmdBlitImage(cmd, source[i]->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
        for (int h = 0; h < 2; ++h) draw_dot(cmd, b.image, int(p.width), int(p.height), view.dot[i == kRightEye ? 0 : i][h], h);  // the right-eye copy gets the TV's dots
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;  // as the runtime takes it back
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = 0;
        record::vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                                     nullptr, 0, nullptr, 1, &b);
    }
}

// backend.cpp present(), TV screen, after its commands were submitted: hand the panel images back.
void sfg_xr_submitted() {
    if (!g.panel[0].acquired && !g.panel[1].acquired && !g.panel[kRightEye].acquired) return;
    std::lock_guard<std::mutex> queue(gfxvk::graphics_queue_mutex());
    for (int i = 0; i < kPanels; ++i) {
        Panel& p = g.panel[i];
        if (!p.acquired) continue;
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        const bool released = ok(xrReleaseSwapchainImage(p.swapchain, &ri), "xrReleaseSwapchainImage");
        p.acquired = false;
        if (!released) continue;
        p.hasPicture = true;
        if (!p.firstLogged) {
            p.firstLogged = true;
            LOG("[sfg vr] first %s panel picture ready", kPanelName[i]);
        }
        if (!g.firstPictureLogged.exchange(true)) LOG("[sfg vr] first picture sent to the headset");
    }
}

// backend.cpp quit_game, before the process ends: stop the frame loop and close the session while the
// renderer's Vulkan device still exists.
void sfg_xr_shutdown() {
    if (!g.instance) return;
    g.stop = true;
    if (g.thread.joinable()) g.thread.join();
    std::lock_guard<std::mutex> queue(gfxvk::graphics_queue_mutex());
    g.running = false;
    ctl.ready = false;
    for (Panel& p : g.panel) destroy_swapchain(p);
    for (XrSpace& sp : ctl.aimSpace) { if (sp) xrDestroySpace(sp); sp = XR_NULL_HANDLE; }
    if (ctl.set) xrDestroyActionSet(ctl.set);
    ctl.set = XR_NULL_HANDLE;
    if (g.view) xrDestroySpace(g.view);
    if (g.base) xrDestroySpace(g.base);
    if (g.session) xrDestroySession(g.session);
    xrDestroyInstance(g.instance);
    g.view = g.base = XR_NULL_HANDLE;
    g.session = XR_NULL_HANDLE;
    g.instance = XR_NULL_HANDLE;
    LOG("[sfg vr] VR session closed");
}

// ---- vpad (game thread): VPADRead calls this on every read (system_stubs.cpp, tools/runtime_patches/core.py),
// after the mods and the Pro Controller zeroing, before the guest's hold/trig/release are made from `p`.
namespace {
// The touch latch counts the game's controller reads that are not interpolation repeats (the sample the game
// processes once per logic step); a touch stays down for two of them and the release lasts one.
struct PadLatch {
    uint64_t fresh = 0;       // fresh reads so far
    bool touchOn = false;
    uint64_t onAt = 0;        // fresh count of the touch's first read
    uint64_t offAt = 0;       // fresh count of the release's first read
    float tx = 0, ty = 0;
    int transitions = 0;
    bool aimLogged = false;
} g_latch;
float larger(float real, float vr) { return std::fabs(vr) > std::fabs(real) ? vr : real; }
}  // namespace

void sfg_xr_pad(input::PadState* p) {
    if (!p || !ctl.ready) return;
    const bool repeat = interp::repeat_input();
    Snapshot s;
    {
        std::lock_guard<std::mutex> lock(g_snap_mu);
        s = g_snap;
        if (!repeat) g_snap.pending = 0;  // a repeat read ignores the buttons: the taps wait for the next real read
    }
    PadLatch& l = g_latch;
    if (!repeat) {
        ++l.fresh;
        if (!l.touchOn) {
            if (s.touch && l.fresh >= l.offAt + 1) {
                l.touchOn = true;
                l.onAt = l.fresh;
                l.tx = s.tx;
                l.ty = s.ty;
                if (l.transitions++ < 6)
                    LOG("[sfg vr] touch down at read %llu (logic step %llu)", (unsigned long long)l.fresh,
                        (unsigned long long)interp::logic_steps());
            }
        } else if (s.touch) {
            l.tx = s.tx;
            l.ty = s.ty;
        } else if (l.fresh >= l.onAt + 2) {
            l.touchOn = false;
            l.offAt = l.fresh;
            if (l.transitions++ < 6)
                LOG("[sfg vr] touch up at read %llu (logic step %llu), held %llu reads", (unsigned long long)l.fresh,
                    (unsigned long long)interp::logic_steps(), (unsigned long long)(l.fresh - l.onAt));
        }
    }
    p->buttons |= s.held | (repeat ? 0u : s.pending);
    p->lx = larger(p->lx, s.lsx);
    p->ly = larger(p->ly, s.lsy);
    p->rx = larger(p->rx, s.rsx);
    p->ry = larger(p->ry, s.rsy);
    if (s.tvaim) {  // the virtual stick, only while that side's stick is idle
        float& sx = g_tvaim.right ? p->rx : p->lx;
        float& sy = g_tvaim.right ? p->ry : p->ly;
        if (std::hypot(sx, sy) < 0.2f) {
            auto axis = [&](float offset) {
                const float m = std::fabs(offset);
                if (m <= 0.02f) return 0.0f;
                const float v = std::min(1.0f, g_tvaim.gain * m + g_tvaim.dead);
                return offset < 0 ? -v : v;
            };
            sx = axis(s.tvx);
            sy = axis(s.tvy) * (g_tvaim.invertY ? -1.0f : 1.0f);
        }
    }
    if (l.touchOn) {  // overrides the mouse
        p->touch = true;
        p->tx = l.tx;
        p->ty = l.ty;
    }
}
#endif  // CT_OPENXR
