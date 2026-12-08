// Star Fox Guard VR: static 3D surroundings behind the panels (sky + stage), see sfg_xr_scene.cpp.
// Only included by sfg_xr_host.cpp (inside CT_OPENXR). All calls but configure() are made from the VR frame loop thread.
#pragma once
#include <openxr/openxr.h>

namespace sfgscene {

// The recentre point as sfg_xr_host.cpp keeps it: the head's position at the recentre and the turn about up
// (sin/cos) that faces where it looked then.
struct Ref {
    double sinYaw = 0, cosYaw = 1;
    double pos[3]{};
};

// Reads SFG_VR_SKY / SFG_VR_STAGE (and the other SFG_VR_SCENE_* / SFG_VR_STAGE_* switches) and loads the files
// (CPU only; errors are logged and that slot is dropped). Call once, after the session exists, before the frame loop.
void configure(XrInstance instance, XrSystemId system, XrSession session);
// A scene slot is loaded and the scene has not been switched off.
bool active();
// Frame loop thread, between xrBeginFrame and xrEndFrame, queue lock NOT held: draws the scene for both eyes at
// `time` and returns the projection layer to submit first, or null (nothing to show: the quads go out as before).
const XrCompositionLayerBaseHeader* frame(XrSpace base, XrTime time, const Ref& ref);
// Frame loop thread end / session close: frees the GPU objects and the swapchains. Safe to call twice.
void shutdown();

}  // namespace sfgscene
