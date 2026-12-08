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
//   SFG_VR_TV=width,x,y,z         TV panel: width in metres, centre in metres from the recentre point (default 2.4,0,0.1,-2.5)
//   SFG_VR_PAD=width,x,y,z,tilt   GamePad panel, tilt back in degrees (default 0.45,0,-0.35,-0.55,35)
//     (x right, y up, z backwards: -z is ahead; the offsets turn with the head's direction at the recentre)
//   WWHD_DRC_MODE                 set to "off" by VR when unset, so the separate GamePad window is not shown
//
// Controllers (OpenXR action set "gameplay"; users can rebind every action in SteamVR's binding editor):
//   trigger ("select")   touches the GamePad panel where the controller's beam hits it (a dot shows the spot)
//   thumbsticks          left stick -> GamePad left stick, right stick -> GamePad right stick
//   face buttons         as the flat build maps an Xbox pad (by position): Xbox A -> GamePad B, B -> A, X -> Y, Y -> X
//   squeeze ("tv_aim")   while held, the beam on the TV panel steers a virtual stick (SFG_VR_TVAIM*)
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
#include "input.h"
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
};
constexpr PanelPlace kTvDefault{2.4, 0.0, 0.1, -2.5, 0.0};
constexpr PanelPlace kPadDefault{0.45, 0.0, -0.35, -0.55, 35.0};

constexpr int kPanels = 2;  // 0: the TV, 1: the GamePad
const char* const kPanelName[kPanels] = {"TV", "GamePad"};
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
    g.panel[0].place = place_from_env("SFG_VR_TV", kTvDefault);
    g.panel[1].place = place_from_env("SFG_VR_PAD", kPadDefault);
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
    const double tilt = -p.tiltBack * 3.14159265358979323846 / 180.0;  // about x: negative lifts the front's normal up
    const XrQuaternionf lean{float(std::sin(0.5 * tilt)), 0, 0, float(std::cos(0.5 * tilt))};
    pose.orientation = quat_mul(turn, lean);
    return pose;
}

// ---- Controllers: actions, bindings, and the per-frame reading (frame loop thread)

struct V3 { double x, y, z; };
V3 rotate(const XrQuaternionf& q, V3 v) {  // q * v * q^-1
    const V3 t{2 * (q.y * v.z - q.z * v.y), 2 * (q.z * v.x - q.x * v.z), 2 * (q.x * v.y - q.y * v.x)};
    return {v.x + q.w * t.x + (q.y * t.z - q.z * t.y), v.y + q.w * t.y + (q.z * t.x - q.x * t.z),
            v.z + q.w * t.z + (q.x * t.y - q.y * t.x)};
}
XrQuaternionf conjugate(const XrQuaternionf& q) { return {-q.x, -q.y, -q.z, q.w}; }

// Where a ray from `aim` (forward = -z of the pose) meets a quad of the given size at `panel` (facing +z). The
// panel's front only. lx, ly: metres from the centre, x right, y up.
struct Hit { bool hit = false; double lx = 0, ly = 0; };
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
            if (!p.hasPicture || !p.swapchain || !p.width || !p.height) continue;
            panelOn[i] = true;
            panelPose[i] = panel_pose(p.place);
            panelW[i] = p.place.width;
            panelH[i] = p.place.width * double(p.height) / double(p.width);
        }
    }
    bool trigger[2] = {false, false}, squeeze[2] = {false, false};
    Hit hit[2][kPanels];
    for (int h = 0; h < 2; ++h) {
        trigger[h] = get_bool(ctl.select, ctl.hand[h]);
        squeeze[h] = get_bool(ctl.tvAim, ctl.hand[h]);
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        const XrSpaceLocationFlags need = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
        if (!ctl.aimSpace[h] || !XR_SUCCEEDED(xrLocateSpace(ctl.aimSpace[h], g.base, time, &loc)) ||
            (loc.locationFlags & need) != need)
            continue;
        for (int i = 0; i < kPanels; ++i)
            if (panelOn[i]) hit[h][i] = intersect(loc.pose, panelPose[i], panelW[i], panelH[i]);
    }
    auto uv = [&](int h, int i, float* u, float* v) {
        *u = float(std::min(1.0, std::max(0.0, 0.5 + hit[h][i].lx / panelW[i])));
        *v = float(std::min(1.0, std::max(0.0, 0.5 - hit[h][i].ly / panelH[i])));  // quad +y is up; the picture's y runs down
    };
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
        for (int h = 1; h >= 0 && !s.tvaim; --h)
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
        if (g_tvaim.on && squeeze[h] && hit[h][0].hit) { s.dot[0][h].on = true; uv(h, 0, &s.dot[0][h].u, &s.dot[0][h].v); s.dot[0][h].pressed = true; }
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
        XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
        ei.displayTime = fs.predictedDisplayTime;
        ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        XrCompositionLayerQuad quad[kPanels]{{XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}};
        const XrCompositionLayerBaseHeader* layers[kPanels]{};
        uint32_t layerCount = 0;
        // from here to xrEndFrame under the queue lock: a panel's picture is released and shown consistently
        std::lock_guard<std::mutex> queue(gfxvk::graphics_queue_mutex());
        if (fs.shouldRender && g_ref.valid) {
            for (int i = 0; i < kPanels; ++i) {
                Panel& p = g.panel[i];
                if (!p.hasPicture || !p.swapchain || !p.width || !p.height) continue;
                XrCompositionLayerQuad& q = quad[layerCount];
                q.layerFlags = 0;
                q.space = g.base;
                q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                q.subImage.swapchain = p.swapchain;
                q.subImage.imageRect = {{0, 0}, {int32_t(p.width), int32_t(p.height)}};
                q.subImage.imageArrayIndex = 0;
                q.pose = panel_pose(p.place);
                q.size = {float(p.place.width), float(p.place.width * double(p.height) / double(p.width))};
                layers[layerCount] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&q);
                ++layerCount;
            }
        }
        ei.layerCount = layerCount;
        ei.layers = layerCount ? layers : nullptr;
        if (layerCount && !announcedLayers) {
            announcedLayers = true;
            LOG("[sfg vr] showing %u panel(s) in %s space", layerCount, g.baseName);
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
        LOG("[sfg vr] the headset offers no 8-bit RGBA image format for the %s panel; no picture", kPanelName[i]);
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
    g.thread = std::thread(frame_loop);
}

// backend.cpp present(), TV screen, after its composition is recorded (render thread): copy the TV scan and
// the GamePad scan into their panels' swapchain images, in the renderer's command buffer.
void sfg_xr_record() {
    using namespace gfxvk;
    if (!g.running) return;
    Screen* const screen[kPanels] = {&R.tv, &R.drc};
    Surface* source[kPanels]{};
    VkExtent3D extent[kPanels]{};
    for (int i = 0; i < kPanels; ++i) {
        Surface* s = screen[i]->scan.get();
        if (!s || !s->image || g.panel[i].off) continue;  // no scan (yet): that panel is skipped
        extent[i] = scan_display_extent(*screen[i]);
        if (extent[i].width && extent[i].height) source[i] = s;
    }
    if (!source[0] && !source[1]) return;
    {
        // the runtime may use the queue in any of these calls, making the swapchains included
        std::lock_guard<std::mutex> queue(graphics_queue_mutex());
        for (int i = 0; i < kPanels; ++i) {
            if (!source[i]) continue;
            Panel& p = g.panel[i];
            if (p.swapchain && (extent[i].width != p.pictureWidth || extent[i].height != p.pictureHeight))
                destroy_swapchain(p);  // the picture changed size (resolution setting): a new swapchain
            bool good = make_swapchain(i, source[i]->fmt.pixel, screen[i]->scanSrgb, extent[i]);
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
    VkCommandBuffer cmd = command_buffer();
    Snapshot view;  // the controllers' beam spots
    {
        std::lock_guard<std::mutex> lock(g_snap_mu);
        for (int i = 0; i < kPanels; ++i)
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
        for (int h = 0; h < 2; ++h) draw_dot(cmd, b.image, int(p.width), int(p.height), view.dot[i][h], h);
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
    if (!g.panel[0].acquired && !g.panel[1].acquired) return;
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
